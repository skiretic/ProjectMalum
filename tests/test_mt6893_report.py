# SPDX-License-Identifier: MIT
"""Host tests of the report about a run that did not end well: crash_report.h, as the loader uses it, against crash_report.py."""
import random
import struct
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
BOOT = ROOT / "boards/experimental/retroid-pocket-4-pro/boot"
sys.path.insert(0, str(BOOT))
import crash_report as cr  # noqa: E402

sys.path.insert(0, str(Path(__file__).resolve().parent))
import test_mt6893_kext  # noqa: E402

HZ = 13_000_000
ROOM = cr.LOG_SIZE - cr.TEXT
PRIVATE = ("MyNetwork", "hunter2", "0a:1b:2c:3d:4e:5f", "Some Headphones", "/Users/tester")
PANIC = """panic(cpu 4 caller 0xfffffe0008d9b440): Kernel data abort. at pc 0xfffffe0008db4444, lr 0xfffffe0008db4440 "x" @a.c:12
\t  x0:  0x0000000000000001 x1:  0x0000000000000002
\t  esr: 0x0000000096000045 far: 0x0000000000000020
Debugger message: panic
Boot session UUID: 00112233-4455-4677-8899-AABBCCDDEEFF
CORE 0: PC=0xfffffe000a0e4d08, LR=0xfffffe000a0e4d04, FP=0xfffffebefe0dbe70
Panicked task 0xfffffe241e027950: 0 pages, 94 threads: pid 0: kernel_task
\t\t  lr: 0xfffffe0009f5eb30  fp: 0xfffffe4922097820
Boot args: something=else
"""


def dump(text: str | bytes, *, kicked: float = 100, last: float = 150, limit: float = 1769, end: int = 0, wdt: int = 1,
         page: bytes = bytes(0x4000), freeze: int = 0) -> bytes:
    """The memory after a reset: the console of a run with these times in seconds, and the page beside it."""
    raw = text.encode("latin1") if isinstance(text, str) else text
    log = bytearray(cr.LOG_SIZE)
    for n in range(0, len(raw), 1):  # as cave.S writes it
        at = n if n < ROOM else ROOM - cr.TAIL + (n - ROOM) % cr.TAIL
        log[cr.TEXT + at] = raw[n]
    start = 5 * HZ
    for at, value in ((0, cr.LOG_MAGIC), (8, len(raw)), (0x10, ROOM), (0x28, wdt), (0x38, start + int(last * HZ)), (0x48, start),
                      (0x68, HZ), (0xA0, start + int(kicked * HZ) if kicked else 0), (0x178, end)):
        struct.pack_into("<Q", log, at, value)
    page = bytearray(page)
    struct.pack_into("<Q", page, 0, cr.PAGE_MAGIC)
    struct.pack_into("<QQ", page, 0x100, start + int(limit * HZ), freeze)
    return bytes(log) + bytes(0x4000) + bytes(page) + bytes(0x4000)


class TestReport(unittest.TestCase):
    run_cpp = test_mt6893_kext.TestMt6893Kext.run_cpp

    @classmethod
    def setUpClass(cls) -> None:
        cls.dir = tempfile.TemporaryDirectory()
        cls.addClassCleanup(cls.dir.cleanup)
        cls.exe = Path(cls.dir.name) / "report"
        subprocess.run(["clang", "-std=c11", "-Wall", "-Wextra", "-Werror", "-fsanitize=address,undefined", f"-I{BOOT}",
                        str(ROOT / "tests/mt6893_report_test.c"), "-o", str(cls.exe)], check=True)

    def take(self, memory: bytes) -> tuple[int, bytes]:
        """What the loader makes of it: the cause and the memory afterwards."""
        path = Path(self.dir.name) / "memory"
        path.write_bytes(memory)
        out = subprocess.run([str(self.exe), str(path)], check=True, capture_output=True, text=True).stdout
        self.assertEqual(out.strip().split(" ", 1)[1] if out[0] != "0" else "", cr.CAUSES[int(out.split()[0])])
        return int(out.split()[0]), path.read_bytes()

    def page(self, memory: bytes) -> bytes:
        return memory[cr.PAGE_AT:cr.PAGE_AT + 0x4000]

    def both(self, memory: bytes, cause: int) -> tuple[str, str]:
        """Linux before the next start and the loader at it say the same. Returns reason and lines."""
        last = cr.last_run(memory[:cr.LOG_SIZE], self.page(memory))
        found, after = self.take(memory)
        self.assertEqual(found, cause)
        if cause == cr.GOOD:
            self.assertIsNone(last)
            return "", ""
        kept = cr.kept_report(self.page(after))
        self.assertEqual(last, kept[:4])
        self.assertEqual(kept[0], cause)
        self.assertEqual(after[:cr.PAGE_AT], memory[:cr.PAGE_AT])  # the loader clears the log itself
        self.assertEqual(after[-0x4000:], memory[-0x4000:])        # the first stage's note, the cores' page
        return kept[2], kept[3]

    def test_ends(self) -> None:
        text = "[MT6893-SAFETY] t=99 s: chip 50000\n"
        good = cr.END_GOOD
        self.both(dump(text, end=good), cr.GOOD)
        self.both(dump(text, end=good ^ 0x1010), cr.GOOD)  # bits that fell over in the reset
        self.both(dump(text), cr.HANG)
        self.both(dump(text, kicked=1768.5, last=1769), cr.RUN_LIMIT)
        self.both(dump(text, kicked=149.5), cr.NO_WATCH)
        self.both(dump(text, wdt=0, kicked=0), cr.EARLY)
        self.assertEqual(self.both(dump(PANIC), cr.PANIC)[0][:16], "panic(cpu 4 call")
        why, _ = self.both(dump(text + "[MT6893-STOP] POWER OFF: the chip is too hot. 20 s for an orderly stop\n"), cr.POWER)
        self.assertEqual(why, "POWER OFF: the chip is too hot. 20 s for an orderly stop")
        # The desktop's watch restarts in order, so the end is good, and yet there is something to tell.
        why, _ = self.both(dump(text + "[MT6893-UNFREEZE] STANDS STILL: no picture\n", end=good, freeze=cr.FROZEN | 1), cr.FREEZE)
        self.assertEqual(why, "STANDS STILL: no picture")
        self.assertEqual(self.take(bytes(0x20000))[0], cr.GOOD)  # the power was off
        self.assertEqual(self.take(random.Random(3).randbytes(0x20000))[0], cr.GOOD)

    def test_nothing_private(self) -> None:
        lines = [f"[MALUM-WIFI-NATIVE] join {PRIVATE[0]}", f"[MT6893-CONNSYS] {PRIVATE[2]}", f"[MALUM-BT] {PRIVATE[3]}",
                 f"wifid: password {PRIVATE[1]}", f"[R] {PRIVATE[0]}", f"[MT6893-GPU] radio {PRIVATE[2]} seen",
                 f"[MT6893-USB] SSID={PRIVATE[0]}", f"[MT6893-DISP] Password: {PRIVATE[1]}", "[MT6893-KEYS] TEST: volume up",
                 f"open {PRIVATE[4]}/x", "[MT6893-DISP] kept"]
        for tail, cause in (("", cr.HANG), (PANIC + "\n".join(lines) + "\n", cr.PANIC),
                            (f"panic(cpu 0 caller 0x1): assoc ssid {PRIVATE[0]}\n", cr.PANIC)):
            reason, kept = self.both(dump("\n".join(lines) + "\n" + tail), cause)
            for word in PRIVATE:
                self.assertNotIn(word, reason + kept)
            self.assertIn("[MT6893-DISP] kept\n", kept)
            self.assertIn("[MT6893-GPU] radio **:**:**:**:**:** seen\n", kept)
        self.assertNotIn("Boot args", self.both(dump(PANIC), cr.PANIC)[1])
        self.assertIn("lr: 0xfffffe0009f5eb30", self.both(dump(PANIC), cr.PANIC)[1])
        self.assertNotIn("lr:", self.both(dump("lr: 0x1\n"), cr.HANG)[1])  # only behind a panic

    def test_halves_of_lines(self) -> None:
        """Where the ring begins, an allowed beginning must not take in the rest of another line."""
        head = "x\n" * ((ROOM - cr.TAIL - 14) // 2) + "[MT6893-GPU] j"
        self.assertEqual(len(head), ROOM - cr.TAIL)
        text = head + ("y" * 99 + PRIVATE[0] + "\n") * 400
        _, kept = self.both(dump(text), cr.HANG)
        self.assertEqual(kept, "[MT6893-GPU] j\n")

    def test_any_text(self) -> None:
        """Both programs keep the same lines of any console, also with lines that are too long, wrong bits and a full ring."""
        r = random.Random(12)
        parts = [*cr.LINES, *cr.IN_PANIC, PANIC, "panic(cpu ", "ssid", "Key:", "a1:b2:c3:d4:e5:f6:07", "a1-b2-c3-d4-e5-f6", "\n", "\n",
                 "\r\n", "\t", "\0", "\xff", "word ", "[MT6893-STOP] POWER OFF: ", "z" * 200, "[MT6893-UNFREEZE] STANDS STILL: "]
        for size in (0, 1, 50, 3000, 30000, ROOM - 1, ROOM, ROOM + 1, ROOM + 5000, ROOM + cr.TAIL, 3 * ROOM):
            text = ""
            while len(text) < size:
                text += r.choice(parts)
            raw = bytearray(text[:size].encode("latin1"))
            for _ in range(size // 500):
                raw[r.randrange(size)] ^= 1 << r.randrange(8)
            memory = dump(bytes(raw))
            last = cr.last_run(memory[:cr.LOG_SIZE], self.page(memory))
            self.both(memory, last[0])

    def test_states(self) -> None:
        def state(memory: bytes, value: int) -> bytes:
            return struct.pack("<Q", value).join((memory[:cr.PAGE_AT + 8], memory[cr.PAGE_AT + 16:]))

        def words(memory: bytes) -> tuple[int, int, int]:
            page = self.page(memory)
            return (*(struct.unpack_from("<Q", page, at)[0] for at in (8, 0x28)), struct.unpack_from("<Q", page, 0x110)[0])

        _, first = self.take(dump("[UFS] one\n"))
        self.assertEqual(words(first), (1, 0, 0))
        # A good run after it leaves the report alone, and so does a start without a log.
        after = self.take(dump("[UFS] two\n", end=cr.END_GOOD, page=self.page(first)))[1]
        self.assertEqual(cr.kept_report(self.page(after)), cr.kept_report(self.page(first)))
        # A second bad end before anybody has saved the first.
        self.assertEqual(words(self.take(dump("", page=self.page(first)))[1]), (1, 1, 0))
        self.assertEqual(words(self.take(dump("", page=self.page(state(first, 3))))[1]), (1, 0, 0))
        # A bad end while macOS was saving: this one is only for Linux, or macOS might end the same way each time.
        self.assertEqual(words(self.take(dump("", page=self.page(state(first, 2))))[1]), (4, 1, 0))
        # Restarts by the desktop's watch in a row; any other end begins to count again.
        page = bytearray(self.page(first))
        struct.pack_into("<Q", page, 0x110, 2)
        frozen = dump("", end=cr.END_GOOD, page=bytes(page), freeze=cr.FROZEN | 2)
        self.assertEqual(words(self.take(frozen)[1])[2], 2)
        self.assertEqual(words(self.take(dump("", end=cr.END_GOOD, page=bytes(page)))[1])[2], 0)
        # What the last run said about itself does not stay for the next one.
        self.assertEqual(struct.unpack_from("<QQ", self.page(self.take(frozen)[1]), 0x100), (0, 0))

    def test_file(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            subprocess.run([sys.executable, str(ROOT / "core/kext/gen_vma2_kpi.py"), "--out-dir", td, "--synthetic"], check=True,
                           capture_output=True)
            self.run_cpp("mt6893_report_test.cpp", td)

    def test_layout(self) -> None:
        import re
        header = (BOOT / "crash_report.h").read_text()
        for name, value in (("CR_PA", cr.LOG_PA + cr.PAGE_AT), ("CR_SIZE", 0x4000), ("CR_TEXT", cr.PAGE_TEXT), ("CR_LINE", cr.LINE),
                            ("CR_MAGIC_VALUE", cr.PAGE_MAGIC), ("CR_FROZEN", cr.FROZEN)):
            self.assertEqual(int(re.search(rf"#define {name} (0x[0-9a-f]+|\d+)", header)[1], 0), value, name)
        stage = (BOOT / "start/stage1.c").read_text()
        self.assertEqual(int(re.search(r"#define NOTE_PA (0x2000[0-9a-f]+)UL", stage)[1], 16), cr.LOG_PA + cr.PAGE_AT + 0x4000)


if __name__ == "__main__":
    unittest.main()

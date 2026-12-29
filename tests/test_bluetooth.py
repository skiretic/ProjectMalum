"""Host tests for Phase 10 Bluetooth (H4 framing, radio boot handoff, serial constants)."""

import shutil
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

TESTS = Path(__file__).resolve().parent
KEXT = TESTS.parent / "malum-kext"


def cut(source, start, end="\n}\n"):
    """The text from start up to and including the next end."""
    at = source.index(start)
    return source[at:source.index(end, at) + len(end)]


class TestBluetoothHost(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cxx = shutil.which("clang++") or shutil.which("g++")
        if not cxx:
            raise unittest.SkipTest("no host C++ compiler")
        tmp = tempfile.TemporaryDirectory()
        cls.addClassCleanup(tmp.cleanup)
        cls.dir = Path(tmp.name)
        source = (KEXT / "bt_serial_port.cpp").read_text()
        (cls.dir / "bluetooth_port.inc").write_text(
            "".join(cut(source, f) for f in ("IOReturn bt_acquire_port(", "IOReturn bt_release_port(")))
        for name in ("bluetooth_driver", "bluetooth_uart_driver", "bluetooth_port_driver"):
            subprocess.run(
                [
                    cxx,
                    "-std=c++20",
                    "-O2",
                    "-Wall",
                    "-Wextra",
                    "-Werror",
                    "-I",
                    KEXT,
                    "-I",
                    cls.dir,
                    TESTS / f"{name}.cpp",
                    "-o",
                    cls.dir / name,
                ],
                check=True,
            )

    def run_case(self, name: str, exe: str = "bluetooth_driver") -> None:
        subprocess.run([self.dir / exe, name], check=True)

    def test_uart_and_hci(self):
        for case in ("uart_transmit", "uart_receive", "uart_errors", "uart_wake_per_packet", "uart_fifo_probe", "hci_journal", "hci_offloads",
                     "hci_voice_route", "hci_truthful", "loopback", "address"):
            with self.subTest(case):
                self.run_case(case, "bluetooth_uart_driver")

    def test_port_closed_while_opening(self):
        self.run_case("closed_while_opening", "bluetooth_port_driver")

    def test_packets_and_simulated_controller(self):
        cxx = shutil.which("clang++") or shutil.which("g++")
        subprocess.run([sys.executable, KEXT / "gen_vma2_kpi.py", "--synthetic", "--out-dir", self.dir], check=True,
                       stdout=subprocess.DEVNULL)
        for name, flags in (("plain", ["-O2"]), ("checked", ["-O1", "-g", "-fsanitize=address,undefined",
                                                             "-fno-sanitize-recover=all"])):
            with self.subTest(name):
                exe = self.dir / f"bt_port_{name}"
                subprocess.run([cxx, "-std=c++20", "-Wall", "-Wextra", "-Werror", *flags, "-I", KEXT, "-I", self.dir,
                                TESTS / "bt_port_driver.cpp", KEXT / "bt_sim_controller.cpp", KEXT / "bt_sim_devices.cpp",
                                KEXT / "wifi_native_wpa2.cpp", KEXT / "wifi_native_sae.cpp", "-o", exe], check=True)
                subprocess.run([exe], check=True)

    def test_h4_fragmented(self):
        self.run_case("h4_fragmented")

    def test_h4_payloads(self):
        self.run_case("h4_payloads")

    def test_h4_events(self):
        self.run_case("h4_events")

    def test_h4_idle(self):
        self.run_case("h4_idle")

    def test_radio_boot_data(self):
        self.run_case("radio_boot_data")

    def test_serial_constants(self):
        self.run_case("serial_constants")


if __name__ == "__main__":
    unittest.main()

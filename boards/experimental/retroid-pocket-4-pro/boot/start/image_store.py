#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""The partition with macOS kernel images that start_macos and the first stage read (layout: store.h).

  image_store.py format FILE|DEVICE --partition NUMBER     erase it and make it empty; the next start stays Linux
  image_store.py put    FILE|DEVICE IMAGE [--name N] [--args "macos.cpus=f macos.mhz=1350"]
  image_store.py show   FILE|DEVICE                        also reads both images and compares their checksums
  image_store.py next   FILE|DEVICE macos|linux            macOS once at the next start, or not after all
  image_store.py set    FILE|DEVICE [--standard linux|macos] [--wait SECONDS] [--light 0-255]

Works on a file on the Mac, and in Linux as root on /dev/disk/by-partuuid/NUMBER. A device has to be named that way: a name like
mmcblk0p3 can become another partition. `format` needs the number a second time; everything else refuses a partition that
was not formatted by this tool. `put` writes the older of the two slots, and its header only when the image has been read back.
"""
from __future__ import annotations

import argparse
import hashlib
import os
import re
import stat
import struct
import sys
import time
import zlib
from pathlib import Path

SECTOR, DATA_AT, MIN_SECTORS, IMAGE_MAX = 512, 2048, 2048 * 9, 256 << 20
HEADER, STATE = struct.Struct("<8sIIQQ32s32s256s156s"), struct.Struct("<8sIIBBBBB487s")
LINUX, MACOS = 0, 1
CHUNK = 1 << 20


def fail(why: str) -> None:
    raise SystemExit(f"image_store.py: {why}")


def seal(body: bytes) -> bytes:
    return body + struct.pack("<I", zlib.crc32(body))


def unseal(sector: bytes, magic: bytes) -> bool:
    return sector[:8] == magic and sector[8:12] == b"\1\0\0\0" and struct.pack("<I", zlib.crc32(sector[:-4])) == sector[-4:]


def newer(a: int, b: int) -> bool:
    return 0 < (a - b) & 0xFFFFFFFF < 1 << 31


class Store:
    def __init__(self, path: Path, write: bool = False) -> None:
        self.path, mode = path, path.stat().st_mode
        self.device = not stat.S_ISREG(mode)
        if self.device and (not stat.S_ISBLK(mode) or path.parent != Path("/dev/disk/by-partuuid")):
            fail(f"{path}: give a file, or a partition as /dev/disk/by-partuuid/NUMBER")
        if self.device and write:
            real = str(path.resolve())
            if any(line.split()[0] == real for line in Path("/proc/mounts").read_text().splitlines()):
                fail(f"{path} is mounted")
        self.fd = os.open(path, os.O_RDWR if write else os.O_RDONLY)
        self.sectors = os.lseek(self.fd, 0, os.SEEK_END) // SECTOR
        if self.sectors < MIN_SECTORS:
            fail("the partition is too small")
        self.slot_sectors = (self.sectors - DATA_AT) // 2 // 2048 * 2048

    def read(self, sector: int, count: int = 1) -> bytes:
        data = os.pread(self.fd, count * SECTOR, sector * SECTOR)
        if len(data) != count * SECTOR:
            fail(f"cannot read sector {sector}")
        return data

    def write(self, sector: int, data: bytes) -> None:
        if os.pwrite(self.fd, data, sector * SECTOR) != len(data):
            fail(f"cannot write sector {sector}")

    def flush(self) -> None:
        """To the disk, and out of the cache: what is read next comes from the disk itself."""
        os.fsync(self.fd)
        if hasattr(os, "posix_fadvise"):
            os.posix_fadvise(self.fd, 0, 0, os.POSIX_FADV_DONTNEED)

    def header(self, slot: int) -> dict | None:
        raw = self.read(16 + slot * 8)
        _, _, sequence, size, created, digest, name, args, _ = HEADER.unpack(raw[:-4])
        if not unseal(raw, b"MALUMIMG") or not 4096 <= size <= min(IMAGE_MAX, self.slot_sectors * SECTOR):
            return None
        return {"slot": slot, "sequence": sequence, "size": size, "created": created, "sha256": digest,
                "name": name.split(b"\0")[0].decode("ascii", "replace"), "args": args.split(b"\0")[0].decode("ascii", "replace")}

    def headers(self) -> list[dict]:
        """The valid ones, the newest first."""
        found = [h for h in (self.header(0), self.header(1)) if h]
        return found[::-1] if len(found) == 2 and newer(found[1]["sequence"], found[0]["sequence"]) else found

    def digest(self, h: dict) -> bytes:
        sha, at, left = hashlib.sha256(), DATA_AT + h["slot"] * self.slot_sectors, h["size"]
        while left:
            data = self.read(at, min(CHUNK, left + SECTOR - 1) // SECTOR)[:left]
            sha.update(data)
            at, left = at + CHUNK // SECTOR, left - len(data)
        return sha.digest()

    def state(self) -> tuple[int, dict]:
        """The copy that counts, and what it says."""
        found = []
        for copy in (0, 1):
            raw = self.read(copy * 8)
            _, _, sequence, standard, once, tries, wait, light, _ = STATE.unpack(raw[:-4])
            if unseal(raw, b"MALUMSEL") and standard <= 1 and once <= 1 and wait <= 10:
                found.append((copy, {"sequence": sequence, "standard": standard, "once": once, "tries": tries, "wait": wait, "light": light}))
        if not found:
            fail("not a partition that this tool has formatted")
        return found[1] if len(found) == 2 and newer(found[1][1]["sequence"], found[0][1]["sequence"]) else found[0]

    def set_state(self, copy: int, s: dict) -> None:
        body = STATE.pack(b"MALUMSEL", 1, (s["sequence"] + 1) & 0xFFFFFFFF, s["standard"], s["once"], s["tries"], s["wait"], s["light"], b"")
        self.write((copy ^ 1) * 8, seal(body))
        self.flush()
        if self.read((copy ^ 1) * 8) != seal(body):
            fail("the state did not read back")


def text(value: str, room: int) -> bytes:
    if not re.fullmatch(r"[ -~]*", value) or len(value) >= room:
        fail(f"only plain ASCII, at most {room - 1} characters: {value!r}")
    return value.encode()


def format_store(path: Path, partition: str) -> None:
    store = Store(path, write=True)
    if store.device and path.name.lower() != partition.lower():
        fail("--partition is not the number of this partition")
    for at in range(0, 32, 8):
        store.write(at, bytes(SECTOR))
    store.set_state(1, {"sequence": 0, "standard": LINUX, "once": 0, "tries": 0, "wait": 2, "light": 0})


def put(path: Path, image: Path, name: str, args: str) -> None:
    data = image.read_bytes()
    if data[0x38:0x3C] != b"ARM\x64" or len(data) < 4096:
        fail(f"{image} is not an image for kexec")
    label, words = text(name, 32), text(args, 256)
    if "macos.time=" in args or "macos.thermal=" in args:
        fail("the time and the thermal record come from the start itself")
    store = Store(path, write=True)
    store.state()
    if len(data) > min(IMAGE_MAX, store.slot_sectors * SECTOR):
        fail("the image is too large")
    have = store.headers()
    slot = have[0]["slot"] ^ 1 if have else 0
    sequence = have[0]["sequence"] + 1 & 0xFFFFFFFF if have else 1
    store.write(16 + slot * 8, bytes(SECTOR))
    store.flush()
    at = DATA_AT + slot * store.slot_sectors
    for i in range(0, len(data), CHUNK):
        part = data[i:i + CHUNK]
        store.write(at + i // SECTOR, part + bytes(-len(part) % SECTOR))
    store.flush()
    new = {"slot": slot, "size": len(data), "sha256": hashlib.sha256(data).digest()}
    if store.digest(new) != new["sha256"]:
        fail("the image did not read back; the other slot is untouched")
    store.write(16 + slot * 8, seal(HEADER.pack(b"MALUMIMG", 1, sequence, len(data), int(time.time()), new["sha256"], label, words, b"")))
    store.flush()
    if store.headers()[0]["slot"] != slot:
        fail("the header did not read back")
    print(f"slot {slot}: {name}, {len(data)} bytes, {new['sha256'].hex()}")


def show(path: Path) -> int:
    store, bad = Store(path), 0
    _, s = store.state()
    print(f"starts {('Linux', 'macOS')[s['standard']]}" + (", but macOS at the next start" if s["once"] else "") +
          f"; {s['tries']} starts of macOS since a good end; waits {s['wait']} s for the key; backlight {s['light']}")
    for h in store.headers():
        good = store.digest(h) == h["sha256"]
        bad += not good
        print(f"slot {h['slot']}: {h['name']}, {h['size']} bytes, {time.strftime('%Y-%m-%d %H:%M', time.localtime(h['created']))}, "
              f"{h['sha256'].hex()[:16]} {'ok' if good else 'DAMAGED'}, arguments: {h['args'] or 'none'}")
    return 1 if bad else 0


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    sub = ap.add_subparsers(dest="what", required=True)
    p = {n: sub.add_parser(n) for n in ("format", "put", "show", "next", "set")}
    for q in p.values():
        q.add_argument("store", type=Path)
    p["format"].add_argument("--partition", required=True)
    p["put"].add_argument("image", type=Path)
    p["put"].add_argument("--name")
    p["put"].add_argument("--args", default="")
    p["next"].add_argument("system", choices=("macos", "linux"))
    p["set"].add_argument("--standard", choices=("linux", "macos"))
    p["set"].add_argument("--wait", type=int, choices=range(11), metavar="0-10")
    p["set"].add_argument("--light", type=int, choices=range(256), metavar="0-255")
    a = ap.parse_args()
    if a.what == "format":
        format_store(a.store, a.partition)
    elif a.what == "put":
        put(a.store, a.image, a.name or a.image.stem[:31], a.args)
    elif a.what == "show":
        return show(a.store)
    else:
        store = Store(a.store, write=True)
        copy, s = store.state()
        if a.what == "next":
            if a.system == "macos" and not store.headers():
                fail("there is no image")
            s["once"] = int(a.system == "macos")
        else:
            if a.standard:
                s["standard"], s["tries"] = int(a.standard == "macos"), 0
            s["wait"] = s["wait"] if a.wait is None else a.wait
            s["light"] = s["light"] if a.light is None else a.light
        store.set_state(copy, s)
        return show(a.store)
    return 0


if __name__ == "__main__":
    sys.exit(main())

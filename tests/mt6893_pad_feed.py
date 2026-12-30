#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Play the Retroid Pocket 4 Pro's gamepad to macOS in QEMU: not a unit test.

usage: mt6893_pad_feed.py SOCKET [touch], for an image of pack.py --target qemu --pad-test --extra-args
"malum_pad=1 malum_pad_log=1" (for touch "malum_pad=1 malum_touch=1 malum_touch_log=1 malum_buttons=1
malum_buttons_log=1") and
qemu-system-aarch64 ... -serial unix:SOCKET,server,nowait

Says "ready" until macOS sends the set-up command, then uses every control once, with bytes lost on the way, and goes
silent with a button held down. The console must show each step's line, and nothing else. With
"touch", plays the touchscreen and the volume keys instead, over the same link.
"""
from __future__ import annotations

import socket
import struct
import sys
import time

MAGIC = bytes((0xA5, 0xD3, 0x5A, 0x3D))
SET_UP = bytes((5, 1, 0, 0, 0, 5, 0, 0, 0, 4))
REST = {"l2": 1786, "r2": 1808, "lx": -57, "ly": 42, "rx": 9, "ry": 4}
BUTTONS = {"B": 15, "A": 14, "Y": 13, "X": 12, "Right": 11, "Left": 10, "Down": 9, "Up": 8, "Back": 7, "Home": 6, "R3": 5,
           "L3": 4, "Start": 3, "Select": 2, "R1": 1, "L1": 0}


def frame(sequence: int, command: int, payload: bytes) -> bytes:
    body = bytes((sequence & 255, command)) + struct.pack("<H", len(payload)) + payload
    checksum = 0
    for b in body:
        checksum ^= b
    return MAGIC + body + bytes((checksum,))


class Pad:
    def __init__(self, link: socket.socket) -> None:
        self.link, self.sequence, self.received = link, 0, b""

    def send(self, command: int, payload: bytes, lose: slice | None = None) -> None:
        self.sequence += 1
        data = bytearray(frame(self.sequence, command, payload))
        if lose:
            del data[lose]
        self.link.sendall(data)

    def report(self, seconds: float, buttons: tuple[str, ...] = (), lose: slice | None = None, **axes: int) -> None:
        bits = sum(1 << BUTTONS[b] for b in buttons)
        payload = struct.pack(">H", bits) + struct.pack("<6h", *(REST | axes).values())
        for i in range(max(1, round(seconds / 0.008))):
            self.send(2, payload, lose if i % 5 == 2 else None)
            time.sleep(0.008)

    def touch(self, seconds: float, x: int | None = None, y: int = 0, finger: int = 1) -> None:
        """Frames as the touch chip sends them, for a finger at a pixel of the panel, or for none."""
        self.touches(seconds, [] if x is None else [(x, y)], finger)

    def touches(self, seconds: float, places: list[tuple[int, int]], first: int = 1) -> None:
        """The same for up to five fingers, numbered from `first` on."""
        data = bytearray()
        for i, (x, y) in enumerate(places):
            raw = 749 - x
            data += bytes(((first + i) << 4 | 6, raw >> 4, y >> 4, (raw & 15) << 4 | y & 15, 40))
            if i == 0:
                data += bytes((len(places), 0xAB))
        if len(places) > 1:
            data.append(0xAB)
        for _ in range(max(1, round(seconds / 0.016))):
            self.send(0x10, bytes(data) or bytes((0, 0, 0, 0, 0, 0, 0xAB)))
            time.sleep(0.016)

    def volume(self, up: bool = False, down: bool = False) -> None:
        self.send(0x11, struct.pack("<H", 0xFFFF & ~(up | down << 1)))
        time.sleep(0.3)

    def brightness(self, up: bool = False, down: bool = False) -> None:
        """The keys that boards/experimental/retroid-pocket-4-pro/kext/mt6893_backlight.cpp has only in QEMU."""
        self.send(0x11, struct.pack("<H", 0xFFFF & ~(up << 8 | down << 9)))
        time.sleep(0.3)

    def wait_for_set_up(self) -> None:
        self.link.settimeout(0.1)
        while SET_UP not in self.received:
            self.send(1, b"\x01")
            try:
                self.received += self.link.recv(4096)
            except TimeoutError:
                pass


def play_touch(pad: Pad) -> None:
    for name, x, y in (("top left", 700, 50), ("top right", 700, 1280), ("low left", 50, 50), ("low right", 50, 1280),
                       ("middle", 375, 667)):
        print(f"tap, {name} in landscape", flush=True)
        pad.touch(0.1, x, y)
        pad.touch(0.5)
    print("hold still", flush=True)
    pad.touch(1.0, 375, 667)
    pad.touch(0.5)
    print("drag right in landscape", flush=True)
    for step in range(30):
        pad.touch(0.016, 375, 400 + 15 * step)
    pad.touch(0.5)
    print("a finger that is never lifted", flush=True)
    pad.touch(0.2, 200, 300)
    pad.touch(0.016, 260, 300)
    time.sleep(1.5)
    pad.touch(0.1)
    for name in ("up", "down"):
        print(f"volume {name}", flush=True)
        pad.volume(**{name: True})
        pad.volume()


def main() -> None:
    with socket.socket(socket.AF_UNIX) as link:
        link.connect(sys.argv[1])
        pad = Pad(link)
        pad.wait_for_set_up()
        print("macOS sent the set-up command:", pad.received[:19].hex(" "), flush=True)
        pad.report(1)
        if sys.argv[2:] == ["touch"]:
            play_touch(pad)
            print("done", flush=True)
            return
        steps = [(name, {"buttons": (name,)}) for name in BUTTONS]
        steps += [("L2", {"l2": 538}), ("R2", {"r2": 376})]
        steps += [(f"{stick} stick {way}", {axis: value}) for stick, x, y in (("left", "lx", "ly"), ("right", "rx", "ry"))
                  for way, axis, value in (("up", y, 1276), ("right", x, -1184), ("down", y, -1272), ("left", x, 1323))]
        for name, state in steps:
            print(name, flush=True)
            pad.report(1.0, **state)
            pad.report(1.0)
        for start in range(23):
            print(f"idle, losing bytes from {start} on", flush=True)
            pad.report(0.2, lose=slice(start, start + 1 + start % 4))
        pad.report(0.1)
        print("A, then silence", flush=True)
        pad.report(0.5, ("A",))
        time.sleep(1)
        print("done", flush=True)


if __name__ == "__main__":
    main()

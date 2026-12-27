#!/usr/bin/env python3
"""Build MalumCpuMetal.bundle: the Metal plug-in with every GPU path off, for machines whose GPU has no driver yet.

WindowServer needs a Metal device. This one draws the desktop with the plug-in's own CPU code, which is also the
reference for the GPU back ends, and leaves showing it to the display driver's SwapSubmit. Applications get no render or
compute pipelines. Used by the MT6893 port (malum-kext/mt6893_accel.cpp). Same inputs as build_malum_metal.py.
"""
import build_malum_metal as base

NAME = "MalumCpuMetal"


def main() -> None:
    base.INFO_PLIST = base.INFO_PLIST.replace(base.IDENTIFIER, f"com.malum.{NAME}").replace(base.NAME, NAME)
    base.NAME = NAME
    base.WORK = base.PROJECT / "build/graphics" / NAME
    base.INC, base.TBD = base.WORK / "inc", base.WORK / "tbd"
    base.BUNDLE = base.SCRATCH / f"{NAME}.bundle"
    base.EXTRA_CFLAGS = ["-DMALUM_CPU_METAL=1"]
    base.main()


if __name__ == "__main__":
    main()

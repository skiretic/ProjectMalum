#!/usr/bin/env python3
"""Build MalumG77Metal.bundle: the Metal plug-in whose compositor draws with a Mali-G77 (malum-metal/g77).

It is MalumCpuMetal (build_cpu_metal.py) with the compositor's GPU path on: WindowServer's own draws go to the GPU, what the
compositor declines and compute kernels stay on the CPU, and applications get no Metal device yet. Used with
malum-kext/mt6893_gpu_client.cpp. Same inputs as build_malum_metal.py, and before it "PLUGIN=1 g77/build_valkyrie.sh".
"""
import os
import subprocess

import build_malum_metal as base

NAME = "MalumG77Metal"
AIR = ("air_reflect.o", "air_stitch.o")  # what Metal asks about functions; pipelines from AIR are not there yet (g77/no_air.c)


def main() -> None:
    out = base.PROJECT / "build/g77/plugin"
    env = {"VALKYRIE_BUILD": str(base.PROJECT / "build/g77/valkyrie-plugin"), **os.environ}
    subprocess.run(["bash", base.GRAPHICS / "g77/build.sh", "plugin"], env=env, check=True)
    base.INFO_PLIST = base.INFO_PLIST.replace(base.IDENTIFIER, f"com.malum.{NAME}").replace(base.NAME, NAME)
    base.NAME = NAME
    base.WORK = base.PROJECT / "build/graphics" / NAME
    base.INC, base.TBD = base.WORK / "inc", base.WORK / "tbd"
    base.BUNDLE = base.SCRATCH / f"{NAME}.bundle"
    base.EXTRA_CFLAGS = ["-DMALUM_CPU_METAL=1", "-DMALUM_G77_METAL=1"]
    base.MFCS_OBJECTS = [base.OUT / "obj" / name for name in AIR]
    base.MFWS_LIBS = [out / "libg77.a", *(out / "plugin.libs").read_text().split()]
    base.main()


if __name__ == "__main__":
    main()

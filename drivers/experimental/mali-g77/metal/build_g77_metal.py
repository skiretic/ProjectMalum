#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Build MalumG77Metal.bundle: the Metal plug-in whose compositor draws with a Mali-G77 (drivers/experimental/mali-g77/metal).

It is MalumCpuMetal (build_cpu_metal.py) with the GPU paths on: WindowServer's own draws go to the compositor (mfws), its
other pipelines and its kernels to the GPU from their AIR (mfcs, mfrp), and what these decline stays on the CPU.
Applications get no Metal device yet. Used with
drivers/experimental/mt6893/mt6893_gpu_client.cpp. Same inputs as build_malum_metal.py, and before it "PLUGIN=1 build_valkyrie.sh".
"""
import os
import subprocess
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[4] / "drivers/v3d71/metal"))
import build_malum_metal as base  # noqa: E402

NAME = "MalumG77Metal"
AIR = ("air2nir.o", "air_math.o", "air_bc.o", "air_stitch.o", "air_reflect.o", "mfcs.o", "air2nir_passes.o")


def main() -> None:
    out = base.PROJECT / "build/g77/plugin"
    env = {"VALKYRIE_BUILD": str(base.PROJECT / "build/g77/valkyrie-plugin"), **os.environ}
    subprocess.run(["bash", Path(__file__).resolve().parent / "build.sh", "plugin"], env=env, check=True)
    base.INFO_PLIST = base.INFO_PLIST.replace(base.IDENTIFIER, f"com.malum.{NAME}").replace(base.NAME, NAME)
    base.NAME = NAME
    base.WORK = base.PROJECT / "build/graphics" / NAME
    base.INC, base.TBD = base.WORK / "inc", base.WORK / "tbd"
    base.BUNDLE = base.SCRATCH / f"{NAME}.bundle"
    base.EXTRA_CFLAGS = ["-DMALUM_CPU_METAL=1", "-DMALUM_G77_METAL=1"]
    base.MFCS_OBJECTS = [out / "obj" / name for name in AIR]
    base.MFWS_LIBS = [out / "libg77.a", *(out / "plugin.libs").read_text().split()]
    base.main()


if __name__ == "__main__":
    main()

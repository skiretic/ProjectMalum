# SPDX-License-Identifier: MIT
"""platform::wait_us_until(): the condition counts even if the thread lost the CPU until after the time was up."""

import shutil
import subprocess
import tempfile
import unittest
from pathlib import Path

import source_tree

PROGRAM = r"""
#include <cstdint>
#include <cstdio>
static uint64_t g_now = 1000u, g_lost; /* the CPU is gone for g_lost between two steps, once */
static uint64_t now_usec() { return g_now; }
static void kpi_IODelay(uint32_t us) { g_now += us; }
#include "wait.inc"
static int check(const char *what, bool ok) {
    if (!ok) std::fprintf(stderr, "FAIL %s\n", what);
    return ok ? 0 : 1;
}
int main() {
    int bad = 0;
    /* The device needs 10 us. The thread looks too early, then loses the CPU for longer than it may wait. */
    uint64_t done = g_now + 10u;
    g_lost = 500u;
    bad += check("done in time, seen late", wait_us_until(200u, 1u, [&] {
        const bool yes = g_now >= done;
        g_now += g_lost;
        g_lost = 0u;
        return yes;
    }));
    /* Never done: it ends, and not before the time is up nor long after it. */
    uint64_t start = g_now;
    bad += check("never done", !wait_us_until(200u, 5u, [] { return false; }));
    bad += check("when it gives up", g_now - start >= 200u && g_now - start <= 210u);
    /* Without time it looks once and doesn't wait. */
    int looks = 0;
    start = g_now;
    bad += check("no time, not done", !wait_us_until(0u, 5u, [&] { ++looks; return false; }));
    bad += check("one look", looks == 1 && g_now == start);
    bad += check("no time, done", wait_us_until(0u, 5u, [] { return true; }));
    return bad ? 1 : 0;
}
"""


class TestWaitUsUntil(unittest.TestCase):
    def test_wait(self):
        cxx = shutil.which("clang++") or shutil.which("g++")
        if not cxx:
            raise unittest.SkipTest("no host C++ compiler")
        source = (source_tree.KEXT / "platform_helpers.hpp").read_text()
        at = source.index("template <typename Pred>\ninline bool wait_us_until(")
        with tempfile.TemporaryDirectory() as tmp:
            (Path(tmp) / "wait.inc").write_text(source[at:source.index("\n}\n", at) + 3])
            (Path(tmp) / "wait.cpp").write_text(PROGRAM)
            exe = Path(tmp) / "wait"
            subprocess.run([cxx, "-std=c++20", "-O1", "-Wall", "-Wextra", "-Werror", Path(tmp) / "wait.cpp", "-o", exe],
                           check=True)
            run = subprocess.run([exe], capture_output=True, text=True, timeout=20)
            self.assertEqual(run.returncode, 0, run.stderr)


if __name__ == "__main__":
    unittest.main()

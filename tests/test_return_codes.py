"""The IOKit return codes written down in vma2_kpi.hpp have the values of Apple's IOReturn.h."""

import re
import shutil
import subprocess
import unittest
from pathlib import Path

import source_tree

HEADER = "System/Library/Frameworks/IOKit.framework/Headers/IOReturn.h"


def apple_codes():
    if not shutil.which("xcrun"):
        return None
    sdk = subprocess.run(["xcrun", "--show-sdk-path"], capture_output=True, text=True).stdout.strip()
    header = Path(sdk) / HEADER
    if not sdk or not header.is_file():
        return None
    found = re.findall(r"#define\s+(kIOReturn\w+)\s+iokit_common_err\((0x[0-9a-f]+)\)", header.read_text())
    return {name: 0xE0000000 | int(code, 16) for name, code in found}


class TestReturnCodes(unittest.TestCase):
    def test_values_are_apples(self):
        apple = apple_codes()
        if apple is None:
            self.skipTest("needs Apple's IOReturn.h")
        text = (source_tree.KEXT / "vma2_kpi.hpp").read_text()
        ours = re.findall(r"IOReturn (kIOReturn\w+) = static_cast<IOReturn>\((0x[0-9a-f]+)U\);", text)
        self.assertGreater(len(ours), 10)
        for name, value in ours:
            with self.subTest(name):
                self.assertEqual(int(value, 16), apple[name])


if __name__ == "__main__":
    unittest.main()

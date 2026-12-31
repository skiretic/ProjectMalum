#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""The passes that blur a shadow, out of what "SAVE=FOLDER ca_draws PLUGIN shadows CASE > FOLDER.txt" wrote, one per line for
test_shadow_blur: N, edr, sizes, the place in the picture at the first pixel, the rectangle that is drawn, fragment buffer 1 in hex,
and the files with what the pass reads and draws. shadow_passes.py FOLDER.txt ..."""
import glob, re, struct, sys

def bound(text, kind, slot):
    m = re.search(r"  %s %d, \d+ bytes\n((?:    .*\n?)*)" % (kind, slot), text)
    rows = [re.match(r"\s+\d+:((?: [0-9a-f]{2})+)", l).group(1) for l in m.group(1).splitlines() if l.strip()] if m else []
    return bytes(int(x, 16) for r in rows for x in r.split())

for name in sys.argv[1:]:
    text = open(name).read()
    for p in re.finditer(r"pass (\d+) draws into picture (\d+), (\d+) x (\d+).*?\n(.*?)(?=\npass \d+ draws|\Z)", text, re.S):
        number, to, W, H = (int(p.group(i)) for i in range(1, 5))
        for d in re.finditer(r"pass \d+ draw \d+: \w+ and narrow_blur_(\d+)_frag_lph,.*?\n(.*?)(?=\npass |\Z)", p.group(5), re.S):
            b = d.group(2)
            source, w, h = (int(x) for x in re.search(r"fragment texture \d+: picture (\d+), (\d+) x (\d+)", b).groups())
            v = [[float(x) for x in m] for m in re.findall(r"vertex \d+: \[0\] (\S+) (\S+) \S+ \S+ \[1\] (\S+) (\S+)", b)][:3]
            m = struct.unpack("<16f", bound(b, "vertex buffer", 2)[:64])
            x = [(m[0] * q[0] + m[12] + 1) * W / 2 for q in v]
            y = [(1 - (m[5] * q[1] + m[13])) * H / 2 for q in v]
            # a texel for each pixel, or the numbers below say nothing
            if abs(x[1] - x[0] - v[1][2] + v[0][2]) > 1e-3 or abs(y[2] - y[1] - v[2][3] + v[1][3]) > 1e-3:
                sys.exit("%s: pass %d isn't drawn 1 : 1" % (name, number))
            x0, x1, y0, y1 = (round(k) for k in (x[0], x[1], y[1], y[2]))
            edr = struct.unpack("<e", bound(b, "fragment buffer", 6)[:2])[0]
            at = name[:-4] + "/*/pass%d-" % number
            files = [glob.glob(at + "read-picture%d-level0-*" % source)[0], glob.glob(at + "drawn-picture%d-level0-*" % to)[0]]
            print(d.group(1), edr, w, h, W, H, v[0][2] - x0, v[1][3] - y0, max(x0, 0), max(y0, 0), min(x1, W), min(y1, H), bound(b, "fragment buffer", 1)[:80].hex(), *files, sep="\t")

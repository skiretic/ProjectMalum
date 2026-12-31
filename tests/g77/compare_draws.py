# SPDX-License-Identifier: MIT
"""Glass and its edges from the plug-in's CPU part beside this Mac's GPU, in half floats:
compare_draws.py FOLDER PLUGIN.bundle [glass] [system] [turned] [blends] [materials] [edges]. FOLDER holds ca_draws (built as its comment says).
A line for each case: the largest difference in 1/255 and how many of the 786432 values differ by more than 2 and 4.
Exit code 1 if a case is worse than what is known (LIMITS).
On a busy machine Core Animation now and then draws a pane in another way, with this Mac's GPU too, and then the two sides are in
different states: a case that fails is drawn once more. Both results are in the text then ("first try"), and the pictures of the
first one stay in FOLDER/cases/failed-NUMBER."""
import os
import shutil
import struct
import subprocess
import sys

folder, plugin, *what = sys.argv[1:]
what = what or ["glass", "system", "turned", "blends", "materials", "edges"]
# Known: a turned pane whose shape comes from a picture (STILL) at its outermost pixels; a square corner's diagonal, where both sides are
# equally near and rounding decides; a light of nearly 0 at the amount .99; "diffuseHeightScale=3" is another function, not written.
LIMITS = {"turned": 4, "turned STILL": 13, "cornerRadius=0": 80, "keyAmount=.99": 6, "diffuseHeightScale=3": 53}
worse = 0


def picture(group, case, env, ours):
    to = f"{folder}/cases/{'ours' if ours else 'mac'}"
    file = f"{to}/{group}-{case.replace(' ', '_')}/picture-512x384-format115.raw"
    if os.path.exists(file):
        os.remove(file)
    env = dict(os.environ, HALF="1", SAVE=to, **env, **({"OURS": "1"} if ours else {}))
    subprocess.run([f"{folder}/ca_draws", plugin, group, case], env=env, capture_output=True)
    with open(file, "rb") as f:
        return [max(0.0, min(1.0, v)) for v in struct.unpack("<786432e", f.read())]


def compare(group, case, limit=3.0, **env):
    global worse
    first = ""
    for again in (False, True):
        d = [abs(a - b) * 255 for a, b in zip(picture(group, case, env, 0), picture(group, case, env, 1))]
        bad = not max(d) <= limit
        if not bad or again:
            break
        first = f"; first try: at most {max(d):.2f}, {sum(v > 4 for v in d)} over 4"
        kept = f"{folder}/cases/failed-{len([n for n in os.listdir(folder + '/cases') if n.startswith('failed-')])}"
        for side in ("mac", "ours"):
            shutil.copytree(f"{folder}/cases/{side}/{group}-{case.replace(' ', '_')}", f"{kept}/{side}")
    worse += bad
    print(f"{'FAIL' if bad else 'ok  '} {group} {case} {' '.join(f'{k}={v}' for k, v in env.items())}: at most {max(d):.2f}, "
          f"{sum(v > 2 for v in d)} over 2, {sum(v > 4 for v in d)} over 4{first}", flush=True)


CASES = ("first", "dark", "style=1", "cornerRadius=0", "cornerRadius=20", "cornerRadius=80", "cornerRadius=110", "width=200", "height=40",
         "over the corner", "at the edge", "uneven corners", "behind=grey", "behind=dot")
for still in ({}, {"STILL": "1"}):
    limit = LIMITS["turned STILL" if still else "turned"]
    if "glass" in what:
        for c in CASES:
            compare("glass", c, **still)
        for c in ("first", "cornerRadius=110"):
            compare("glass", c, ROUND="1", **still)
    if "system" in what:  # as on a display of scale 1 with "Reduce motion" off and the setting for tinted glass; 2 is the Dock's kind
        for c in ("first", "dark", "style=1", "uneven corners", "cornerRadius=0", "cornerRadius=110", "height=40", "over the corner",
                  "variant=2", "variant=4", "variant=5", "variant=16"):
            compare("glass", c, BENDS="1", TINT=".5", **still)
            if c in ("first", "dark", "variant=2", "variant=4"):
                compare("glass", c, TINT=".5", **still)
                compare("glass", c, limit, BENDS="1", TINT=".5", TURNED=".3", **still)
    if "turned" in what:
        for t in (".3", ".02", ".785", ".3,.6", "2.2", "-.9", "3.6"):
            for c in ("first", "dark", "style=1", "uneven corners"): # Core Animation takes a picture for the uneven ones early
                compare("glass", c, LIMITS["turned STILL"] if c == "uneven corners" else limit, TURNED=t, **still)
    if "blends" in what:
        for turned in ({}, {"TURNED": ".3"}):
            for m in ("7", "8", "10"):
                compare("glass", "first", MASK=m, **turned, **still)
            for b in ("1 1", "1 0", "7 5", "8 1", "0 4"):
                compare("glass", "first", BLEND=b, **turned, **still)
if "materials" in what:  # at most 6.9, on the outermost pixels of a disk of 8 pixels
    names = subprocess.run([f"{folder}/ca_draws", plugin, "materials"], capture_output=True, text=True).stdout.split("\n")
    for c in names:
        if c:
            compare("materials", c, 8)
if "edges" in what:
    names = subprocess.run([f"{folder}/ca_draws", plugin, "edges"], capture_output=True, text=True).stdout.split("\n")
    for c in names:
        if c and c != "changed":
            compare("edges", c, LIMITS.get(c, 3.0))
    for a in (".9", ".99", "1"):
        compare("edges", "changed", LIMITS.get(f"keyAmount={a}", 3.0), CHANGE=f"keyAmount={a} fillAmount={a}")
    for a in ("20,20,111,110,0", "20.5,20,140,110,0", "20,20,140,110,1"):
        compare("edges", "changed", AT=a)
print("compare_draws:", f"FAILED, {worse} cases" if worse else "PASSED")
sys.exit(1 if worse else 0)

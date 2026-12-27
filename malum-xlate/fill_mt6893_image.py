#!/usr/bin/env python3
"""Fill the volumes that build_mt6893_image.py made. It needs root, only because the files belong to root and others.

Run the command that `build_mt6893_image.py attach` prints. As root this script runs hdiutil info and diskutil info
(both read only), then mount for the five volumes below the mount directory, and umount at the end. A sandboxed process
cannot mount, so only the part between them, which writes, runs in a second process inside a sandbox: it denies every
write outside the mount directory, disk devices included. That part runs ditto from volume to volume, and Python's own
file calls.
"""
from __future__ import annotations

import argparse
import filecmp
import os
import plistlib
import re
import shutil
import signal
import subprocess
import sys
import time
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import build_nvme_image as nvme  # noqa: E402

VOLUMES = ("system", "data", "preboot", "systemos", "appos")
WRITABLE = ("system", "data", "preboot")
STOP_SIGNALS = (signal.SIGINT, signal.SIGTERM, signal.SIGHUP)
REPORT = "local.malum.report"
# To the console, which the RAM log keeps: proof that launchd runs our job, then a sign of life and what is slow.
# The boot-arg malum_run=SECONDS ends a test in an orderly way: a restart, that long after the kernel's start.
REPORT_SCRIPT = """exec >/dev/console 2>&1
echo "[report] $(sw_vers | tr '\\n' ' ')"
echo "[report] $(sysctl -n kern.version)"
mount
run=$(sysctl -n kern.bootargs | tr ' ' '\\n' | sed -n 's/^malum_run=\\([0-9][0-9]*\\)$/\\1/p')
boot=$(sysctl -n kern.boottime | sed 's/^{ sec = \\([0-9]*\\).*/\\1/')
n=0
while :; do
  echo "[report] $((n * 60)) s: $(uptime) | $(sysctl -n vm.swapusage) | cores $(sysctl -n hw.activecpu)"
  ps -Aceo pcpu,rss,comm -r | head -6
  if [ -n "$run" ] && [ $(($(date +%s) - boot)) -ge "$run" ]; then
    echo "[report] malum_run=$run: restarting"
    sync
    shutdown -r now
    exit
  fi
  n=$((n + 1))
  sleep 60
done
"""


def output(*cmd: str) -> bytes:
    return subprocess.run(cmd, check=True, stdout=subprocess.PIPE).stdout


def require_from_image(device: str, image: str) -> None:
    """The volume must lie on the attached disk image that it is said to come from."""
    if not re.fullmatch(r"/dev/disk\d+s\d+", device):
        sys.exit(f"{device} is not an APFS volume")
    stores = plistlib.loads(output("/usr/sbin/diskutil", "info", "-plist", device)).get("APFSPhysicalStores", [])
    disks = {re.sub(r"s\d+$", "", s["APFSPhysicalStore"]) for s in stores}
    for entry in plistlib.loads(output("/usr/bin/hdiutil", "info", "-plist"))["images"]:
        if os.path.realpath(entry["image-path"]) == os.path.realpath(image):
            own = {e["dev-entry"].replace("/dev/", "", 1) for e in entry["system-entities"]}
            if len(disks) == 1 and disks <= own:
                return
    sys.exit(f"{device} does not come from {image}: nothing was changed")


def mount(device: str, at: Path, writable: bool, rehearse: bool) -> None:
    options = "nobrowse," + ("noowners" if rehearse else "owners") + ("" if writable else ",rdonly")
    subprocess.run(["/sbin/mount", "-t", "apfs", "-o", options, device, str(at)], check=True)
    line = next(x for x in output("/sbin/mount").decode().splitlines() if x.startswith(f"{device} on {at} ("))
    print(line, flush=True)
    if writable == ("read-only" in line) or rehearse != ("noowners" in line):
        sys.exit(f"{device} is not mounted as asked")


def unmount(at: Path) -> bool:
    """Right after the writes a volume can be busy for some seconds, so try for a minute."""
    for _ in range(30):
        if not os.path.ismount(at) or subprocess.run(["/sbin/umount", str(at)], check=False).returncode == 0:
            return True
        time.sleep(2)
    return False


def stop_once(number: int, _frame: object) -> None:
    """Ctrl-C, kill or a closed window: end the writing part, unmount, and let nothing interrupt that."""
    for n in STOP_SIGNALS:
        signal.signal(n, signal.SIG_IGN)
    sys.exit(128 + number)


def run_group(cmd: list[str]) -> int:
    """Run a command in a process group of its own, and end the whole group (ditto too) if this script is stopped."""
    child = subprocess.Popen(cmd, start_new_session=True)
    try:
        return child.wait()
    except BaseException:
        try:
            os.killpg(child.pid, signal.SIGKILL)
        except ProcessLookupError:
            pass
        child.wait()
        raise


def copy(src: Path, dst: Path, rehearse: bool) -> None:
    """ditto keeps owners, flags and attributes. Only root may set some of the flags, so a rehearsal copies without."""
    cmd = ["/bin/cp", "-RX", f"{src}/", str(dst)] if rehearse else ["/usr/bin/ditto", str(src), str(dst)]
    print("+", *cmd, flush=True)
    subprocess.run(cmd, check=True)


def fill(at: dict[str, Path], rehearse: bool) -> None:
    system, data = at["system"], at["data"]
    copy(system / "System/Library/Templates/Data", data, rehearse)
    nvme.provision_data(data, None, None, hostname="rp4pro")
    job = {"Label": REPORT, "RunAtLoad": True, "ProgramArguments": ["/bin/sh", "-c", REPORT_SCRIPT]}
    nvme.root_file(data / f"Library/LaunchDaemons/{REPORT}.plist", plistlib.dumps(job))
    nvme.root_file(data / "private/var/db/.AppleSetupDone", b"")

    # The shim rewrites pointer authentication in code pages, which this test would find; launchd then panics. true is
    # Apple's own, so the trust cache knows it.
    test, true = system / "usr/libexec/cc_fips_test", system / "usr/bin/true"
    test.rename(test.with_name("cc_fips_test.orig"))
    shutil.copyfile(true, test)
    os.chown(test, 0, 0)
    test.chmod(0o755)

    for name, cryptex in (("systemos", "OS"), ("appos", "App")):
        target = at["preboot"] / "Cryptexes" / cryptex
        target.mkdir(parents=True, exist_ok=True)
        os.chown(target.parent, 0, 0)
        copy(at[name], target, rehearse)


def verify(at: dict[str, Path], rehearse: bool) -> None:
    problems = []
    if not filecmp.cmp(at["system"] / "usr/bin/true", at["system"] / "usr/libexec/cc_fips_test", shallow=False):
        problems.append("cc_fips_test was not replaced")
    if not rehearse:
        caches = at["preboot"] / "Cryptexes/OS/System/Library/dyld"
        if not (caches / "dyld_shared_cache_arm64e").is_file():
            problems.append(f"no dyld shared cache in {caches}")
        for path in (f"Library/LaunchDaemons/{REPORT}.plist", "private/var/db", "private/var/root"):
            if (at["data"] / path).stat().st_uid != 0:
                problems.append(f"{path} does not belong to root")
        version = plistlib.loads((at["system"] / "System/Library/CoreServices/SystemVersion.plist").read_bytes())
        if version["ProductBuildVersion"] != "26C91":
            problems.append(f"the system is {version['ProductBuildVersion']}")
    for name in ("Data", "OS", "App"):
        root = {"Data": at["data"], "OS": at["preboot"] / "Cryptexes/OS", "App": at["preboot"] / "Cryptexes/App"}[name]
        print(f"{name}: {sum(len(files) for _, _, files in os.walk(root)):,} files", flush=True)
    if problems:
        sys.exit("\n".join(problems))


def sandboxed() -> bool:
    """Whether a write next to this script is refused."""
    probe = Path(__file__).resolve().with_name(".fill-write-test")
    try:
        probe.touch()
    except PermissionError:
        return True
    probe.unlink()
    return False


def main() -> None:
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("--mount-dir", type=Path, required=True)
    ap.add_argument("--rehearse", action="store_true", help="run without root on test images: owners are not set")
    ap.add_argument("--inside", action="store_true", help=argparse.SUPPRESS)
    for name in VOLUMES:
        ap.add_argument(f"--{name}", metavar="DEVICE=IMAGE")
    args = ap.parse_args()
    if (os.geteuid() == 0) == args.rehearse:
        sys.exit("run with sudo, or with --rehearse and without")
    mounts = args.mount_dir.resolve()
    at = {name: mounts / name for name in VOLUMES}
    if args.inside:
        if not sandboxed():
            sys.exit("not in the sandbox: nothing was changed")
        if args.rehearse:
            os.chown = lambda *_args, **_options: None
        fill(at, args.rehearse)
        verify(at, args.rehearse)
        return

    if '"' in str(mounts):
        sys.exit("the mount directory's name must not contain a quote")
    given, images = {}, {}
    for name in VOLUMES:
        given[name], _, images[name] = (getattr(args, name) or "").partition("=")
        require_from_image(given[name], images[name])
        if os.path.ismount(at[name]):
            sys.exit(f"{at[name]} is in use: something is mounted there")
    profile = f'(version 1)(allow default)(deny file-write*)(allow file-write* (subpath "{mounts}")(literal "/dev/null"))'
    mounted: list[str] = []
    for number in STOP_SIGNALS:
        signal.signal(number, stop_once)
    try:
        for name in VOLUMES:
            at[name].mkdir(exist_ok=True)
            mounted.append(name)
            mount(given[name], at[name], name in WRITABLE, args.rehearse)
        for name in VOLUMES:  # again: a number could have passed to another disk between the first check and the mount
            require_from_image(given[name], images[name])
        code = run_group(["/usr/bin/sandbox-exec", "-p", profile, sys.executable, "-I", "-B", __file__, "--inside",
                          "--mount-dir", str(mounts), *(["--rehearse"] if args.rehearse else [])])
    finally:
        os.sync()
        busy = [str(at[name]) for name in reversed(mounted) if not unmount(at[name])]
        if busy:
            print("STILL MOUNTED:", *busy, file=sys.stderr, flush=True)
    if code:
        sys.exit("NOT filled. Start again with build_mt6893_image.py create")
    if busy:
        sys.exit("filled, but unmount the volumes named above before the next step")
    print("filled. Next: build_mt6893_image.py detach, then check")


if __name__ == "__main__":
    main()

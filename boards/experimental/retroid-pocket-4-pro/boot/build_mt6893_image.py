#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
# The steps and their commands follow Malum's boards/raspberry-pi-5/installer/build_nvme_image.py (MIT), which follows
# Pectin's tools by Cosmo (THIRD_PARTY_NOTICES.md, "Pectin installer"), and the ROCK 5B port's
# build_rk3588_sd_image.py (pull request 57 of Project Malum) by Sven Guenther (0x6e3078, MIT).
"""Build the macOS 27.3.1 disk of the MediaTek MT6893 port (Retroid Pocket 4 Pro) on a Mac.

usage: build_mt6893_image.py images IPSW --rootfs-dir DIR [--fetch-key]
       build_mt6893_image.py create --rootfs-dir DIR --out IMAGE
       build_mt6893_image.py attach --rootfs-dir DIR --out IMAGE     prints the command for fill_mt6893_image.py
       build_mt6893_image.py detach --rootfs-dir DIR --out IMAGE
       build_mt6893_image.py check --out IMAGE

The result is a complete disk of 48 GiB with 4096-byte blocks. On the device it lies inside one partition of the card,
and the storage driver shows macOS only this disk. GPT: the iSC container (iSCPreboot, xART, Hardware), then the main
container (System copied block for block from the OS image, Data, Preboot, VM), which comes last so that it can grow.

Nothing here needs root, because an attached image belongs to who attached it. Only the files need it, for their
owners: fill_mt6893_image.py, between attach and detach. Every command that writes to a disk device first checks that
the device is one of the images named here.
"""
from __future__ import annotations

import argparse
import hashlib
import os
import plistlib
import re
import shutil
import subprocess
import sys
import uuid
import zipfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[4]
sys.path[:0] = [str(ROOT / folder) for folder in ("core/installer", "core/kernel", "boards/raspberry-pi-5/installer", "boards/raspberry-pi-5/boot")]
import apfs_xart  # noqa: E402
import build_nvme_image as nvme  # noqa: E402
import gpt  # noqa: E402

BLOCK = 4096
TOTAL_BLOCKS = 48 * (1 << 30) // BLOCK
ISC_FIRST, ISC_LAST = 256, 524543
MAIN_FIRST = ISC_LAST + 1
ALIGN = 256  # 1 MiB
IMAGES = {"OS": "141-78788-090.dmg", "Cryptex1,SystemOS": "141-78703-092.dmg", "Cryptex1,AppOS": "141-78526-093.dmg"}
OS_DMG, SYSTEMOS_DMG, APPOS_DMG = IMAGES.values()
MIN_FREE = 60 << 30  # the image's data and some reserve; the file itself is sparse
RAW = ("-imagekey", "diskimage-class=CRawDiskImage", "-blocksize", str(BLOCK), "-nomount")


def attached(image: Path) -> str | None:
    """The disk that this image file is attached as, or None."""
    for entry in nvme.plist("hdiutil", "info", "-plist")["images"]:
        if os.path.realpath(entry["image-path"]) == os.path.realpath(image):
            containers = {c["ContainerReference"] for c in nvme.plist("diskutil", "apfs", "list", "-plist")["Containers"]}
            own = {re.sub(r"(disk\d+)s\d+$", r"\1", e["dev-entry"]) for e in entry["system-entities"]}
            own = {d for d in own if d.removeprefix("/dev/") not in containers}
            if len(own) != 1:
                sys.exit(f"{image} is attached as {own}, expected one disk")
            return own.pop()
    return None


def require_ours(device: str, image: Path) -> None:
    """Refuse a device that is not a virtual disk made from this image file."""
    disk = re.fullmatch(r"(/dev/disk\d+)(s\d+)?", device)
    if (not disk or attached(image) != disk[1]
            or nvme.plist("diskutil", "info", "-plist", disk[1]).get("VirtualOrPhysical") != "Virtual"):
        sys.exit(f"{device} is not the attached {image}: nothing was written")


def attach_own(image: Path, *opts: str) -> str:
    if attached(image):
        sys.exit(f"{image} is attached already: detach it first")
    disk = nvme.whole_disk(nvme.attach(image, *opts))
    require_ours(disk, image)
    return disk


def detach(image: Path) -> None:
    disk = attached(image)
    if disk:
        nvme.run("hdiutil", "detach", disk)


def main_last(total: int) -> int:
    """The last block of the main partition: the end of the last whole MiB before the backup GPT."""
    return (total - 6) // ALIGN * ALIGN - 1


def write_layout(image: Path, total: int, main_blocks: int) -> None:
    """A new sparse file with both partitions; the main one has main_blocks for now."""
    if main_blocks % ALIGN or MAIN_FIRST + main_blocks - 1 > main_last(total):
        sys.exit("the OS image's container does not fit")
    with image.open("xb") as f:
        f.truncate(total * BLOCK)
    with image.open("r+b") as f:
        gpt.write_table(f, total, [
            {"type": nvme.ISC_TYPE, "guid": str(uuid.uuid4()), "first_lba": ISC_FIRST, "last_lba": ISC_LAST, "name": "iSC"},
            {"type": nvme.APFS_TYPE, "guid": str(uuid.uuid4()), "first_lba": MAIN_FIRST,
             "last_lba": MAIN_FIRST + main_blocks - 1, "name": "macOS"}], uuid.uuid4(), sector=BLOCK)


def images(args: argparse.Namespace) -> None:
    """Take the three images out of the IPSW. OS and SystemOS are encrypted: with --fetch-key the key is requested
    from the server that their headers name."""
    import install_media as media

    args.rootfs_dir.mkdir(parents=True, exist_ok=True)
    with zipfile.ZipFile(args.ipsw) as ipsw:
        manifest = plistlib.loads(ipsw.read("BuildManifest.plist"))
        found = [b["Manifest"] for b in manifest["BuildIdentities"]
                 if b["Info"].get("DeviceClass") == "vma2macosap" and "Erase" in b["Info"].get("Variant", "")]
        private: dict[str, bytes] = {}
        for part, name in IMAGES.items():
            member, digest = found[0][part]["Info"]["Path"], found[0][part]["Digest"].hex()
            if member.removesuffix(".aea") != name:
                sys.exit(f"{part} is {member} in this IPSW, expected {name}")
            out = args.rootfs_dir / name
            tmp = out.with_suffix(".part")
            if out.exists():
                print(f"{out} exists")
                continue
            key = None  # aea authenticates what it decrypts; the plain image has a digest in the manifest
            if member.endswith(".aea"):
                with ipsw.open(member) as src:
                    header = src.read(1 << 16)
                url, encapsulated, wrapped = media.wkms.wkms_fields(header[12:12 + int.from_bytes(header[8:12], "little")])
                if not args.fetch_key:
                    print(f"{member} is encrypted. --fetch-key asks {url} for its key")
                    continue
                if url not in private:  # both images name the same one
                    print(f"asking {url}", flush=True)
                    private[url] = media.wkms.fetch_fcs_key(url)
                key = media.hpke_unwrap(private[url], encapsulated, wrapped)
            with ipsw.open(member) as src, tmp.open("wb") as dst:
                if key:
                    media.decrypt(src, ipsw.getinfo(member).file_size, key, dst, name)
                else:
                    shutil.copyfileobj(src, dst, 1 << 24)
            if not key and hashlib.sha384(tmp.read_bytes()).hexdigest() != digest:
                sys.exit(f"{member} does not have the digest that BuildManifest.plist names")
            tmp.rename(out)
            print(f"{out}: {out.stat().st_size:,} bytes")


def create(args: argparse.Namespace) -> None:
    os_image, out = args.rootfs_dir / OS_DMG, args.out
    if not os_image.is_file():
        sys.exit(f"missing {os_image}: see the images command")
    if out.exists():
        sys.exit(f"{out} exists; remove it first")
    out.parent.mkdir(parents=True, exist_ok=True)
    free = os.statvfs(out.parent)
    if free.f_bavail * free.f_frsize < min(MIN_FREE, args.blocks * BLOCK):
        sys.exit("not enough free space")
    tools = out.parent / "tools"
    tools.mkdir(exist_ok=True)
    grow = tools / "apfs_grow"
    nvme.build_apfs_grow(grow, tools / "apfs_grow_xart")
    src_disk = attach_own(os_image, "-readonly", "-nomount")
    try:
        src = nvme.apfs_partition(src_disk)
        size = nvme.plist("diskutil", "info", "-plist", src)["TotalSize"]
        write_layout(out, args.blocks, -(-size // (ALIGN * BLOCK)) * ALIGN)
        target = nvme.apfs_partition(attach_own(out, *RAW))
        require_ours(target, out)
        print(f"+ dd if={nvme.raw(src)} of={nvme.raw(target)} bs=4m", flush=True)
        subprocess.run(["dd", f"if={nvme.raw(src)}", f"of={nvme.raw(target)}", "bs=4m"], check=True)
    finally:
        detach(out)
        detach(os_image)

    disk = attach_own(out, *RAW)
    try:
        store = nvme.apfs_partition(disk)
        require_ours(store, out)
        nvme.run("diskutil", "apfs", "resizeContainer", store, f"{(main_last(args.blocks) - MAIN_FIRST + 1) * BLOCK}B")
        xart = nvme.make_isc(disk)
        container = nvme.container_for_store(store)
        system = nvme.volume_with_role(container, "System")
        if not system:
            sys.exit("no System-role volume in the OS image's container")
        for role, name in (("D", "Data"), ("B", "Preboot"), ("V", "VM")):
            if not nvme.volume_with_role(nvme.container_for_store(store), name):
                nvme.run("diskutil", "apfs", "addVolume", container["ContainerReference"], "APFS", name, "-role", role,
                         "-nomount")
        if not nvme.group_system_data(grow, system):
            sys.exit("System and Data could not be grouped")
    finally:
        detach(out)
    copies = apfs_xart.assign_xart(out, xart, ISC_FIRST * BLOCK, (ISC_LAST - ISC_FIRST + 1) * BLOCK)
    print(f"xART role set in {copies} superblock copies")
    check(args)


def check(args: argparse.Namespace) -> None:
    """Read-only: the table, the roles, the volume group, and fsck of both containers."""
    with args.out.open("rb") as f:
        total = f.seek(0, 2) // BLOCK
        table = gpt.partitions(f, BLOCK)
    want = [(nvme.ISC_TYPE, ISC_FIRST, ISC_LAST), (nvme.APFS_TYPE, MAIN_FIRST, main_last(total))]
    if [(p["type"], p["first_lba"], p["last_lba"]) for p in table] != want:
        sys.exit(f"unexpected partition table {table}")
    disk = attach_own(args.out, "-readonly", *RAW)
    try:
        isc = nvme.check_isc_roles(disk, True)
        main_container = nvme.container_for_store(nvme.apfs_partition(disk))
        roles = {r: v for v in main_container["Volumes"] for r in v.get("Roles", [])}
        if sorted(roles) != ["Data", "Preboot", "System", "VM"]:
            sys.exit(f"unexpected roles {sorted(roles)} in the main container")
        groups = nvme.plist("diskutil", "apfs", "listVolumeGroups", "-plist", main_container["ContainerReference"])
        grouped = [{v["DeviceIdentifier"] for v in g["Volumes"]}
                   for c in groups["Containers"] for g in c["VolumeGroups"]]
        if {roles["System"]["DeviceIdentifier"], roles["Data"]["DeviceIdentifier"]} not in grouped:
            sys.exit(f"System and Data are not one volume group: {grouped}")
        for ref in (isc, main_container["ContainerReference"]):
            nvme.run("diskutil", "verifyVolume", ref)
    finally:
        detach(args.out)
    print(f"{args.out}: table, roles, group and both file systems are good. {total} blocks of {BLOCK}, "
          f"{args.out.stat().st_blocks * 512 >> 20} MiB on disk")


def attach(args: argparse.Namespace) -> None:
    fill = Path(__file__).with_name("fill_mt6893_image.py")
    paths = [args.out, args.rootfs_dir / SYSTEMOS_DMG, args.rootfs_dir / APPOS_DMG]
    for path in paths:
        if not path.is_file():
            sys.exit(f"missing {path}")
    try:
        disk = attach_own(args.out, *RAW)
        container = nvme.container_for_store(nvme.apfs_partition(disk))
        volumes = [nvme.volume_with_role(container, role) for role in ("System", "Data", "Preboot")]
        for path in paths[1:]:
            cryptex = nvme.container_for_store(nvme.apfs_partition(attach_own(path, "-readonly", "-nomount")))
            if len(cryptex["Volumes"]) != 1:
                sys.exit(f"{path} holds {len(cryptex['Volumes'])} volumes, expected one")
            volumes.append(cryptex["Volumes"][0]["DeviceIdentifier"])
    except BaseException:
        for path in paths:
            detach(path)
        raise
    mount_dir = args.out.parent.resolve() / "mnt"
    for name in ("system", "data", "preboot", "systemos", "appos"):  # here, so that they do not belong to root
        (mount_dir / name).mkdir(parents=True, exist_ok=True)
    python = sys.executable if args.rehearse else "/Library/Developer/CommandLineTools/usr/bin/python3"
    words = [python, "-I", "-B", str(fill.resolve()), "--mount-dir", str(mount_dir)]
    for name, volume, image in zip(("system", "data", "preboot", "systemos", "appos"), volumes,
                                   [args.out] * 3 + paths[1:]):
        words += [f"--{name}", f"/dev/{volume}={image.resolve()}"]
    print(" ".join((["sudo"] if not args.rehearse else []) + words + (["--rehearse"] if args.rehearse else [])))


def detach_all(args: argparse.Namespace) -> None:
    for path in (args.out, args.rootfs_dir / SYSTEMOS_DMG, args.rootfs_dir / APPOS_DMG):
        detach(path)


def main() -> None:
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    sub = ap.add_subparsers(dest="command", required=True)
    for name, run in (("images", images), ("create", create), ("attach", attach), ("detach", detach_all), ("check", check)):
        p = sub.add_parser(name)
        p.set_defaults(run=run)
        if name == "images":
            p.add_argument("ipsw", type=Path)
            p.add_argument("--fetch-key", action="store_true", help="ask Apple's server for the key of the encrypted images")
        else:
            p.add_argument("--out", type=Path, required=True)
        if name != "check":
            p.add_argument("--rootfs-dir", type=Path, required=True)
        if name == "create":
            p.add_argument("--blocks", type=int, default=TOTAL_BLOCKS, help="size in 4096-byte blocks (default 48 GiB)")
        if name == "attach":
            p.add_argument("--rehearse", action="store_true", help="print a command that runs without root, for a test")
    args = ap.parse_args()
    if sys.platform != "darwin" or os.geteuid() == 0:
        sys.exit("run this on a Mac, and not as root")
    args.run(args)


if __name__ == "__main__":
    main()

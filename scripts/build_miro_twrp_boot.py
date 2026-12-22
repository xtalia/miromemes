#!/usr/bin/env python3
"""Embed the local ST23i TWRP recovery (not its Android installer) into a Miro boot ELF."""

import argparse
import gzip
import hashlib
import io
import re
from pathlib import Path, PurePosixPath
import stat
import struct
import subprocess
import tarfile
import tempfile
import zipfile

ROOT = Path(__file__).resolve().parents[1]
BOOT_LIMIT = 20 * 1024 * 1024
TOOLS = {
    "usr/sbin/blkid", "usr/sbin/blockdev", "usr/sbin/e2fsck", "usr/sbin/fsck.fat",
    "usr/sbin/mkfs.fat", "usr/sbin/partx", "usr/sbin/resize2fs", "usr/sbin/sfdisk",
}
LIBRARIES = (
    "libblkid.so", "libcom_err.so", "libe2p.so", "libeconf.so", "libext2fs.so",
    "libfdisk.so", "libgcc_s.so", "libncursesw.so", "libsmartcols.so", "libuuid.so",
)


def align4(n):
    return (n + 3) & ~3


def entry_name(name):
    path = PurePosixPath(name)
    if path.is_absolute() or ".." in path.parts or path == PurePosixPath("."):
        raise ValueError(f"Invalid ramdisk entry: {name}")
    return str(path)


def newc_entries(data):
    offset = 0
    while data[offset:offset + 6] == b"070701":
        fields = [int(data[i:i + 8], 16) for i in range(offset + 6, offset + 110, 8)]
        mode, size, namesize = fields[1], fields[6], fields[11]
        start = offset + 110
        name = data[start:start + namesize - 1].decode()
        offset = align4(start + namesize)
        if name == "TRAILER!!!":
            return
        if offset + size > len(data):
            break
        if name != ".":
            yield entry_name(name), (mode, data[offset:offset + size])
        offset = align4(offset + size)
    raise ValueError("Invalid newc ramdisk")


def newc(entries):
    for name in list(entries):
        for parent in PurePosixPath(name).parents:
            if parent != PurePosixPath("."):
                entries.setdefault(str(parent), (stat.S_IFDIR | 0o755, b""))
    raw = bytearray()
    for inode, name in enumerate([*sorted(entries), "TRAILER!!!"], 1):
        mode, data = entries.get(name, (0, b""))
        name = name.encode() + b"\0"
        fields = (inode, mode, 0, 0, 1, 0, len(data), 0, 0, 0, 0, len(name), 0)
        raw.extend(b"070701" + "".join(f"{field:08x}" for field in fields).encode())
        raw.extend(name)
        raw.extend(b"\0" * (-len(raw) % 4))
        raw.extend(data)
        raw.extend(b"\0" * (-len(raw) % 4))
    return raw


def boot_segments(image):
    if not image.startswith(b"\x7fELF\x01\x01\x01\x61") or not 148 <= len(image) <= BOOT_LIMIT:
        raise ValueError("Not a Miro boot ELF")
    if struct.unpack_from("<HHIII", image, 16) != (2, 40, 1, 0x208000, 52):
        raise ValueError("Unexpected Miro ELF header")
    offset = 4096
    result = []
    for i, (kind, address, flags) in enumerate(((1, 0x208000, 0), (1, 0x1400000, 0x80000000), (4, 0, 0x20000000))):
        p_type, p_off, va, pa, size, memsize, p_flags, _ = struct.unpack_from("<8I", image, 52 + i * 32)
        if (p_type, p_off, va, pa, memsize, p_flags) != (kind, offset, address, address, size, flags):
            raise ValueError("Unexpected Miro ELF segments")
        if not size or offset + size > len(image):
            raise ValueError("Truncated Miro ELF segment")
        result.append(image[offset:offset + size])
        offset += size
    if offset != len(image):
        raise ValueError("Unexpected bytes after the boot ELF")
    return result


def tar_entry(archive, member):
    if member.isdir():
        return stat.S_IFDIR | member.mode, b""
    if member.issym():
        return stat.S_IFLNK | 0o777, member.linkname.encode()
    if member.isreg():
        with archive.extractfile(member) as f:
            return stat.S_IFREG | member.mode, f.read()
    raise ValueError(f"Unsupported tar entry: {member.name}")


def install_browser(ui):
    # The legacy theme contains unescaped XML comparison operators.
    selector = b'<path name="tw_zip_location" default="/sdcard" />'
    button = (b'<text>Install</text>\n\t\t\t\t<image resource="main_button" />\n'
              b'\t\t\t\t<actions>\n\t\t\t\t\t<action function="queueclear"></action>\n')
    if ui.count(selector) != 1 or ui.count(button) != 1:
        raise ValueError("Unexpected Miro TWRP Install theme")
    return ui.replace(selector, selector.replace(b"/sdcard", b"/tmp/internal_sd")).replace(
        button, button + b'\t\t\t\t\t<action function="set">tw_zip_location=/tmp/internal_sd</action>\n'
    )


def install_twrp(entries, stock_twrp):
    with zipfile.ZipFile(stock_twrp) as archive:
        ramdisk = archive.read("miro/files/recovery.tar")
    with tarfile.open(fileobj=io.BytesIO(ramdisk)) as archive:
        for member in archive:
            name = entry_name(member.name)
            if name in {"sbin/adbd", "sbin/telnetd", "sbin/postrecoveryboot.sh", "init.rc", "default.prop", "etc/recovery.fstab"}:
                continue
            entries["twrp/" + name] = tar_entry(archive, member)
    if any(f"twrp/{file}" not in entries for file in ("init", "sbin/linker", "sbin/recovery", "res/ui.xml")):
        raise ValueError("Incomplete TWRP Miro ramdisk")
    entries["twrp/default.prop"] = (stat.S_IFREG | 0o644, b"ro.secure=1\nro.debuggable=0\nro.product.device=ST23i\nro.product.model=Xperia Miro\n")
    entries["twrp/system/bin/sh"] = (stat.S_IFLNK | 0o777, b"/sbin/sh")
    mode, ui = entries["twrp/res/ui.xml"]
    entries["twrp/res/ui.xml"] = (mode, install_browser(ui))
    for dest, source in (("init.rc", "miro-twrp.init.rc"), ("etc/recovery.fstab", "miro-twrp.fstab")):
        entries["twrp/" + dest] = (stat.S_IFREG | 0o644, (ROOT / "configs" / source).read_bytes().replace(b"\r\n", b"\n"))


def install_tools(entries, firmware):
    installed = set()
    with firmware.open("rootfs.tar.gz") as root, tarfile.open(fileobj=root, mode="r|gz") as archive:
        for member in archive:
            name = member.name.removeprefix("./")
            if name not in TOOLS and not (name.startswith("usr/lib/") and PurePosixPath(name).name.startswith(LIBRARIES)):
                continue
            name = entry_name(name)
            entries["twrp/" + name] = tar_entry(archive, member)
            installed.add(name)
    if TOOLS - installed:
        raise ValueError(f"Missing Alpine recovery tools: {', '.join(sorted(TOOLS - installed))}")
    for lib in ("ld-musl-armhf.so.1", "libc.musl-armv7.so.1"):
        entries["twrp/lib/" + lib] = entries["lib/" + lib]
    entries["twrp/sbin/e2fsck"] = (stat.S_IFLNK | 0o777, b"/usr/sbin/e2fsck")
    entries["twrp/sbin/mkfs.vfat"] = (stat.S_IFLNK | 0o777, b"/usr/sbin/mkfs.fat")


def build(args):
    with zipfile.ZipFile(args.firmware) as firmware:
        original = firmware.read("boot.img")
        digest = hashlib.sha256(original).hexdigest()
        if args.boot_sha256 and digest != args.boot_sha256.lower():
            raise ValueError("Firmware boot.img does not match the phone's boot hash")
        kernel, ramdisk, cmdline = boot_segments(original)
        if args.strip_serial:
            cmdline = re.sub(rb"(?<!\S)androidboot\.serialno=[^\s\x00]+[ \t]*", b"", cmdline.rstrip(b"\0"))
        entries = dict(newc_entries(gzip.decompress(ramdisk)))
        key_detector = args.key_detector.read_bytes()
        if not key_detector.startswith(b"\x7fELF\x01\x01\x01") or key_detector[18:20] != b"\x28\x00":
            raise ValueError("The recovery key detector must be an ARM ELF")
        entries["sbin/miro-recovery-key"] = (stat.S_IFREG | 0o755, key_detector)
        entries["sbin/init.sh"] = (stat.S_IFREG | 0o755, (ROOT / "configs/miro-initramfs.init").read_bytes().replace(b"\r\n", b"\n"))
        install_twrp(entries, args.twrp)
        install_tools(entries, firmware)

    with tempfile.TemporaryDirectory() as workdir:
        work = Path(workdir)
        (work / "kernel").write_bytes(kernel)
        (work / "ramdisk.gz").write_bytes(gzip.compress(newc(entries), mtime=0))
        (work / "cmdline").write_bytes(cmdline)
        output = work / "boot-twrp.img"
        subprocess.run([args.packer.resolve(), work / "kernel", work / "ramdisk.gz", work / "cmdline", output], check=True)
        image = output.read_bytes()
    new_kernel, _, new_cmdline = boot_segments(image)
    if new_kernel != kernel or new_cmdline.rstrip(b"\0") != cmdline.rstrip(b"\0"):
        raise ValueError("Kernel or boot arguments changed during repack")
    args.output.mkdir(parents=True)
    (args.output / "boot-original.img").write_bytes(original)
    (args.output / "boot-twrp.img").write_bytes(image)
    for name, blob in (("boot-original.img", original), ("boot-twrp.img", image)):
        print(f"{hashlib.sha256(blob).hexdigest()}  {name} ({len(blob)} bytes)")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--firmware", type=Path, required=True)
    parser.add_argument("--twrp", type=Path, required=True)
    parser.add_argument("--key-detector", type=Path, required=True)
    parser.add_argument("--packer", type=Path, required=True)
    parser.add_argument("--boot-sha256", help="Require the original image hash to equal a phone readback")
    parser.add_argument("--strip-serial", action="store_true", help="Remove androidboot.serialno from the new boot image")
    parser.add_argument("--output", type=Path, required=True, help="New directory for the original and updated boot ELFs")
    args = parser.parse_args()
    try:
        build(args)
    except (OSError, ValueError, tarfile.TarError, zipfile.BadZipFile, subprocess.CalledProcessError) as error:
        parser.exit(1, f"build_miro_twrp_boot: {error}\n")


if __name__ == "__main__":
    main()

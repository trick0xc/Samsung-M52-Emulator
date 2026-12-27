#!/usr/bin/env python3
"""Tests the archive handling of tools/build-firmware.py and tools/windows/copy-disk.py on
synthetic Samsung-style archives (a zip of .tar.md5 files with lz4 members), without firmware.

On Windows build-firmware.py uses Python's zipfile and tarfile and the lz4 package; elsewhere it
uses unzip, tar and lz4 unless DM2Q_PYTHON_ARCHIVES=1. CI runs this on Windows:
    python tools/test-build-firmware.py
"""
import hashlib
import importlib.util
import io
import os
import random
import shutil
import struct
import sys
import tarfile
import tempfile
import zipfile

TOOLS = os.path.dirname(os.path.abspath(__file__))
DISK_BYTES = 64 << 20
DATA_OFFSETS = (0, 5 << 20, 40 << 20, DISK_BYTES - 4096)


def load(name, path):
    spec = importlib.util.spec_from_file_location(name, path)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


def sample(size, seed):
    generator = random.Random(seed)
    words = [bytes(generator.randrange(256) for _ in range(generator.randrange(1, 12))) for _ in range(64)]
    data = bytearray()
    while len(data) < size:
        data += generator.choice(words)
    return bytes(data[:size])


def legacy_lz4(data, block_bytes):
    import lz4.block

    out = bytearray(b"\x02\x21\x4c\x18")
    for start in range(0, len(data), block_bytes):
        block = lz4.block.compress(data[start:start + block_bytes], store_size=False)
        out += struct.pack("<I", len(block)) + block
    return bytes(out)


def samsung_tar(path, members):
    """A tar archive with the md5 line Samsung appends after it."""
    with tarfile.open(path, "w", format=tarfile.USTAR_FORMAT) as archive:
        for name, payload in members:
            info = tarfile.TarInfo(name)
            info.size = len(payload)
            archive.addfile(info, io.BytesIO(payload))
    with open(path, "rb") as handle:
        digest = hashlib.md5(handle.read()).hexdigest()
    with open(path, "ab") as handle:
        handle.write(("%s  %s\n" % (digest, os.path.basename(path)[:-4])).encode())


def allocated_bytes(path):
    if os.name == "nt":
        import ctypes
        from ctypes import wintypes

        kernel32 = ctypes.WinDLL("kernel32", use_last_error=True)
        kernel32.GetCompressedFileSizeW.argtypes = [wintypes.LPCWSTR, ctypes.POINTER(wintypes.DWORD)]
        kernel32.GetCompressedFileSizeW.restype = wintypes.DWORD
        high = wintypes.DWORD()
        low = kernel32.GetCompressedFileSizeW(path, ctypes.byref(high))
        return (high.value << 32) | low
    return os.stat(path).st_blocks * 512


def main():
    import lz4.frame

    builder = load("build_firmware", os.path.join(TOOLS, "build-firmware.py"))
    copier = load("copy_disk", os.path.join(TOOLS, "windows", "copy-disk.py"))
    print("python archives: %s" % builder.PYTHON_ARCHIVES)
    work = tempfile.mkdtemp(prefix="dm2q-firmware-test-")
    failures = []

    def check(condition, message):
        print(("pass: " if condition else "FAIL: ") + message, flush=True)
        if not condition: failures.append(message)

    try:
        boot = sample(3 << 20, 1)
        vendor = sample(200000, 2)
        plain = sample(70000, 3)
        concatenated = lz4.frame.compress(boot[:1 << 20]) + lz4.frame.compress(boot[1 << 20:])
        skippable = struct.pack("<II", 0x184D2A50, 6) + b"ignore" + lz4.frame.compress(plain)
        members = [("boot.img.lz4", concatenated), ("vendor_boot.img.lz4", lz4.frame.compress(vendor)), ("dtbo.img.lz4", skippable),
                   ("vbmeta.img", plain), ("meta-data/fota.zip", b"skipped")]
        expected = {"boot.img": boot, "vendor_boot.img": vendor, "dtbo.img": plain, "vbmeta.img": plain}

        source = os.path.join(work, "source")
        os.makedirs(source)
        archive_name = "AP_TEST.tar.md5"
        samsung_tar(os.path.join(source, archive_name), members)
        firmware_zip = os.path.join(work, "FIRMWARE.zip")
        with zipfile.ZipFile(firmware_zip, "w", zipfile.ZIP_DEFLATED) as handle:
            handle.write(os.path.join(source, archive_name), archive_name)

        tar_dir = os.path.join(work, "tars")
        image_dir = os.path.join(work, "images")
        os.makedirs(image_dir)
        builder.unpack_zip(firmware_zip, tar_dir)
        archive = os.path.join(tar_dir, archive_name)
        check(os.path.isfile(archive), "unpack_zip extracts the .tar.md5")
        builder.verify_md5(archive)
        check(True, "verify_md5 accepts the md5 trailer")
        listed = builder.list_members(archive)
        check(sorted(listed) == sorted(name for name, _ in members if not name.startswith("meta-data")),
              "list_members lists the images and skips meta-data: %s" % listed)
        for member in listed:
            output = builder.extract_member(archive, member, image_dir)
            with open(os.path.join(image_dir, output), "rb") as handle:
                check(handle.read() == expected[output], "extract_member restores %s" % output)

        def model_zip(name):
            path = os.path.join(work, name + ".zip")
            with zipfile.ZipFile(path, "w") as handle:
                handle.writestr("AP_%sXXU1AAA1_%sXXU1AAA1_MQB1_REV00_user_low_ship_MULTI_CERT_meta_OS13.tar.md5" % (name, name), b"")
                handle.writestr("BL_%sXXU1AAA1.tar.md5" % name, b"")
            return path

        check(builder.firmware_model(model_zip("S916B")) == "S916B", "firmware_model reads S916B from the AP archive name")
        builder.check_model(model_zip("S916B"))
        check(True, "check_model accepts SM-S916B firmware")
        check(builder.check_model(model_zip("M526B")) == "M526B", "check_model accepts SM-M526B firmware")
        try:
            builder.check_model(model_zip("A546B"))
            refused = False
        except SystemExit:
            refused = True
        check(refused, "check_model refuses firmware for another phone (SM-A546B)")

        legacy = legacy_lz4(boot, builder.LZ4_LEGACY_BLOCK_BYTES)
        check(builder.decompress(legacy) == boot, "decompress reads legacy lz4 (kernel images)")
        check(builder.decompress(lz4.frame.compress(vendor)) == vendor, "decompress reads an lz4 frame")

        disk = os.path.join(work, "disk.img")
        with open(disk, "wb") as handle:
            builder.make_sparse(handle)
            handle.truncate(DISK_BYTES)
            for index, offset in enumerate(DATA_OFFSETS):
                handle.seek(offset)
                handle.write(sample(4096, 10 + index))
        grown = os.path.join(work, "grown.img")
        with open(grown, "wb") as handle:
            builder.make_sparse(handle)
            builder.set_size(handle, DISK_BYTES)
        check(os.path.getsize(grown) == DISK_BYTES and allocated_bytes(grown) < DISK_BYTES // 4,
              "set_size leaves a hole: %d KiB allocated" % (allocated_bytes(grown) >> 10))

        userdata = os.path.join(work, "userdata.img")
        disk_builder = builder.load_m52("build-disk.py")
        with open(userdata, "wb") as handle:
            builder.make_sparse(handle)
            disk_builder.write_empty_userdata(handle, {"start": 0, "size": disk_builder.EMPTY_USERDATA_BYTES})
        with open(userdata, "rb") as handle:
            handle.seek(1024)
            superblock = handle.read(80)
        check(struct.unpack_from("<I", superblock)[0] == 0xF2F52010, "the empty M52 userdata starts with an F2FS superblock")
        check(struct.unpack_from("<Q", superblock, 36)[0] == disk_builder.EMPTY_USERDATA_BYTES // 4096,
              "its block count is the partition's")

        copy = os.path.join(work, "copy.img")
        copier.copy_disk(disk, copy)
        with open(disk, "rb") as left, open(copy, "rb") as right:
            check(left.read() == right.read(), "copy-disk copies the disk exactly")
        check(allocated_bytes(copy) < DISK_BYTES // 4,
              "the copy is sparse: %d KiB allocated of %d KiB" % (allocated_bytes(copy) >> 10, DISK_BYTES >> 10))
    finally:
        shutil.rmtree(work, ignore_errors=True)

    if failures:
        print("\n%d check(s) failed" % len(failures))
        return 1
    print("\nall checks passed")
    return 0


if __name__ == "__main__":
    sys.exit(main())

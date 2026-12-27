"""Build the dm2q-emu UFS disk image of the Galaxy M52 5G (SM-M526B) from its stock firmware folder.

The firmware folder holds Samsung's AP_/BL_/CP_/CSC_*.tar.md5. The partition list comes from the CSC's .pit:
its entries are grouped per UFS LUN, each LUN's partitions followed by its PGPTn/SGPTn markers (LUN0 also by PIT
and MD5). The disk is one GPT, like the S23 work disk, with the LUN of every entry tagged in its attributes
(bit 59 = tagged, bits 56..58 = LUN), because two M52 LUNs start with the same name (xbl): the emulator's UfsLayout
splits the disk into LUNs by that tag and clears it from what the kernel sees.

Sizes the PIT leaves open (USERDATA and the three PAD partitions, block count 0) and the two XBL_CONFIG, which the
phone's GPT stretches to the end of LUN 1 and 2 (3540 KiB, not the PIT's 256 KiB), are the device's, from
/proc/partitions of the phone (M526BXXS7CYD2). Checked: with them, all 77 partitions match the phone's in LUN,
order, name and size. Partitions without a file in the firmware (efs, modemst, param,
metadata...) stay zero: the phone makes them itself.

Usage: python -I tools/m52/build-disk.py FIRMWARE_DIR OUTPUT_DISK [--work DIR] [--keep-work] [--skip-md5]
"""
import argparse
import hashlib
import importlib.util
import json
import os
import shutil
import struct
import sys
import uuid
import zlib

HERE = os.path.dirname(os.path.abspath(__file__))
SPEC = importlib.util.spec_from_file_location("build_firmware", os.path.join(HERE, "..", "build-firmware.py"))
BF = importlib.util.module_from_spec(SPEC)
SPEC.loader.exec_module(BF)

BLOCK = BF.BLOCK
LUN_TAG_VALID = 1 << 59
LUN_TAG_SHIFT = 56
MARKERS = ("pgpt", "sgpt")
METADATA = {"pit", "md5"}

# Measured on the phone (/proc/partitions, KiB) where the GPT differs from the PIT's block count.
DEVICE_SIZES_KIB = {
    (0, "userdata"): 111992812,
    (1, "xbl_config"): 3540,
    (2, "xbl_config"): 3540,
    (3, "pad"): 2796,
    (4, "pad"): 361608,
    (5, "pad"): 5076,
}

ARCHIVES = ("BL_", "AP_", "CP_", "CSC_")


def verify_md5(archive):
    """Samsung's md5 covers everything before the last line. The CSC of this firmware puts a metadata block
    ("Show the build information", RBS BUILD_ID, original_tar_file_size) between the tar and that line, which
    the S23 builder's check (everything after the last NUL) refuses."""
    size = os.path.getsize(archive)

    with open(archive, "rb") as handle:
        handle.seek(max(0, size - 4096))
        tail = handle.read()

    if not tail.endswith(b"\n"): BF.fail("no md5 line at the end of " + archive)

    start = max(tail.rfind(b"\n", 0, len(tail) - 1), tail.rfind(b"\0", 0, len(tail) - 1)) + 1
    fields = tail[start:].split()
    if len(fields) != 2 or len(fields[0]) != 32: BF.fail("no md5 line at the end of " + archive)

    covered = size - (len(tail) - start)
    digest = hashlib.md5()

    with open(archive, "rb") as handle:
        remaining = covered

        while remaining > 0:
            chunk = handle.read(min(BF.COPY_CHUNK, remaining))
            if not chunk: BF.fail("short read in " + archive)
            digest.update(chunk)
            remaining -= len(chunk)

    if digest.hexdigest() != fields[0].decode(): BF.fail("md5 mismatch in " + os.path.basename(archive))


def read_pit_luns(path):
    data = open(path, "rb").read()
    magic, count = struct.unpack_from("<II", data, 0)
    if magic != 0x12349876: BF.fail("bad pit magic in " + path)

    entries = []
    lun_entries = []

    for index in range(count):
        base = 28 + index * 132
        block_start, block_count = struct.unpack_from("<II", data, base + 20)
        name = data[base + 36:base + 68].split(b"\0")[0].decode().lower()
        file_name = data[base + 68:base + 100].split(b"\0")[0].decode()

        if name.startswith(MARKERS):
            if name.startswith("sgpt"):
                lun = int(name[4:])
                for entry in lun_entries: entry["lun"] = lun
                entries.extend(lun_entries)
                lun_entries = []
            continue

        if name in METADATA: continue

        lun_entries.append({"name": name, "start": block_start, "blocks": block_count, "file": file_name})

    if lun_entries: BF.fail("pit entries after the last SGPT: %s" % [e["name"] for e in lun_entries])

    return entries


def plan(entries, image_dir):
    available = set(os.listdir(image_dir))
    layout = []
    cursor = BF.ALIGN_BLOCKS

    for entry in entries:
        size = entry["blocks"] * BLOCK
        key = (entry["lun"], entry["name"])

        if key in DEVICE_SIZES_KIB:
            size = DEVICE_SIZES_KIB[key] * 1024
        elif entry["blocks"] == 0:
            BF.fail("no measured size for %s on lun %d" % (entry["name"], entry["lun"]))

        source = entry["file"] if entry["file"] in available else None

        if source and BF.expanded_size(os.path.join(image_dir, source)) > size:
            BF.fail("%s is larger than its partition %s" % (source, entry["name"]))

        layout.append({"name": entry["name"], "lun": entry["lun"], "start": cursor * BLOCK, "size": size,
                       "source": source, "pit_file": entry["file"]})
        cursor = BF.align_up(cursor + size // BLOCK, BF.ALIGN_BLOCKS)

    return layout, cursor + BF.ALIGN_BLOCKS


def gpt_entries(layout):
    table = bytearray(BF.ENTRY_COUNT * BF.ENTRY_BYTES)
    if len(layout) > BF.ENTRY_COUNT: BF.fail("%d partitions do not fit the GPT" % len(layout))

    for index, partition in enumerate(layout):
        first = partition["start"] // BLOCK
        last = first + partition["size"] // BLOCK - 1
        unique = uuid.uuid5(BF.PARTITION_NAMESPACE, "lun%d:%s" % (partition["lun"], partition["name"]))
        attributes = LUN_TAG_VALID | (partition["lun"] << LUN_TAG_SHIFT)
        name = partition["name"].encode("utf-16-le")[:72]
        struct.pack_into("<16s16sQQQ72s", table, index * BF.ENTRY_BYTES, BF.LINUX_DATA_GUID.bytes_le,
                         unique.bytes_le, first, last, attributes, name)

    return bytes(table)


def build_disk(disk_path, layout, total_blocks, image_dir):
    BF.step("writing %s (%d GiB, sparse)" % (disk_path, total_blocks * BLOCK >> 30))
    temporary = disk_path + ".partial"
    if os.path.exists(temporary): os.remove(temporary)

    with open(temporary, "wb") as disk:
        if not BF.make_sparse(disk): BF.step("warning: %s is not sparse and takes its full size" % disk_path)
        # No truncate(): on this Windows/Python it extends by writing zeros (~40 MB/s, every cluster allocated, about
        # an hour for 119 GiB). The backup GPT written into the last block below sets the size; the gap stays a hole.
        entries = gpt_entries(layout)
        entries_crc = zlib.crc32(entries) & 0xFFFFFFFF
        backup_entries = total_blocks - 1 - BF.ENTRY_BLOCKS

        disk.seek(0)
        disk.write(BF.protective_mbr(total_blocks))
        disk.write(BF.gpt_header(1, total_blocks - 1, 2, total_blocks, entries_crc))
        disk.write(entries)
        disk.seek(backup_entries * BLOCK)
        disk.write(entries)
        disk.write(BF.gpt_header(total_blocks - 1, 1, backup_entries, total_blocks, entries_crc))

        for partition in layout:
            if not partition["source"]: continue
            BF.step("writing %s into %s (lun %d)" % (partition["source"], partition["name"], partition["lun"]))
            BF.write_payload(disk, partition["start"], os.path.join(image_dir, partition["source"]))

    os.replace(temporary, disk_path)


def main():
    parser = argparse.ArgumentParser(description="Build the M52 (SM-M526B) dm2q-emu disk from its firmware folder")
    parser.add_argument("firmware", help="folder with AP_/BL_/CP_/CSC_*.tar.md5")
    parser.add_argument("disk", help="output disk image")
    parser.add_argument("--work", help="scratch directory (default: <firmware>/work-m52-disk)")
    parser.add_argument("--keep-work", action="store_true")
    parser.add_argument("--skip-md5", action="store_true", help="do not check the tar md5 trailers")
    arguments = parser.parse_args()

    work = arguments.work or os.path.join(os.path.abspath(arguments.firmware), "work-m52-disk")
    image_dir = os.path.join(work, "images")
    os.makedirs(image_dir, exist_ok=True)

    pit_path = None
    records = []

    for prefix in ARCHIVES:
        archive = BF.find_archive(arguments.firmware, prefix)
        if not arguments.skip_md5 and not os.path.exists(os.path.join(work, os.path.basename(archive) + ".verified")):
            BF.step("checking md5 of " + os.path.basename(archive))
            verify_md5(archive)
            open(os.path.join(work, os.path.basename(archive) + ".verified"), "w").close()

        for member in BF.list_members(archive):
            output_name = BF.extract_member(archive, member, image_dir)
            records.append({"archive": os.path.basename(archive), "member": member, "file": output_name})
            if output_name.endswith(".pit"): pit_path = os.path.join(image_dir, output_name)

    if not pit_path: BF.fail("no .pit in the CSC archive")

    entries = read_pit_luns(pit_path)
    layout, total_blocks = plan(entries, image_dir)
    build_disk(arguments.disk, layout, total_blocks, image_dir)

    with open(arguments.disk + ".layout.json", "w") as handle:
        json.dump({"pit": os.path.basename(pit_path), "blocks": total_blocks, "partitions": layout,
                   "extracted": records}, handle, indent=2)

    if not arguments.keep_work: shutil.rmtree(work)
    BF.step("done: %s (%d partitions in %d luns)" % (arguments.disk, len(layout), len({p["lun"] for p in layout})))
    return 0


if __name__ == "__main__":
    sys.exit(main())

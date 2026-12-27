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

USERDATA gets an empty F2FS, what the phone has after a factory reset, and not the firmware's userdata.img: that one
holds 1.6 GB of preloaded apps, which vold would encrypt in place on the first boot. A zeroed USERDATA does not work
either, because the M52's fstab does not mark it formattable and the phone goes to recovery. --stock-userdata keeps
the firmware's.

tools/build-firmware.py runs this for M52 firmware, together with the boot inputs (tools/m52/build-boot.py).

Usage: python -I tools/m52/build-disk.py FIRMWARE_DIR OUTPUT_DISK [--work DIR] [--keep-work] [--skip-md5] [--stock-userdata]
"""
import argparse
import base64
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
USERDATA_IMAGE = "userdata.img"

# The 24 blocks (u32 block number, 4096 bytes each; zlib, base64) that the firmware's own make_f2fs writes to the M52's
# USERDATA with the options its recovery uses: -g android -O project_quota,extra_attr -O casefold -C utf8
# -O compression,extra_attr. Everything else it leaves zero. Valid only for a partition of exactly this size.
EMPTY_USERDATA_BYTES = 114680639488
EMPTY_USERDATA = (
    "eNrt3c9rHFUAB/A3O7vRYqkRiujJCgVB2mDTJilCqVovHsSDCO2pbJLtdvNr12yatD3Vgwev3qrgQbyIgie96lUMHko9ePIPEFEEvSit82ZmzRIi"
    "tE2o7c7nAy9vfuVl83Y3zPvum0kIQJWNH/rj9yQcCPvL9Vjvy0pSluivmc/yxS9vhvDBDyHUsuV6VtayslhuzzfGMpaVA1n5MyubSUjLduKu/q83"
    "fpq7+NLH7330/ddvff7p+3ofqutwVpZ7xfLGclF320W9UG5vrnfyevnEelkXO5YXy/VuUW+0ZvMWNpqD45p5fbxdHN/tXerH+sJScy7W7c6FfHtv"
    "pfiB/fX2oJ38Gxaaq/n6fGs2rzv9bl63rxaP63JZX+2vFe3Ml+1dyZsPa2uDutjeutwqfp/eYl7PrayV24t2u/Oty7FeL+vyx4X52dF/HUxNnJiY"
    "PH786Nvtxc7RyZljLxybPnnyaHP29anJ6VfOnn1z5sy5Vyf9/iPr+gl/C7lL8QS0UZ5vJkklu+DC0qX+xfPt1e6l3qmp6enpI52Vpc5Ka271Sm/t"
    "yFx3ubfa6vfPL3Xb5/udq61TUzu1kXglgQxABgDIAGQAxsB+fxkAMoBKZADxxPzZM+XyyU/yjnysXH0jW7ue7f/i5lZeEM/jb++gvq3ZeN5/biGE"
    "I1M7H//ItuPfTcqnsnxqY4nHXIslG0/8/biXPAAAANyrr54//WFSi+PtdDBsjx/b1QcRS5KtxJgl/1LLVuIgPf+Sbpo/MBLGijxt/2971F7+shjf"
    "q0cXA6dwcK9aS/NY6dYetRYDrlDfq8cWo7Lw6H196tPwb5Y6qMq3e/GGD+X7vXyReMMDAMBIqNW2jwYaw6NDAAAA4OGXf7KX1nQEAAAAVCEDqMsA"
    "AAAAoBIZQMM9AQEAACBU4Z6At9IiA4jLegQAAID74dZt/hfpzp/TAwAAjDKjcCppeBK/awEAAABgJB27+eRrDRkAAAAAVCIDCAfCttsE5jFAbbAQ"
    "x/JhMykG5UlcaMTdm+WQPd1M9CMAAAA8FLJB/C8vh0OD1fxfBY4PLWe++/nb5k512OkfDfCfDt/JQTf0IgAAALuTlmV4rB4/1o/l2jtbGUC+76mt"
    "77mbDGBgXHffcwaQZBlATQ4AAABA2N2t/+rbMoA4o78mA3igMoA0G//XZQAAAADsQqMswxlAvJg/lQE8UBlAIxv/j8kAAAAA2IWxsgxnAPV4Q79s"
    "vJmGO7mSICnuD5DmNwqo6VEAgC0Tg3pCXwDw4IrXnz/xzDc/xlzg2ov78hKG8oKGLoKRJtCDUOl7BQGhstcJAxU9/88yAON8ILnX/S7+AQCAh0a8"
    "B91zT5sHAME8AMA8ACCYBwCM+PvfPAAgmAcAAABVEO9Df/C0eQAQzAMAgnkAQDAPABhpY+YBAME8AAAAqIJ/ABDTXBE="
)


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


def write_empty_userdata(disk, partition):
    if partition["size"] != EMPTY_USERDATA_BYTES: BF.fail("userdata is not the M52's size, cannot format it")

    records = zlib.decompress(base64.b64decode(EMPTY_USERDATA))

    for offset in range(0, len(records), 4 + BLOCK):
        disk.seek(partition["start"] + struct.unpack_from("<I", records, offset)[0] * BLOCK)
        disk.write(records[offset + 4:offset + 4 + BLOCK])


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
            if partition["name"] == "userdata" and not partition["source"]:
                BF.step("formatting userdata (empty F2FS)")
                write_empty_userdata(disk, partition)
            if not partition["source"]: continue
            BF.step("writing %s into %s (lun %d)" % (partition["source"], partition["name"], partition["lun"]))
            BF.write_payload(disk, partition["start"], os.path.join(image_dir, partition["source"]))

    os.replace(temporary, disk_path)


def extract(firmware, work, skip_md5=False, stock_userdata=False):
    """Unpacks the archives of the firmware folder into work/images. Returns the image folder, the .pit and what came
    from where. A second run with the same work folder reuses what is there."""
    image_dir = os.path.join(work, "images")
    os.makedirs(image_dir, exist_ok=True)
    pit_path = None
    records = []

    for prefix in ARCHIVES:
        archive = BF.find_archive(firmware, prefix)
        verified = os.path.join(work, os.path.basename(archive) + ".verified")

        if not skip_md5 and not os.path.exists(verified):
            BF.step("checking md5 of " + os.path.basename(archive))
            verify_md5(archive)
            open(verified, "w").close()

        for member in BF.list_members(archive):
            if not stock_userdata and member in (USERDATA_IMAGE, USERDATA_IMAGE + ".lz4"): continue

            output_name = BF.extract_member(archive, member, image_dir)
            records.append({"archive": os.path.basename(archive), "member": member, "file": output_name})
            if output_name.endswith(".pit"): pit_path = os.path.join(image_dir, output_name)

    if not pit_path: BF.fail("no .pit in the CSC archive")

    return image_dir, pit_path, records


def make_disk(disk_path, image_dir, pit_path, records, stock_userdata=False):
    layout, total_blocks = plan(read_pit_luns(pit_path), image_dir)

    if not stock_userdata:
        for partition in layout:
            if partition["name"] == "userdata": partition["source"] = None

    build_disk(disk_path, layout, total_blocks, image_dir)

    with open(disk_path + ".layout.json", "w") as handle:
        json.dump({"pit": os.path.basename(pit_path), "blocks": total_blocks, "partitions": layout,
                   "extracted": records}, handle, indent=2)

    BF.step("disk: %s (%d partitions in %d luns)" % (disk_path, len(layout), len({p["lun"] for p in layout})))


def main():
    parser = argparse.ArgumentParser(description="Build the M52 (SM-M526B) dm2q-emu disk from its firmware folder")
    parser.add_argument("firmware", help="folder with AP_/BL_/CP_/CSC_*.tar.md5")
    parser.add_argument("disk", help="output disk image")
    parser.add_argument("--work", help="scratch directory (default: <firmware>/work-m52-disk)")
    parser.add_argument("--keep-work", action="store_true")
    parser.add_argument("--skip-md5", action="store_true", help="do not check the tar md5 trailers")
    parser.add_argument("--stock-userdata", action="store_true", help="keep the firmware's userdata.img (preloaded apps)")
    arguments = parser.parse_args()

    work = arguments.work or os.path.join(os.path.abspath(arguments.firmware), "work-m52-disk")
    image_dir, pit_path, records = extract(arguments.firmware, work, arguments.skip_md5, arguments.stock_userdata)
    make_disk(arguments.disk, image_dir, pit_path, records, arguments.stock_userdata)
    if not arguments.keep_work: shutil.rmtree(work)
    return 0


if __name__ == "__main__":
    sys.exit(main())

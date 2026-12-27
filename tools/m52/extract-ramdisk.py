"""Extract the ramdisk of an Android boot or recovery image (header v0-v4) as an uncompressed cpio.

Reads the image only; the image is untrusted data (run with python -I). Handles gzip and the lz4 legacy
frame Android uses; for lz4 it needs the `lz4` module.

Usage: python -I tools/m52/extract-ramdisk.py IMAGE OUT.cpio [--list]
"""
import gzip
import struct
import sys


def ramdisk_bytes(data):
    if data[:8] != b"ANDROID!":
        raise SystemExit("not an Android boot image")

    header_version = struct.unpack_from("<I", data, 40)[0]

    if header_version >= 3:
        kernel_size, ramdisk_size = struct.unpack_from("<II", data, 8)
        page = 4096
    else:
        kernel_size, _, ramdisk_size = struct.unpack_from("<III", data, 8)
        page = struct.unpack_from("<I", data, 36)[0]

    start = page + (kernel_size + page - 1) // page * page
    return header_version, data[start:start + ramdisk_size]


def decompress(blob):
    if blob[:2] == b"\x1f\x8b":
        return gzip.decompress(blob)

    if blob[:4] == b"\x02\x21\x4c\x18":
        import lz4.block

        out, at = bytearray(), 4
        while at + 4 <= len(blob):
            size = struct.unpack_from("<I", blob, at)[0]
            if size == 0x184C2102:
                at += 4
                continue
            out += lz4.block.decompress(blob[at + 4:at + 4 + size], uncompressed_size=8 << 20)
            at += 4 + size
        return bytes(out)

    if blob[:6] == b"070701":
        return blob

    raise SystemExit("unknown ramdisk compression %s" % blob[:4].hex())


def list_cpio(cpio):
    at = 0
    while at + 110 <= len(cpio) and cpio[at:at + 6] == b"070701":
        fields = [int(cpio[at + 6 + 8 * index:at + 14 + 8 * index], 16) for index in range(13)]
        mode, file_size, name_size = fields[1], fields[6], fields[11]
        name = cpio[at + 110:at + 110 + name_size - 1].decode("utf-8", "replace")
        if name == "TRAILER!!!":
            break
        yield name, mode, file_size
        at = (at + 110 + name_size + 3) & ~3
        at = (at + file_size + 3) & ~3


def main():
    data = open(sys.argv[1], "rb").read()
    header_version, blob = ramdisk_bytes(data)
    cpio = decompress(blob)
    open(sys.argv[2], "wb").write(cpio)
    print("header v%d, ramdisk %d bytes compressed, %d bytes cpio -> %s" % (header_version, len(blob), len(cpio), sys.argv[2]))

    if "--list" in sys.argv:
        for name, mode, size in list_cpio(cpio):
            print("%06o %9d %s" % (mode, size, name))


if __name__ == "__main__":
    main()

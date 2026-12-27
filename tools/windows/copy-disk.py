#!/usr/bin/env python3
"""Copies a disk image without storing its zero blocks: python copy-disk.py SOURCE DESTINATION

NTFS has no copy-on-write clones, so tools/windows/run-stock.ps1 gives the emulator a real copy
of disk.img to write to. The copy is marked sparse and only blocks holding data are written, so it
takes about as much space as the data in the image instead of its full size.
"""
import importlib.util
import os
import sys

CHUNK_BYTES = 1 << 20
PROGRESS_BYTES = 4 << 30


def load_firmware_builder():
    path = os.path.join(os.path.dirname(os.path.dirname(os.path.abspath(__file__))), "build-firmware.py")
    spec = importlib.util.spec_from_file_location("build_firmware", path)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


def copy_disk(source, destination):
    builder = load_firmware_builder()
    partial = destination + ".partial"

    with open(source, "rb") as reader, open(partial, "wb") as writer:
        if not builder.make_sparse(writer):
            print("copy-disk: warning: %s is not sparse and takes its full size on disk" % destination, flush=True)
        total = os.fstat(reader.fileno()).st_size
        builder.set_size(writer, total)
        position = 0
        reported = 0

        while True:
            block = reader.read(CHUNK_BYTES)
            if not block: break
            if block.count(0) != len(block):
                writer.seek(position)
                writer.write(block)
            position += len(block)
            if position - reported >= PROGRESS_BYTES:
                reported = position
                print("copy-disk: %d of %d GiB" % (position >> 30, total >> 30), flush=True)

    os.replace(partial, destination)


def main():
    if len(sys.argv) != 3:
        sys.exit(__doc__.splitlines()[0])
    copy_disk(sys.argv[1], sys.argv[2])


if __name__ == "__main__":
    main()

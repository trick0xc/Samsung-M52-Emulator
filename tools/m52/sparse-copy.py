"""Copy a sparse disk image to a new sparse working copy, writing only the non-zero chunks.

tools/windows/copy-disk.py does the same but extends the copy with truncate(), which on this Windows/Python writes
zeros and allocates the whole size (119 GiB for the M52 disk). Here the copy is marked sparse and gets its size from
a seek past the end, so the holes stay holes.

Usage: python -I tools/m52/sparse-copy.py SOURCE DESTINATION
"""
import importlib.util
import os
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
SPEC = importlib.util.spec_from_file_location("build_firmware", os.path.join(HERE, "..", "build-firmware.py"))
BF = importlib.util.module_from_spec(SPEC)
SPEC.loader.exec_module(BF)

CHUNK = 8 * 1024 * 1024


def main():
    if len(sys.argv) != 3: sys.exit(__doc__.splitlines()[-1])

    source, destination = sys.argv[1], sys.argv[2]
    partial = destination + ".partial"
    total = os.path.getsize(source)
    written = 0

    with open(source, "rb") as reader, open(partial, "wb") as writer:
        if not BF.make_sparse(writer): print("sparse-copy: warning: the copy is not sparse", flush=True)
        position = 0

        while True:
            block = reader.read(CHUNK)
            if not block: break
            if block.count(0) != len(block):
                writer.seek(position)
                writer.write(block)
                written += len(block)
            position += len(block)
            if position % (8 << 30) < CHUNK: print("sparse-copy: %d of %d GiB" % (position >> 30, total >> 30), flush=True)

        if writer.tell() != total:
            writer.seek(total - 1)
            writer.write(b"\0")

    os.replace(partial, destination)
    print("sparse-copy: %s, %d MiB of data" % (destination, written >> 20), flush=True)


if __name__ == "__main__":
    main()

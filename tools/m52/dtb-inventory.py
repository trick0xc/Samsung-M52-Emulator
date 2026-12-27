#!/usr/bin/env python3
"""Lists what a devicetree blob asks of the hardware: python dtb-inventory.py DTB OUT.tsv

Prints the board identity (model, compatible, qcom,msm-id, qcom,board-id), the CPUs and memory,
and writes one TSV row per node that has a compatible: path, status, first reg address and size,
interrupts property present, compatible list. Reuses the FDT parser of tools/build-firmware.py.
"""
import importlib.util
import os
import struct
import sys


def load_builder():
    path = os.path.join(os.path.dirname(os.path.dirname(os.path.abspath(__file__))), "build-firmware.py")
    spec = importlib.util.spec_from_file_location("build_firmware", path)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


def strings(value):
    return [part.decode(errors="replace") for part in value.split(b"\0") if part]


def cells(value):
    return list(struct.unpack(">%dI" % (len(value) // 4), value[:len(value) // 4 * 4]))


def number(words):
    result = 0
    for word in words: result = (result << 32) | word
    return result


def walk(node, path, address_cells, size_cells, rows):
    compatible = node.properties.get("compatible")
    if compatible is not None and path != "/":
        reg = node.properties.get("reg")
        address = size = ""
        if reg is not None and address_cells > 0:
            words = cells(reg)
            if len(words) >= address_cells + size_cells:
                address = "0x%x" % number(words[:address_cells])
                size = "0x%x" % number(words[address_cells:address_cells + size_cells]) if size_cells else ""
        status = strings(node.properties["status"])[0] if "status" in node.properties else "okay"
        has_irq = "yes" if ("interrupts" in node.properties or "interrupts-extended" in node.properties) else ""
        rows.append((path, status, address, size, has_irq, " ".join(strings(compatible))))

    child_address = cells(node.properties["#address-cells"])[0] if "#address-cells" in node.properties else 2
    child_size = cells(node.properties["#size-cells"])[0] if "#size-cells" in node.properties else 1
    for child in node.children:
        walk(child, (path.rstrip("/") + "/" + child.name), child_address, child_size, rows)


def main():
    if len(sys.argv) != 3: sys.exit(__doc__.splitlines()[0])
    builder = load_builder()
    with open(sys.argv[1], "rb") as handle: root, _ = builder.parse_fdt(handle.read())

    print("model       ", " ".join(strings(root.properties.get("model", b""))))
    print("compatible  ", " ".join(strings(root.properties.get("compatible", b""))))
    for name in ("qcom,msm-id", "qcom,board-id", "qcom,pmic-id"):
        if name in root.properties: print("%-12s" % name, " ".join("0x%x" % word for word in cells(root.properties[name])))

    cpus = root.child("cpus")
    if cpus:
        cores = [node for node in cpus.children if node.properties.get("device_type", b"").startswith(b"cpu")]
        kinds = {}
        for core in cores:
            kind = " ".join(strings(core.properties.get("compatible", b"?")))
            kinds[kind] = kinds.get(kind, 0) + 1
        print("cpus        ", len(cores), ", ".join("%dx %s" % (count, kind) for kind, count in kinds.items()))

    rows = []
    walk(root, "/", 2, 2, rows)
    with open(sys.argv[2], "w", encoding="utf-8", newline="\n") as out:
        out.write("path\tstatus\taddress\tsize\tirq\tcompatible\n")
        for row in rows: out.write("\t".join(row) + "\n")

    okay = [row for row in rows if row[1] in ("okay", "ok")]
    print("nodes with compatible: %d (%d okay, %d disabled)" % (len(rows), len(okay), len(rows) - len(okay)))


if __name__ == "__main__":
    main()

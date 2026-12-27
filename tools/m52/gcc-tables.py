"""Extract the GCC register tables of a clock controller from the M52 kernel Image.

Walks a qcom_cc_desc (default gcc_yupik_desc) in the Image, classifies every clk_regmap by its
clk_init_data ops, and prints the branch (halt_reg, enable_reg, enable_bit), RCG (cmd_rcgr) and
alpha-PLL (mode_reg, vote_bit) rows the emulator's ClockController uses.

Structure layout of the QGKI 5.4 kernel of M526BXXS7CYD2, measured on known clocks:
  clk_branch      starts at clkr-0x10: halt_reg at +4; clkr.enable_reg/enable_mask at clkr+0x28/+0x2c
  clk_rcg2        starts at clkr-0x28: cmd_rcgr at +0
  clk_alpha_pll   starts at clkr-0x40: offset at +0 (mode register = offset); vote at clkr+0x28/+0x2c
  clk_hw.init     at clkr+0x10; clk_init_data.name at +0, .ops at +8

Usage: python -I tools/m52/gcc-tables.py IMAGE KALLSYMS [DESC_SYMBOL]
"""
import bisect
import re
import struct
import sys

BASE = 0xFFFFFFC010080000
RELATIVE = b"\x03\x04\x00\x00\x00\x00\x00\x00"


def main():
    image = open(sys.argv[1], "rb").read()
    desc_name = sys.argv[3] if len(sys.argv) > 3 else "gcc_yupik_desc"

    symbols = []
    for line in open(sys.argv[2], encoding="utf-8", errors="replace"):
        parts = line.split()
        if len(parts) >= 3:
            symbols.append((int(parts[0], 16), parts[2]))
    symbols.sort()
    keys = [entry[0] for entry in symbols]

    def name_at(address):
        index = bisect.bisect_right(keys, address) - 1
        base, name = symbols[index]
        return name.split("$")[0], address - base

    def address_of(name):
        return [a for a, n in symbols if n.split("$")[0] == name and not n.endswith(".cfi_jt")][0]

    rela = {}
    for match in re.finditer(re.escape(RELATIVE), image):
        offset = match.start()
        if offset % 8:
            continue
        rela[struct.unpack_from("<Q", image, offset - 8)[0]] = struct.unpack_from("<Q", image, offset + 8)[0]

    def u32(address):
        return struct.unpack_from("<I", image, address - BASE)[0]

    def cstr(address):
        return image[address - BASE:address - BASE + 64].split(b"\0")[0].decode("ascii", "replace")

    desc = address_of(desc_name)
    clks = rela[desc + 8]
    count = struct.unpack_from("<Q", image, desc + 0x10 - BASE)[0]

    branches, rcgs, plls, other = [], [], [], {}

    for index in range(count):
        clkr = rela.get(clks + 8 * index)
        if not clkr:
            continue

        init = rela.get(clkr + 0x10)
        ops = rela.get(init + 8) if init else None
        clk_name = cstr(rela[init]) if init and init in rela else "?"
        ops_name = name_at(ops)[0] if ops else "?"
        enable_reg, enable_mask = u32(clkr + 0x28), u32(clkr + 0x2C)

        if ops_name.startswith("clk_branch"):
            start = clkr - 0x10
            bit = enable_mask.bit_length() - 1 if enable_mask else 0
            branches.append((u32(start + 4), enable_reg, bit, clk_name, ops_name))
        elif ops_name.startswith(("clk_rcg2", "clk_byte2", "clk_pixel", "clk_dp")):
            rcgs.append((u32(clkr - 0x28), clk_name, ops_name))
        elif ops_name.startswith("clk_alpha_pll") or ops_name.startswith("clk_trion") or ops_name.startswith("clk_lucid"):
            start = clkr - 0x40
            if "postdiv" in ops_name:
                other.setdefault(ops_name, []).append(clk_name)
                continue
            bit = enable_mask.bit_length() - 1 if enable_mask else 0
            plls.append((u32(start), bit if enable_reg else 0xFF, enable_reg, clk_name, ops_name))
        else:
            other.setdefault(ops_name, []).append(clk_name)

    print("// %s: %d clocks (%d branches, %d RCGs, %d PLLs)" % (desc_name, count, len(branches), len(rcgs), len(plls)))
    for ops_name, names in sorted(other.items()):
        print("//   not modelled (%s): %s" % (ops_name, ", ".join(names)))
    print("BRANCHES")
    for halt, enable, bit, clk_name, ops_name in branches:
        print("    { 0x%05x, 0x%05x, %2d }, // %s (%s)" % (halt, enable, bit, clk_name, ops_name))
    print("RCGS")
    for cmd, clk_name, ops_name in rcgs:
        print("    0x%05x, // %s (%s)" % (cmd, clk_name, ops_name))
    print("PLLS")
    for mode, bit, vote, clk_name, ops_name in plls:
        print("    { 0x%05x, %3d }, // %s vote 0x%05x (%s)" % (mode, bit, clk_name, vote, ops_name))
    return 0


if __name__ == "__main__":
    sys.exit(main())

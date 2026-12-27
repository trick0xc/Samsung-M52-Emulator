"""Build the kernel, ramdisk, device tree and command line of the Galaxy M52 5G (SM-M526B) from its stock images.

What comes out matches what the phone's bootloader hands its kernel, compared with the phone (M526BXXS7CYD2):
- Image: the kernel of boot.img.
- ramdisk.cpio: the vendor_boot ramdisk followed by the boot one, both still gzip, as the bootloader joins them.
- dtb-m52.dtb: the vendor_boot tree with the dtbo overlay of the board revision, plus what the bootloader and Samsung's
  hypervisor add to it (BOOTLOADER_PROPERTIES, LPDDR4X, HYPERVISOR, UH_REGIONS). Every node and property is the phone's except
  /chosen and /memory, which the emulator writes itself.
- cmdline: the boot image's, with the console on the UART and what the bootloader appends that the kernel needs.

Usage: python -I tools/m52/build-boot.py IMAGE_DIR OUTPUT_DIR [--board-revision N]
"""
import argparse
import importlib.util
import os
import struct
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
SPEC = importlib.util.spec_from_file_location("build_firmware", os.path.join(HERE, "..", "build-firmware.py"))
BF = importlib.util.module_from_spec(SPEC)
SPEC.loader.exec_module(BF)

YUPIK_MSM_ID = (0x1DB, 0x10000)
BOARD_REVISION = 5
DTB_NAME = "dtb-m52.dtb"

CONSOLE_ARGS = "console=ttyMSM0,115200n8 loglevel=8 ignore_loglevel nokaslr kvm-arm.mode=none"
# em.did is "M52EMU" in hex: the emulator's own identity, as is the serial number.
BOOTLOADER_ARGS = ("androidboot.boot_devices=soc/1d84000.ufshc androidboot.bootdevice=1d84000.ufshc "
                   "androidboot.force_normal_boot=1 androidboot.serialno=M52EMU0001 "
                   "msm_drm.dsi_display0=ss_dsi_panel_SW83109_BF067XMM_FHD: androidboot.em.did=00004d3532454d55")


def cells(*values):
    return struct.pack(">%dI" % len(values), *values)


def names(*values):
    return b"".join(value.encode() + b"\0" for value in values)


LPDDR4X = cells(7)

# Properties the overlay's root carries into the tree's root.
OVERLAY_ROOT = ("model", "compatible", "qcom,board-id")

BOOTLOADER_PROPERTIES = (
    ("/mem-offline", "granule", cells(0x100)),
    ("/soc/timer", "always-on", b""),
    # The watchdog belongs to the hypervisor, which offers its own (qcom,hh-watchdog below).
    ("/soc/qcom,wdt@17c10000", "status", names("disabled")),
)

# Samsung's micro-hypervisor keeps these two for itself.
UH_REGIONS = (
    ("uh_guest_region", {"reg": cells(0, 0xB0400000, 0, 0x01200000)}),
    ("uh_heap_region", {"reg": cells(0, 0xB0200000, 0, 0x00200000)}),
)

HYPERVISOR = {"#address-cells": cells(2), "#size-cells": cells(0),
              "compatible": names("qcom,haven-hypervisor-1.0", "qcom,haven-hypervisor", "simple-bus")}
HYPERVISOR_NODES = (
    ("qcom,haven-vm", {"compatible": names("qcom,haven-vm-id-1.0", "qcom,haven-vm-id"), "qcom,vmid": cells(3),
                       "qcom,vendor": names("Qualcomm")}),
    ("qcom,hh-watchdog", {"compatible": names("qcom,hh-watchdog"), "interrupts": cells(0, 0, 4)}),
    ("qcom,resource-manager-rpc@30689b55c02b77f0", {
        "compatible": names("qcom,resource-manager-1-0", "qcom,resource-manager", "qcom,haven-message-queue",
                            "qcom,haven-capability"),
        "reg": cells(0x30689B55, 0xC02B77F0, 0x30689B55, 0xC02B6877),
        "interrupts": cells(0, 0x3A0, 1, 0, 0x3A1, 1), "qcom,free-irq-start": cells(0x3C0), "qcom,is-full-duplex": b"",
        "qcom,tx-message-size": cells(0xF0), "qcom,rx-message-size": cells(0xF0),
        "qcom,tx-queue-depth": cells(8), "qcom,rx-queue-depth": cells(8)}),
)


def make_node(name, properties):
    node = BF.Node(name)
    node.properties.update(properties)

    return node


def parse_vendor_boot(path):
    """vendor_boot header version 3: one ramdisk, no ramdisk table and no bootconfig."""
    data = BF.read_file(path)
    if data[:8] != b"VNDRBOOT": BF.fail(path + " is not a vendor boot image")

    version, page_size = struct.unpack_from("<II", data, 8)
    if version != 3: BF.fail("vendor_boot header version %d, expected 3 (Android 13 firmware of the M52)" % version)

    ramdisk_size = struct.unpack_from("<I", data, 24)[0]
    header_size, dtb_size = struct.unpack_from("<II", data, 2096)
    ramdisk_start = BF.align_up(header_size, page_size)
    dtb_start = ramdisk_start + BF.align_up(ramdisk_size, page_size)

    return {"ramdisk": data[ramdisk_start:ramdisk_start + ramdisk_size], "dtb": data[dtb_start:dtb_start + dtb_size]}


def select_base(blob):
    for data in BF.split_fdts(blob):
        root, reservations = BF.parse_fdt(data)
        if BF.describe_tree(root)[1][:2] == YUPIK_MSM_ID: return root, reservations, struct.unpack_from(">I", data, 28)[0]

    BF.fail("vendor_boot has no Yupik (SM7325) device tree")


def add_bootloader_changes(root, overlay):
    for name in OVERLAY_ROOT:
        if name in overlay.properties: root.properties[name] = overlay.properties[name]

    for path, name, value in BOOTLOADER_PROPERTIES:
        node = BF.find_path(root, path)
        if node is None: BF.fail("the device tree has no " + path)
        node.properties[name] = value

    # First in its node, as on the phone: the emulator writes a ddr_device_type too, and the kernel takes the first one.
    memory = root.child("memory")
    if memory is None: BF.fail("the device tree has no /memory")
    memory.properties = {"ddr_device_type": LPDDR4X, **memory.properties}

    reserved = root.child("reserved-memory")
    if reserved is None: BF.fail("the device tree has no /reserved-memory")
    reserved.children[:0] = [make_node(name, properties) for name, properties in UH_REGIONS]

    hypervisor = make_node("hypervisor", HYPERVISOR)
    hypervisor.children = [make_node(name, properties) for name, properties in HYPERVISOR_NODES]
    root.children.append(hypervisor)


def build_tree(vendor_dtb, dtbo_path, board_revision):
    root, reservations, boot_cpu = select_base(vendor_dtb)
    symbols = root.child("__symbols__")
    base_labels = dict(symbols.properties) if symbols else {}
    overlay = BF.select_overlay(BF.parse_dtbo(dtbo_path), board_revision)

    print("    using overlay %d (%s)" % (overlay["index"], overlay["model"]))
    BF.apply_overlay(root, overlay["tree"])
    # The bootloader does not merge the overlay's labels.
    if symbols: symbols.properties = base_labels
    add_bootloader_changes(root, overlay["tree"])

    return BF.serialise_fdt(root, reservations, boot_cpu), overlay["model"]


def build_cmdline(boot_cmdline):
    stock = [word for word in boot_cmdline.split() if not word.startswith("console=")]

    return " ".join([CONSOLE_ARGS] + stock + [BOOTLOADER_ARGS])


def build_boot_inputs(image_dir, output_dir, board_revision=BOARD_REVISION):
    BF.step("building kernel, ramdisk, device tree and command line")
    boot = BF.parse_boot_image(os.path.join(image_dir, "boot.img"))
    vendor = parse_vendor_boot(os.path.join(image_dir, "vendor_boot.img"))
    kernel = BF.decompress(boot["kernel"])
    if kernel[56:60] != b"ARM\x64": BF.fail("boot.img kernel is not an arm64 Image")

    dtb, overlay_model = build_tree(vendor["dtb"], os.path.join(image_dir, "dtbo.img"), board_revision)
    outputs = {"Image": kernel, "ramdisk.cpio": vendor["ramdisk"] + boot["ramdisk"], DTB_NAME: dtb,
               "cmdline": (build_cmdline(boot["cmdline"]) + "\n").encode()}

    for name, data in outputs.items():
        with open(os.path.join(output_dir, name), "wb") as handle:
            handle.write(data)

    return {"overlay": overlay_model, "board_revision": board_revision, "files": list(outputs)}


def main():
    parser = argparse.ArgumentParser(description="Build the M52 (SM-M526B) boot inputs from its unpacked images")
    parser.add_argument("images", help="folder with boot.img, vendor_boot.img and dtbo.img")
    parser.add_argument("output", help="folder for Image, ramdisk.cpio, %s and cmdline" % DTB_NAME)
    parser.add_argument("--board-revision", type=int, default=BOARD_REVISION)
    arguments = parser.parse_args()

    os.makedirs(arguments.output, exist_ok=True)
    build_boot_inputs(arguments.images, arguments.output, arguments.board_revision)
    return 0


if __name__ == "__main__":
    sys.exit(main())

#!/usr/bin/env python3
"""make_krane_fit.py -- MT8183 (krane) 向け最小 DTB と Depthcharge FIT (.itb) 生成

参照仕様:
  - Devicetree Specification v0.4 §5 (Flattened Devicetree (DTB) Format v17)
  - U-Boot Flattened Image Tree (FIT) Format Specification (doc/usage/fit)

dtc / mkimage が入っていない環境でも単体で動作するよう、Devicetree v17 バイナリ
(FDT / FIT) を標準ライブラリだけで構築する。同時に人間可読な .dts / .its /
kcmdline / bootloader.bin も出力するため、実機 DTB (--dtb) の差し替えや
mkimage -f krane.its による再生成にもそのまま使える。
"""

from __future__ import annotations

import argparse
import os
import struct
import sys

FDT_MAGIC = 0xD00DFEED
FDT_BEGIN_NODE = 1
FDT_END_NODE = 2
FDT_PROP = 3
FDT_END = 9


def align4(buf: bytearray) -> None:
    rem = len(buf) & 3
    if rem:
        buf.extend(b"\x00" * (4 - rem))


def prop_str(*strings: str) -> bytes:
    return b"".join(s.encode("utf-8") + b"\x00" for s in strings)


def prop_u32(*vals: int) -> bytes:
    return b"".join(struct.pack(">I", v & 0xFFFFFFFF) for v in vals)


def prop_u64(*vals: int) -> bytes:
    return b"".join(struct.pack(">Q", v & 0xFFFFFFFFFFFFFFFF) for v in vals)


class FdtBuilder:
    def __init__(self) -> None:
        self.struct_buf = bytearray()
        self.strings_buf = bytearray()
        self.strings_off: dict[str, int] = {}

    def _str_off(self, name: str) -> int:
        if name not in self.strings_off:
            self.strings_off[name] = len(self.strings_buf)
            self.strings_buf.extend(name.encode("ascii") + b"\x00")
        return self.strings_off[name]

    def begin_node(self, name: str) -> None:
        self.struct_buf.extend(struct.pack(">I", FDT_BEGIN_NODE))
        self.struct_buf.extend(name.encode("ascii") + b"\x00")
        align4(self.struct_buf)

    def end_node(self) -> None:
        self.struct_buf.extend(struct.pack(">I", FDT_END_NODE))

    def prop(self, name: str, data: bytes) -> None:
        self.struct_buf.extend(struct.pack(">III", FDT_PROP, len(data), self._str_off(name)))
        self.struct_buf.extend(data)
        align4(self.struct_buf)

    def finish(self) -> bytes:
        self.struct_buf.extend(struct.pack(">I", FDT_END))
        off_mem_rsvmap = 40
        mem_rsvmap = struct.pack(">QQ", 0, 0)
        off_dt_struct = off_mem_rsvmap + len(mem_rsvmap)  # 56 (8-byte aligned)
        off_dt_strings = off_dt_struct + len(self.struct_buf)
        totalsize = off_dt_strings + len(self.strings_buf)
        pad = (8 - (totalsize & 7)) & 7
        totalsize += pad

        header = struct.pack(
            ">10I",
            FDT_MAGIC,
            totalsize,
            off_dt_struct,
            off_dt_strings,
            off_mem_rsvmap,
            17,  # version
            16,  # last_comp_version
            0,   # boot_cpuid_phys
            len(self.strings_buf),
            len(self.struct_buf),
        )
        return header + mem_rsvmap + bytes(self.struct_buf) + bytes(self.strings_buf) + (b"\x00" * pad)


def build_minimal_krane_dtb(enable_uart: bool) -> tuple[str, bytes]:
    uart_status = "okay" if enable_uart else "disabled"

    dts = f"""/dts-v1/;

/* Minimal MediaTek MT8183 / Lenovo IdeaPad Duet (krane) Device Tree for KosabaOS.
 * Depthcharge patches /memory, /chosen (bootargs, linux,initrd-*), and
 * /chosen/framebuffer (simple-framebuffer) at boot time.
 * For real hardware bring-up, you can also pass --dtb with the device's
 * extracted /sys/firmware/fdt or mainline mt8183-kukui-krane-sku176.dtb.
 */
/ {{
    model = "Google Krane (Lenovo IdeaPad Duet / MT8183)";
    compatible = "google,krane-sku176", "google,krane-sku0", "google,krane", "mediatek,mt8183";
    #address-cells = <2>;
    #size-cells = <2>;
    interrupt-parent = <&gic>;

    chosen {{
        bootargs = "console=ttyS0,115200n8";
    }};

    memory@40000000 {{
        device_type = "memory";
        reg = <0x0 0x40000000 0x0 0x80000000>;
    }};

    reserved-memory {{
        #address-cells = <2>;
        #size-cells = <2>;
        ranges;

        scp_mem_reserved: memory@50000000 {{
            compatible = "shared-dma-pool";
            reg = <0x0 0x50000000 0x0 0x02900000>;
            no-map;
        }};
    }};

    psci {{
        compatible = "arm,psci-1.0", "arm,psci-0.2";
        method = "smc";
    }};

    gic: interrupt-controller@c000000 {{
        compatible = "arm,gic-v3";
        #interrupt-cells = <4>;
        interrupt-controller;
        reg = <0x0 0x0c000000 0x0 0x00040000>,
              <0x0 0x0c100000 0x0 0x00200000>;
    }};

    timer {{
        compatible = "arm,armv8-timer";
        interrupts = <1 13 0x00000008 0>,
                     <1 14 0x00000008 0>,
                     <1 11 0x00000008 0>,
                     <1 10 0x00000008 0>;
    }};

    uart0: serial@11002000 {{
        compatible = "mediatek,mt8183-uart", "mediatek,mt6577-uart";
        reg = <0x0 0x11002000 0x0 0x1000>;
        interrupts = <0 91 0x00000008 0>;
        status = "{uart_status}";
    }};

    /* 実機 google,krane-sku176 /sys/firmware/fdt 実測値 (2026-12-29) */
    xhci@11200000 {{
        compatible = "mediatek,mt8183-xhci", "mediatek,mtk-xhci";
        reg = <0x0 0x11200000 0x0 0x1000>;
        status = "okay";
    }};

    panel@0 {{
        compatible = "boe,tv101wum-nl6";
        rotation = <270>;
    }};

    firmware {{
        ranges;
    }};

    /* 実機 google,krane-sku176 /reserved-memory/ramoops 実測値 */
    reserved-memory {{
        #address-cells = <2>;
        #size-cells = <2>;
        ranges;

        ramoops {{
            compatible = "ramoops";
            reg = <0x0 0xffedb000 0x0 0x100000>;
            record-size = <0x40000>;
            console-size = <0x40000>;
            ftrace-size = <0x20000>;
            pmsg-size = <0x20000>;
        }};
    }};
}};
"""

    f = FdtBuilder()
    f.begin_node("")
    f.prop("model", prop_str("Google Krane (Lenovo IdeaPad Duet / MT8183)"))
    f.prop(
        "compatible",
        prop_str("google,krane-sku176", "google,krane-sku0", "google,krane", "mediatek,mt8183"),
    )
    f.prop("#address-cells", prop_u32(2))
    f.prop("#size-cells", prop_u32(2))
    f.prop("interrupt-parent", prop_u32(1))

    f.begin_node("chosen")
    f.prop("bootargs", prop_str("console=ttyS0,115200n8"))
    f.end_node()

    f.begin_node("memory@40000000")
    f.prop("device_type", prop_str("memory"))
    f.prop("reg", prop_u64(0x40000000, 0x80000000))
    f.end_node()

    f.begin_node("reserved-memory")
    f.prop("#address-cells", prop_u32(2))
    f.prop("#size-cells", prop_u32(2))
    f.prop("ranges", b"")
    f.begin_node("memory@50000000")
    f.prop("compatible", prop_str("shared-dma-pool"))
    f.prop("reg", prop_u64(0x50000000, 0x02900000))
    f.prop("no-map", b"")
    f.end_node()
    f.end_node()

    f.begin_node("psci")
    f.prop("compatible", prop_str("arm,psci-1.0", "arm,psci-0.2"))
    f.prop("method", prop_str("smc"))
    f.end_node()

    f.begin_node("interrupt-controller@c000000")
    f.prop("compatible", prop_str("arm,gic-v3"))
    f.prop("phandle", prop_u32(1))
    f.prop("#interrupt-cells", prop_u32(4))
    f.prop("interrupt-controller", b"")
    f.prop("reg", prop_u64(0x0C000000, 0x00040000, 0x0C100000, 0x00200000))
    f.end_node()

    f.begin_node("timer")
    f.prop("compatible", prop_str("arm,armv8-timer"))
    f.prop("interrupts", prop_u32(1, 13, 8, 0, 1, 14, 8, 0, 1, 11, 8, 0, 1, 10, 8, 0))
    f.end_node()

    f.begin_node("serial@11002000")
    f.prop("compatible", prop_str("mediatek,mt8183-uart", "mediatek,mt6577-uart"))
    f.prop("reg", prop_u64(0x11002000, 0x1000))
    f.prop("interrupts", prop_u32(0, 91, 8, 0))
    f.prop("status", prop_str(uart_status))
    f.end_node()

    f.begin_node("xhci@11200000")
    f.prop("compatible", prop_str("mediatek,mt8183-xhci", "mediatek,mtk-xhci"))
    f.prop("reg", prop_u64(0x11200000, 0x1000))
    f.prop("status", prop_str("okay"))
    f.end_node()

    f.begin_node("panel@0")
    f.prop("compatible", prop_str("boe,tv101wum-nl6"))
    f.prop("rotation", prop_u32(270))
    f.end_node()

    f.begin_node("firmware")
    f.prop("ranges", b"")
    f.end_node()

    f.begin_node("reserved-memory")
    f.prop("#address-cells", prop_u32(2))
    f.prop("#size-cells", prop_u32(2))
    f.prop("ranges", b"")
    f.begin_node("ramoops")
    f.prop("compatible", prop_str("ramoops"))
    f.prop("reg", prop_u64(0xFFEDB000, 0x100000))
    f.prop("record-size", prop_u32(0x40000))
    f.prop("console-size", prop_u32(0x40000))
    f.prop("ftrace-size", prop_u32(0x20000))
    f.prop("pmsg-size", prop_u32(0x20000))
    f.end_node()
    f.end_node()

    f.end_node()
    return dts, f.finish()


def build_fit(
    kernel_path: str,
    dtb_path: str,
    dtb_bytes: bytes,
    ramdisk_path: str | None,
) -> tuple[str, bytes]:
    kernel_bytes = open(kernel_path, "rb").read()
    ramdisk_bytes = open(ramdisk_path, "rb").read() if ramdisk_path else None

    # Validate Linux Arm64 Image magic ("ARM\x64" at offset 0x38)
    if len(kernel_bytes) < 64 or struct.unpack_from("<I", kernel_bytes, 0x38)[0] != 0x644D5241:
        raise ValueError(f"{kernel_path}: missing ARM64 Image magic at offset 0x38")

    ramdisk_its = ""
    conf_ramdisk = ""
    if ramdisk_path:
        ramdisk_its = f"""
        ramdisk-1 {{
            description = "KosabaOS Arm64 rootfs.img (FAT32 + kfs /usr)";
            data = /incbin/("{os.path.basename(ramdisk_path)}");
            type = "ramdisk";
            arch = "arm64";
            os = "linux";
            compression = "none";
        }};"""
        conf_ramdisk = '\n            ramdisk = "ramdisk-1";'

    its = f"""/dts-v1/;

/ {{
    description = "KosabaOS (Arm64) FIT image for Lenovo IdeaPad Duet (krane / MT8183)";
    #address-cells = <1>;

    images {{
        kernel-1 {{
            description = "KosabaOS Arm64 kernel (krane)";
            data = /incbin/("{os.path.basename(kernel_path)}");
            type = "kernel";
            arch = "arm64";
            os = "linux";
            compression = "none";
            load = <0x42000000>;
            entry = <0x42000000>;
        }};{ramdisk_its}
        fdt-1 {{
            description = "MT8183 Kukui Krane Device Tree";
            data = /incbin/("{os.path.basename(dtb_path)}");
            type = "flat_dt";
            arch = "arm64";
            compression = "none";
        }};
    }};

    configurations {{
        default = "conf-1";
        conf-1 {{
            description = "KosabaOS on MT8183 Krane";
            compatible = "google,krane-sku176", "google,krane-sku0", "google,krane", "mediatek,mt8183";
            kernel = "kernel-1";{conf_ramdisk}
            fdt = "fdt-1";
        }};
    }};
}};
"""

    f = FdtBuilder()
    f.begin_node("")
    f.prop("description", prop_str("KosabaOS (Arm64) FIT image for Lenovo IdeaPad Duet (krane / MT8183)"))
    f.prop("#address-cells", prop_u32(1))

    f.begin_node("images")

    f.begin_node("kernel-1")
    f.prop("description", prop_str("KosabaOS Arm64 kernel (krane)"))
    f.prop("data", kernel_bytes)
    f.prop("type", prop_str("kernel"))
    f.prop("arch", prop_str("arm64"))
    f.prop("os", prop_str("linux"))
    f.prop("compression", prop_str("none"))
    f.prop("load", prop_u32(0x42000000))
    f.prop("entry", prop_u32(0x42000000))
    f.end_node()

    if ramdisk_bytes is not None:
        f.begin_node("ramdisk-1")
        f.prop("description", prop_str("KosabaOS Arm64 rootfs.img (FAT32 + kfs /usr)"))
        f.prop("data", ramdisk_bytes)
        f.prop("type", prop_str("ramdisk"))
        f.prop("arch", prop_str("arm64"))
        f.prop("os", prop_str("linux"))
        f.prop("compression", prop_str("none"))
        f.end_node()

    f.begin_node("fdt-1")
    f.prop("description", prop_str("MT8183 Kukui Krane Device Tree"))
    f.prop("data", dtb_bytes)
    f.prop("type", prop_str("flat_dt"))
    f.prop("arch", prop_str("arm64"))
    f.prop("compression", prop_str("none"))
    f.end_node()

    f.end_node()  # images

    f.begin_node("configurations")
    f.prop("default", prop_str("conf-1"))
    f.begin_node("conf-1")
    f.prop("description", prop_str("KosabaOS on MT8183 Krane"))
    f.prop(
        "compatible",
        prop_str("google,krane-sku176", "google,krane-sku0", "google,krane", "mediatek,mt8183"),
    )
    f.prop("kernel", prop_str("kernel-1"))
    if ramdisk_bytes is not None:
        f.prop("ramdisk", prop_str("ramdisk-1"))
    f.prop("fdt", prop_str("fdt-1"))
    f.end_node()
    f.end_node()  # configurations

    f.end_node()  # root
    return its, f.finish()


def main() -> int:
    ap = argparse.ArgumentParser(description="Build MT8183 krane minimal DTB and Depthcharge FIT image")
    ap.add_argument("--kernel", required=True, help="Path to krane kernel.bin (ARM64 Image)")
    ap.add_argument("--ramdisk", default=None, help="Optional path to rootfs.img")
    ap.add_argument("--dtb", default=None, help="Optional pre-built DTB (e.g. extracted /sys/firmware/fdt)")
    ap.add_argument("--enable-uart", action="store_true", help="Set uart0 status=okay in minimal DTB")
    ap.add_argument("--out-dir", required=True, help="Output directory")
    args = ap.parse_args()

    os.makedirs(args.out_dir, exist_ok=True)

    if args.dtb:
        dtb_bytes = open(args.dtb, "rb").read()
        if len(dtb_bytes) < 40 or struct.unpack_from(">I", dtb_bytes, 0)[0] != FDT_MAGIC:
            print(f"error: {args.dtb} is not a valid FDT binary", file=sys.stderr)
            return 1
        dtb_out = os.path.join(args.out_dir, "krane.dtb")
        open(dtb_out, "wb").write(dtb_bytes)
    else:
        dts_text, dtb_bytes = build_minimal_krane_dtb(args.enable_uart)
        dts_out = os.path.join(args.out_dir, "mt8183-kukui-krane-minimal.dts")
        dtb_out = os.path.join(args.out_dir, "mt8183-kukui-krane-minimal.dtb")
        open(dts_out, "w", encoding="utf-8").write(dts_text)
        open(dtb_out, "wb").write(dtb_bytes)

    its_text, fit_bytes = build_fit(args.kernel, dtb_out, dtb_bytes, args.ramdisk)
    its_out = os.path.join(args.out_dir, "krane.its")
    itb_out = os.path.join(args.out_dir, "krane.itb")
    open(its_out, "w", encoding="utf-8").write(its_text)
    open(itb_out, "wb").write(fit_bytes)

    # Helper files for vbutil_kernel / futility
    open(os.path.join(args.out_dir, "kcmdline"), "w", encoding="utf-8").write(
        "console=ttyS0,115200n8 earlycon=uart8250,mmio32,0x11002000\n"
    )
    open(os.path.join(args.out_dir, "bootloader.bin"), "wb").write(b"\x00" * 512)

    print(f"krane-fit: wrote {dtb_out} ({len(dtb_bytes)} bytes)")
    print(f"krane-fit: wrote {its_out}")
    print(f"krane-fit: wrote {itb_out} ({len(fit_bytes)} bytes)")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())

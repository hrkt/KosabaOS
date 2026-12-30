#!/bin/sh
# make_krane_usb.sh -- Lenovo IdeaPad Duet (krane / MT8183) 向け FIT・USB 起動イメージ生成
#
# 使い方:
#   sh tools/image/make_krane_usb.sh [オプション]
#
# オプション:
#   --dtb PATH        実機 /sys/firmware/fdt や mainline mt8183-kukui-krane.dtb を埋め込む
#                     (省略時は最小 MT8183 Krane DTB を自動生成)
#   --enable-uart     最小 DTB で uart0 (0x11002000) を status="okay" にする
#   --no-ramdisk      rootfs.img を FIT へ同梱しない (カーネル内蔵 sd.img のみ)
#   --usb-img         cgpt がある場合、dd で書ける GPT USB イメージ krane-usb.img も生成する
#   --out-dir DIR     出力先 (既定: build/krane)
#
# 出力物 (build/krane/):
#   kernel.bin        BOARD=krane の ARM64 Image
#   rootfs.img        Arm64 rootfs (FAT32 + kfs /usr)
#   krane.its         FIT ソース
#   krane.itb         Depthcharge 向け FIT イメージ (dtc/mkimage 不要で生成)
#   krane.kpart       vbutil_kernel/futility + devkeys がある場合のみ生成 (ChromeOS 署名済みカーネル)
#   krane-usb.img     --usb-img 指定かつ cgpt がある場合のみ生成 (USB へ dd する GPT イメージ)
set -eu
SCRIPT_DIR=$(CDPATH= cd -- "$(dirname "$0")" && pwd)
REPO=$(CDPATH= cd -- "$SCRIPT_DIR/../.." && pwd)

DTB_PATH=""
ENABLE_UART=""
NO_RAMDISK=""
MAKE_USB_IMG=""
OUT_DIR="$REPO/build/krane"

while [ $# -gt 0 ]; do
    case "$1" in
        --dtb)
            [ $# -ge 2 ] || { echo "missing argument for --dtb" >&2; exit 2; }
            DTB_PATH=$2; shift 2 ;;
        --enable-uart)
            ENABLE_UART="--enable-uart"; shift ;;
        --no-ramdisk)
            NO_RAMDISK=1; shift ;;
        --usb-img)
            MAKE_USB_IMG=1; shift ;;
        --out-dir)
            [ $# -ge 2 ] || { echo "missing argument for --out-dir" >&2; exit 2; }
            OUT_DIR=$2; shift 2 ;;
        -h|--help)
            sed -n '2,22p' "$0"; exit 0 ;;
        *)
            echo "unknown option: $1" >&2; exit 2 ;;
    esac
done

mkdir -p "$OUT_DIR"

echo "krane-usb: 1. build krane kernel (BOARD=krane)"
(cd "$REPO" && BOARD=krane BUILD_NO_RUN=1 sh build.sh arm64)
cp "$REPO/build/arm64/kernel.bin" "$OUT_DIR/kernel.bin"

RAMDISK_ARG=""
if [ -z "$NO_RAMDISK" ]; then
    echo "krane-usb: 2. build arm64 rootfs.img"
    MAIN_HASH=$(git -C "$REPO" rev-parse --short=7 HEAD 2>/dev/null || echo unknown)
    python3 "$REPO/tools/image/make_rootfs.py" --arch arm64 --board virt \
        --vtfront \
        --kernel-version "$MAIN_HASH" \
        --out-dir "$OUT_DIR/rootfs"
    cp "$OUT_DIR/rootfs/rootfs.img" "$OUT_DIR/rootfs.img"
    RAMDISK_ARG="--ramdisk $OUT_DIR/rootfs.img"
fi

echo "krane-usb: 3. build Depthcharge FIT image (krane.itb)"
DTB_ARG=""
if [ -n "$DTB_PATH" ]; then
    DTB_ARG="--dtb $DTB_PATH"
fi
# shellcheck disable=SC2086
python3 "$REPO/tools/image/make_krane_fit.py" \
    --kernel "$OUT_DIR/kernel.bin" \
    $RAMDISK_ARG \
    $DTB_ARG \
    $ENABLE_UART \
    --out-dir "$OUT_DIR"

# vbutil_kernel (または futility vbutil_kernel) と ChromeOS devkeys を探す
VBUTIL=""
if command -v vbutil_kernel >/dev/null 2>&1; then
    VBUTIL="vbutil_kernel"
elif command -v futility >/dev/null 2>&1; then
    VBUTIL="futility vbutil_kernel"
fi

KEYBLOCK=""
SIGNPRIV=""
for kdir in "${VBOOT_DEVKEYS:-}" /usr/share/vboot/devkeys /usr/share/vboot/devkeys/kernel; do
    if [ -n "$kdir" ] && [ -f "$kdir/kernel.keyblock" ] && [ -f "$kdir/kernel_data_key.vbprivk" ]; then
        KEYBLOCK="$kdir/kernel.keyblock"
        SIGNPRIV="$kdir/kernel_data_key.vbprivk"
        break
    fi
done

if [ -n "$VBUTIL" ] && [ -n "$KEYBLOCK" ]; then
    echo "krane-usb: 4. pack ChromeOS kernel partition (krane.kpart)"
    # shellcheck disable=SC2086
    $VBUTIL --pack "$OUT_DIR/krane.kpart" \
        --keyblock "$KEYBLOCK" \
        --signprivate "$SIGNPRIV" \
        --version 1 \
        --vmlinuz "$OUT_DIR/krane.itb" \
        --bootloader "$OUT_DIR/bootloader.bin" \
        --config "$OUT_DIR/kcmdline" \
        --arch arm
    ls -lh "$OUT_DIR/krane.kpart"
    if [ -f "$SCRIPT_DIR/krane-update.sh" ]; then
        cp "$SCRIPT_DIR/krane-update.sh" "$OUT_DIR/update.sh"
        chmod +x "$OUT_DIR/update.sh"
    fi
else
    echo "krane-usb: 4. vbutil_kernel / devkeys 未導入のため krane.itb までで終了"
    echo "  Linux / ChromeOS 開発シェルで署名する手順:"
    echo "    sudo apt install vboot-kernel-utils cgpt"
    echo "    vbutil_kernel --pack $OUT_DIR/krane.kpart \\"
    echo "      --keyblock /usr/share/vboot/devkeys/kernel.keyblock \\"
    echo "      --signprivate /usr/share/vboot/devkeys/kernel_data_key.vbprivk \\"
    echo "      --version 1 --vmlinuz $OUT_DIR/krane.itb \\"
    echo "      --bootloader $OUT_DIR/bootloader.bin \\"
    echo "      --config $OUT_DIR/kcmdline --arch arm"
fi

if [ -n "$MAKE_USB_IMG" ] && [ -f "$OUT_DIR/krane.kpart" ]; then
    if command -v cgpt >/dev/null 2>&1; then
        echo "krane-usb: 5. create 2-partition GPT ChromeOS USB image (krane-usb.img)"
        KPART_BYTES=$(wc -c < "$OUT_DIR/krane.kpart")
        # Partition 1 (ChromeOS kernel): 512B セクタ切り上げ + 最低 32 MiB (65536 セクタ)
        KPART_SECS=$(( (KPART_BYTES + 511) / 512 ))
        if [ "$KPART_SECS" -lt 65536 ]; then
            KPART_SECS=65536
        fi
        # 2048 セクタ (1 MiB) 境界へ揃える
        P1_START=8192
        P2_START=$(( ((P1_START + KPART_SECS + 2047) / 2048) * 2048 ))
        # Partition 2 (ファイル受け渡し用 FAT32): 64 MiB (131072 セクタ、Microsoft FAT32 仕様 >= 65525 クラスタ)
        P2_SECS=131072
        # 末尾 GPT バックアップ用の予備 4096 セクタを確保
        TOTAL_MB=$(( ((P2_START + P2_SECS + 4096) * 512 + 1048575) / 1048576 ))
        USB_IMG="$OUT_DIR/krane-usb.img"
        XFER_IMG="$OUT_DIR/xfer-fat32.img"

        dd if=/dev/zero of="$USB_IMG" bs=1M count="$TOTAL_MB" status=none
        cgpt create "$USB_IMG"
        cgpt add -i 1 -t kernel -b "$P1_START" -s "$KPART_SECS" -l KosabaOS -S 1 -T 5 -P 10 "$USB_IMG"
        cgpt add -i 2 -t EBD0A0A2-B9E5-4433-87C0-68B6B72699C7 -b "$P2_START" -s "$P2_SECS" -l KOSABA_XFER "$USB_IMG"
        dd if="$OUT_DIR/krane.kpart" of="$USB_IMG" bs=512 seek="$P1_START" conv=notrunc status=none

        # Partition 2 を FAT32 フォーマット (mkfs.vfat が無ければ純 Python Microsoft FAT32 仕様生成)
        MKFS_VFAT=""
        for cand in mkfs.vfat /usr/sbin/mkfs.vfat /sbin/mkfs.vfat; do
            if command -v "$cand" >/dev/null 2>&1; then
                MKFS_VFAT="$cand"
                break
            fi
        done
        if [ -n "$MKFS_VFAT" ]; then
            dd if=/dev/zero of="$XFER_IMG" bs=512 count="$P2_SECS" status=none
            "$MKFS_VFAT" -F 32 -n KOSABA_XFER "$XFER_IMG" >/dev/null
        else
            python3 - "$XFER_IMG" "$P2_START" "$P2_SECS" <<'PYEOF'
import struct, sys

# Microsoft FAT32 File System Specification (fatgen103) に基づく 64 MiB FAT32 生成
out_path = sys.argv[1]
hidd_sec = int(sys.argv[2])
tot_sec = int(sys.argv[3])
bps = 512
spc = 1
rsvd = 32
nfats = 2
fatsz = 1
while fatsz * (bps // 4) < (tot_sec - rsvd - nfats * fatsz) // spc + 2:
    fatsz += 1
nclus = (tot_sec - rsvd - nfats * fatsz) // spc

bpb = bytearray(bps)
bpb[0:3] = b"\xEB\x58\x90"
bpb[3:11] = b"MSWIN4.1"
struct.pack_into("<HBHBHHBHHHII", bpb, 11,
                 bps, spc, rsvd, nfats, 0, 0, 0xF8, 0, 63, 255, hidd_sec, tot_sec)
struct.pack_into("<IHHIHH", bpb, 36, fatsz, 0, 0, 2, 1, 6)
bpb[64] = 0x80
bpb[66] = 0x29
struct.pack_into("<I", bpb, 67, 0x4B4F5341)
bpb[71:82] = b"KOSABA_XFER"
bpb[82:90] = b"FAT32   "
bpb[510:512] = b"\x55\xAA"

fsi = bytearray(bps)
struct.pack_into("<I", fsi, 0, 0x41615252)
struct.pack_into("<I", fsi, 484, 0x61417272)
struct.pack_into("<II", fsi, 488, nclus - 1, 3)
struct.pack_into("<I", fsi, 508, 0xAA550000)

fat_head = struct.pack("<III", 0x0FFFFFF8, 0x0FFFFFFF, 0x0FFFFFFF)
vol_ent = bytearray(32)
vol_ent[0:11] = b"KOSABA_XFER"
vol_ent[11] = 0x08

with open(out_path, "wb") as f:
    f.truncate(tot_sec * bps)
    f.seek(0)
    f.write(bpb)
    f.seek(1 * bps)
    f.write(fsi)
    f.seek(6 * bps)
    f.write(bpb)
    f.seek(7 * bps)
    f.write(fsi)
    for fi in range(nfats):
        f.seek((rsvd + fi * fatsz) * bps)
        f.write(fat_head)
    f.seek((rsvd + nfats * fatsz) * bps)
    f.write(vol_ent)
PYEOF
        fi
        dd if="$XFER_IMG" of="$USB_IMG" bs=512 seek="$P2_START" conv=notrunc status=none
        rm -f "$XFER_IMG"
        ls -lh "$USB_IMG"
        echo "  構成: P1=KosabaOS (ChromeOS kernel) + P2=KOSABA_XFER (64 MiB FAT32、Windows/ChromeOS 両方からマウント可)"
        echo "  USB メモリへの書き込み例: sudo dd if=$USB_IMG of=/dev/sdX bs=4M status=progress conv=fsync"
        echo "  2回目以降の更新は P2 へ krane.kpart を置いて Chromebook 側で: sudo dd if=/media/removable/KOSABA_XFER/krane.kpart of=/dev/sda1 bs=4M conv=fsync"
    else
        echo "krane-usb: cgpt が見つからないため krane-usb.img の生成をスキップしました" >&2
    fi
fi

echo "krane-usb: done ($OUT_DIR)"

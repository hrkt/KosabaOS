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
        echo "krane-usb: 5. create GPT ChromeOS USB image (krane-usb.img)"
        KPART_BYTES=$(wc -c < "$OUT_DIR/krane.kpart")
        # 512 バイトセクタ切り上げ + 最低 32 MiB (65536 セクタ) 確保
        KPART_SECS=$(( (KPART_BYTES + 511) / 512 ))
        if [ "$KPART_SECS" -lt 65536 ]; then
            KPART_SECS=65536
        fi
        # 先頭 GPT (8192) + カーネルパーティション + 末尾予備 (4096)
        TOTAL_MB=$(( ((8192 + KPART_SECS + 4096) * 512 + 1048575) / 1048576 ))
        USB_IMG="$OUT_DIR/krane-usb.img"
        dd if=/dev/zero of="$USB_IMG" bs=1M count="$TOTAL_MB" status=none
        cgpt create "$USB_IMG"
        cgpt add -i 1 -t kernel -b 8192 -s "$KPART_SECS" -l KosabaOS -S 1 -T 5 -P 10 "$USB_IMG"
        dd if="$OUT_DIR/krane.kpart" of="$USB_IMG" bs=512 seek=8192 conv=notrunc status=none
        ls -lh "$USB_IMG"
        echo "  USB メモリへの書き込み例: sudo dd if=$USB_IMG of=/dev/sdX bs=4M status=progress conv=fsync"
    else
        echo "krane-usb: cgpt が見つからないため krane-usb.img の生成をスキップしました" >&2
    fi
fi

echo "krane-usb: done ($OUT_DIR)"

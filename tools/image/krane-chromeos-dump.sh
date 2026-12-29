#!/bin/sh
# krane-chromeos-dump.sh -- Chromebook (ChromeOS 開発シェル) 側での初期準備スクリプト
#
# やること:
#   1. USB ブート有効化 (crossystem dev_boot_usb=1)
#   2. 実機ハードウェア情報の採取 (クリーンルーム開発の正本):
#        - krane-device.dtb  (/sys/firmware/fdt)
#        - krane-lsusb.txt   (lsusb -v / lsusb)
#        - krane-dmesg.txt   (dmesg)
#        - krane-env.txt     (crossystem / 署名ツール・devkeys の有無)
#   3. マウント済みの USB メモリ (/media/removable/<ラベル>/krane-dump/) へコピー
#
# 使い方 (ChromeOS は /tmp 等が noexec のため sh 経由で実行):
#   sh krane-chromeos-dump.sh
#   sh krane-chromeos-dump.sh /media/removable/<ラベル>
set -eu

OUT_TMP="/tmp/krane-dump"
rm -rf "$OUT_TMP"
mkdir -p "$OUT_TMP"

echo "=== 1. USB ブート有効化 ==="
sudo crossystem dev_boot_usb=1
DEV_USB=$(crossystem dev_boot_usb 2>/dev/null || echo "unknown")
echo "crossystem dev_boot_usb = $DEV_USB"

echo "=== 2. 実機情報の採取 ($OUT_TMP) ==="
if [ -r /sys/firmware/fdt ] || sudo test -r /sys/firmware/fdt; then
    sudo cp /sys/firmware/fdt "$OUT_TMP/krane-device.dtb"
    sudo chmod 644 "$OUT_TMP/krane-device.dtb"
    ls -lh "$OUT_TMP/krane-device.dtb"
else
    echo "WARN: /sys/firmware/fdt が見つかりません" >&2
fi

if command -v lsusb >/dev/null 2>&1; then
    lsusb > "$OUT_TMP/krane-lsusb.txt" 2>&1 || true
    {
        echo ""
        echo "=== lsusb -t ==="
        lsusb -t 2>&1 || true
    } >> "$OUT_TMP/krane-lsusb.txt"
else
    echo "lsusb not found" > "$OUT_TMP/krane-lsusb.txt"
fi

sudo dmesg > "$OUT_TMP/krane-dmesg.txt" 2>&1 || true
sudo chmod 644 "$OUT_TMP/krane-dmesg.txt" 2>/dev/null || true

{
    echo "date: $(date -u 2>/dev/null || true)"
    echo "uname: $(uname -a 2>/dev/null || true)"
    echo "dev_boot_usb: $DEV_USB"
    echo "futility: $(command -v futility 2>/dev/null || echo none)"
    echo "vbutil_kernel: $(command -v vbutil_kernel 2>/dev/null || echo none)"
    echo "cgpt: $(command -v cgpt 2>/dev/null || echo none)"
    echo "devkeys:"
    ls -la /usr/share/vboot/devkeys/ 2>&1 || true
    echo "lsblk:"
    lsblk -o NAME,SIZE,TRAN,RM,MODEL,MOUNTPOINT 2>&1 || true
} > "$OUT_TMP/krane-env.txt"

echo "=== 3. USB メモリへのコピー ==="
USB_DST="${1:-}"
if [ -z "$USB_DST" ] && [ -d /media/removable ]; then
    # 最初に見つかったマウント済みディレクトリを選択
    for d in /media/removable/*; do
        if [ -d "$d" ]; then
            USB_DST="$d"
            break
        fi
    done
fi

if [ -n "$USB_DST" ] && [ -d "$USB_DST" ]; then
    DEST="$USB_DST/krane-dump"
    sudo mkdir -p "$DEST"
    sudo cp "$OUT_TMP"/* "$DEST/"
    sync
    echo "保存完了: $DEST"
    ls -lh "$DEST"
else
    echo "USB メモリが見つからなかったため $OUT_TMP のみに保存しました。"
    echo "USB を挿してから次を実行してください:"
    echo "  ls /media/removable"
    echo "  sudo cp -r $OUT_TMP /media/removable/<ラベル>/ && sync"
fi

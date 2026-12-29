#!/bin/sh
# krane-chromeos-flash.sh -- Chromebook (ChromeOS 開発シェル) / Linux 側での署名＆USB 書き込み
#
# 事前に krane.itb / bootloader.bin / kcmdline の 3 ファイルを同じフォルダに置いておく。
#
# 使い方 (ChromeOS は /tmp 等が noexec のため sh 経由で実行):
#   sh krane-chromeos-flash.sh <3ファイルのフォルダ> <USBデバイス例: /dev/sda>
#
# 例:
#   sh krane-chromeos-flash.sh /tmp/krane-files /dev/sda
set -eu

if [ $# -lt 2 ]; then
    echo "使い方: sh $0 <krane.itb等のフォルダ> <USBデバイス (例: /dev/sda)>" >&2
    echo "" >&2
    echo "接続中のブロックデバイス一覧:" >&2
    lsblk -o NAME,SIZE,TRAN,RM,MODEL,MOUNTPOINT >&2 || true
    exit 2
fi

SRC_DIR="$1"
DEV="$2"

for f in krane.itb bootloader.bin kcmdline; do
    if [ ! -f "$SRC_DIR/$f" ]; then
        echo "エラー: $SRC_DIR/$f が見つかりません" >&2
        exit 1
    fi
done

# 内蔵 eMMC (mmcblk*) への誤爆を確実に防ぐ
case "$DEV" in
    /dev/mmcblk*|/dev/nvme*)
        echo "エラー: $DEV は内蔵ストレージの可能性があるため拒否しました。" >&2
        exit 1
        ;;
    /dev/sd[a-z])
        ;;
    *)
        echo "エラー: パーティション番号無しの USB デバイス (/dev/sdX) を指定してください: $DEV" >&2
        exit 1
        ;;
esac

if [ ! -b "$DEV" ]; then
    echo "エラー: ブロックデバイス $DEV が存在しません" >&2
    exit 1
fi

VBUTIL=""
if command -v vbutil_kernel >/dev/null 2>&1; then
    VBUTIL="vbutil_kernel"
elif command -v futility >/dev/null 2>&1; then
    VBUTIL="futility vbutil_kernel"
else
    echo "エラー: vbutil_kernel / futility が見つかりません" >&2
    exit 1
fi

if ! command -v cgpt >/dev/null 2>&1; then
    echo "エラー: cgpt が見つかりません" >&2
    exit 1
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
if [ -z "$KEYBLOCK" ]; then
    echo "エラー: ChromeOS devkeys (kernel.keyblock) が見つかりません" >&2
    exit 1
fi

KPART="/tmp/krane.kpart"
echo "=== 1. ChromeOS カーネル署名 ($KPART) ==="
# shellcheck disable=SC2086
$VBUTIL --pack "$KPART" \
    --keyblock "$KEYBLOCK" \
    --signprivate "$SIGNPRIV" \
    --version 1 \
    --vmlinuz "$SRC_DIR/krane.itb" \
    --bootloader "$SRC_DIR/bootloader.bin" \
    --config "$SRC_DIR/kcmdline" \
    --arch arm
ls -lh "$KPART"

KPART_BYTES=$(wc -c < "$KPART")
KPART_SECS=$(( (KPART_BYTES + 511) / 512 ))
if [ "$KPART_SECS" -lt 65536 ]; then
    KPART_SECS=65536
fi

echo ""
echo "=== 2. 書き込み先デバイスの最終確認 ==="
lsblk -o NAME,SIZE,TRAN,RM,MODEL,MOUNTPOINT "$DEV"
echo ""
printf "上記の %s の中身を全て消去して KosabaOS を書き込みます。よろしいですか？ [yes/N]: " "$DEV"
read -r ANS
if [ "$ANS" != "yes" ]; then
    echo "中止しました。"
    exit 1
fi

echo "=== 3. アンマウント & GPT 作成 & 書き込み ==="
for p in "${DEV}"*; do
    sudo umount "$p" 2>/dev/null || true
done
sudo cgpt create "$DEV"
sudo cgpt add -i 1 -t kernel -b 8192 -s "$KPART_SECS" -l KosabaOS -S 1 -T 5 -P 10 "$DEV"
sudo partx -u "$DEV" 2>/dev/null || true
sleep 1
sudo dd if="$KPART" of="${DEV}1" bs=4M status=progress conv=fsync
sync

echo ""
echo "=== 完了！ ==="
echo "再起動して Developer 警告画面で Ctrl + U を押すと KosabaOS が起動します。"

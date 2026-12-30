#!/bin/sh
# krane-update.sh (build/krane/update.sh)
# ChromeOS VT2 (root) シェルで USB の FAT32 領域にある krane.kpart を
# /dev/sda1 へ一括書き込みするためのヘルパー。
#
# 初回 (USB から直接実行; 自動で /mnt/stateful_partition/kflash.sh にも保存):
#   mkdir -p /tmp/u && mount /dev/sda3 /tmp/u && sh /tmp/u/update.sh
#
# 2 回目以降 (マウント不要、これ 1 行だけ！ -r を付けると書き込み後に自動 reboot):
#   sh /mnt/stateful_partition/kflash.sh
#   sh /mnt/stateful_partition/kflash.sh -r
set -eu

DO_REBOOT=0
if [ "${1:-}" = "-r" ]; then
    DO_REBOOT=1
fi

DEV="/dev/sda"
PART_KERN="/dev/sda1"
MNT="/tmp/u"
SELF_DIR=$(CDPATH= cd -- "$(dirname "$0")" && pwd)
KPART=""
MOUNTED_BY_ME=0

# 1. 同じフォルダに krane.kpart があればそれを使用、無ければ /dev/sda3 -> /dev/sda2 を自動マウント
if [ -f "$SELF_DIR/krane.kpart" ]; then
    KPART="$SELF_DIR/krane.kpart"
else
    mkdir -p "$MNT"
    umount "$MNT" 2>/dev/null || true
    for p in /dev/sda3 /dev/sda2; do
        if [ -b "$p" ] && mount "$p" "$MNT" 2>/dev/null; then
            if [ -f "$MNT/krane.kpart" ]; then
                KPART="$MNT/krane.kpart"
                MOUNTED_BY_ME=1
                break
            fi
            umount "$MNT" 2>/dev/null || true
        fi
    done
fi

if [ -z "$KPART" ] || [ ! -f "$KPART" ]; then
    echo "エラー: krane.kpart が見つかりません (/dev/sda3・/dev/sda2 を確認してください)" >&2
    exit 1
fi

if [ ! -b "$PART_KERN" ]; then
    echo "エラー: $PART_KERN が存在しません (USB メモリが挿さっているか確認してください)" >&2
    [ "$MOUNTED_BY_ME" -eq 1 ] && umount "$MNT" 2>/dev/null || true
    exit 1
fi

# 次回以降マウント不要で呼べるよう stateful パーティションへ控えを保存
if [ -d /mnt/stateful_partition ] && [ "$0" != "/mnt/stateful_partition/kflash.sh" ]; then
    cp "$0" /mnt/stateful_partition/kflash.sh 2>/dev/null || true
fi

ls -lh "$KPART"
cgpt add -i 1 -S 1 -T 5 -P 10 "$DEV"
dd if="$KPART" of="$PART_KERN" bs=4M status=progress conv=fsync
sync

if [ "$MOUNTED_BY_ME" -eq 1 ]; then
    umount "$MNT" 2>/dev/null || true
elif [ "$SELF_DIR" = "$MNT" ]; then
    # USB 上から直接 sh 実行した場合は遅延アンマウントで安全に外す
    umount -l "$MNT" 2>/dev/null || true
fi

echo "=== 書き込み完了！ (次回は: sh /mnt/stateful_partition/kflash.sh -r) ==="
if [ "$DO_REBOOT" -eq 1 ]; then
    echo "再起動します..."
    reboot
else
    echo "reboot で再起動して Ctrl + U を押してください。"
fi

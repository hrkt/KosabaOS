#!/bin/sh
# KosabaOS (QEMU virt) の起動口。
#
# シリアルは標準入出力へ出す (-nographic)。終了は
# Ctrl-A x (QEMU のエスケープ)。Ctrl-A c で QEMU モニタへ
# 切り替わる。
#
# /mnt/sd は virtio-blk の FAT イメージ。初回は同梱の
# rootfs.img を /data/sd.img へ複製し、以後はそれを使う。
# /data にボリュームを付ければ書き込みが残り、付けなければ
# コンテナと一緒に消える。KOSABA_SD=none でディスク無し
# 起動 (埋め込み ramdisk のみ、/usr と man は使えない)。
# 追加の引数は QEMU へそのまま渡す。
set -e

KOSABA_HOME=${KOSABA_HOME:-/opt/kosabaos}
KOSABA_DATA=${KOSABA_DATA:-/data}
QEMU=${QEMU:-qemu-system-riscv64}

drive_args=""
if [ "${KOSABA_SD:-}" != "none" ]; then
    sd_img="$KOSABA_DATA/sd.img"
    if [ ! -f "$sd_img" ]; then
        mkdir -p "$KOSABA_DATA" 2>/dev/null || true
        if ! cp "$KOSABA_HOME/rootfs.img" "$sd_img" 2>/dev/null; then
            # /data が書けない環境では一時コピーで動かす
            sd_img=$(mktemp /tmp/kosabaos-sd.XXXXXX.img)
            cp "$KOSABA_HOME/rootfs.img" "$sd_img"
            echo "kosabaos: /data is not writable; sd image is temporary" >&2
        fi
    fi
    drive_args="-drive file=$sd_img,format=raw,if=none,id=vblk0 -device virtio-blk-device,drive=vblk0"
fi

echo "KosabaOS on QEMU virt. Exit with Ctrl-A x." >&2
# $drive_args は意図的に分割して QEMU へ渡す
exec "$QEMU" -machine virt -bios default \
    -kernel "$KOSABA_HOME/kernel.bin" -m 128M \
    -nographic \
    $drive_args \
    "$@"

#!/bin/sh
# build-fnv.sh -- fnv を IwaC でビルドする
#
#   sh build-fnv.sh     → fnv.elf (このディレクトリ)
#
# 経路は iwac --kosaba --elf (ELF オブジェクト .eo) →
# nori (リンク)。recv/build-recv.sh と同じ流儀。
# ツールチェーンの場所は IWAC_DIR で差し替え可能
# (既定は ~/workspace/iwac/iwac)。
#
# 出来た fnv.elf が OS 側の「素材」で、build.sh が
# あるときだけ -DFNV_EMBED で取り込む。
set -e
cd "$(dirname "$0")"

IWAC_DIR=${IWAC_DIR:-../../../../../iwac/iwac}
if [ ! -x "$IWAC_DIR/iwac" ]; then
    (cd "$IWAC_DIR" && ./build.sh)
fi
if [ ! -x "$IWAC_DIR/nori/nori" ]; then
    (cd "$IWAC_DIR/nori" && ./build.sh)
fi

"$IWAC_DIR/iwac" --kosaba --elf fnv.c > fnv.eo
"$IWAC_DIR/nori/nori" fnv.eo > fnv.elf
rm -f fnv.eo
ls -l fnv.elf

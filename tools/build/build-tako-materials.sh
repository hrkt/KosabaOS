#!/bin/sh
# build-tako-materials.sh -- tako + BASIC 素材を rootfs 用に用意する
#
# Web デモ (web-demo/build-demo.sh) と Docker 版
# (docker/Dockerfile) の両方から呼ばれる共通手順。
# rootfs マニフェストの optional:tako 組の成果物を
# tako-materials/ 配下へ置く:
#
#   tako-materials/tako.elf        6502 エミュレータ tako
#   tako-materials/basic.bin       Microsoft BASIC (msbasic)
#   tako-materials/licenses/tako.txt ライセンス表記全文
#   tako-materials/NOTICE.md       出所・版・使い方
#
# 取得と固定:
#   tako は公開リポジトリ https://github.com/hrkt/tako.git を
#   TAKO_REV、basic.bin の元ソース mist64/msbasic は
#   https://github.com/mist64/msbasic.git を MSBASIC_REV で
#   取得する。KosabaOS リポジトリへソースやバイナリは
#   コミットしない (IwaC 素材と同じ流儀)。追随するときは
#   下の固定コミットを書き換える。
#   手元に作業木がある場合は TAKO_DIR / MSBASIC_DIR で
#   指せる。その場合はその作業木をそのまま使う。
#
# ビルド道具:
#   tako.elf は IwaC (iwac + nori) で組む。IWAC_DIR で
#   指すか、手元の並びか、build-iwac-materials.sh が取得した
#   .iwac-src を使う。basic.bin は cc65 (ca65 / ld65) で
#   組み立てる。CC65_DIR で bin の場所を指せる。
set -eu
SCRIPT_DIR=$(CDPATH= cd -- "$(dirname "$0")" && pwd)
REPO=$(CDPATH= cd -- "$SCRIPT_DIR/../.." && pwd)
ARCH="$REPO/build/riscv64"
mkdir -p "$ARCH"

TAKO_REPO=${TAKO_REPO:-https://github.com/hrkt/tako.git}
TAKO_REV=${TAKO_REV:-61a0639ceee4a743ca34f9d9943aea0c06413187}
MSBASIC_REPO=${MSBASIC_REPO:-https://github.com/mist64/msbasic.git}
MSBASIC_REV=${MSBASIC_REV:-2a0bc2fe0db13f8cf1b5c40b1d5617263cdb9cb4}
OUT="$ARCH/tako-materials"

# --- tako の作業木を用意する ---
if [ -n "${TAKO_DIR:-}" ]; then
    TAKO_SRC=$TAKO_DIR
elif [ -f "$REPO/../../tako/tako.c" ]; then
    TAKO_SRC=$(cd "$REPO/../../tako" && pwd)
else
    TAKO_SRC="$ARCH/.tako-src"
    if [ ! -d "$TAKO_SRC/.git" ]; then
        echo "tako-materials: clone $TAKO_REPO"
        git clone -q "$TAKO_REPO" "$TAKO_SRC"
    fi
    git -C "$TAKO_SRC" fetch -q origin "$TAKO_REV" 2>/dev/null || \
        git -C "$TAKO_SRC" fetch -q origin
    git -C "$TAKO_SRC" checkout -q "$TAKO_REV"
fi
TAKO_ACTUAL=$(git -C "$TAKO_SRC" rev-parse HEAD 2>/dev/null || echo unknown)
echo "tako-materials: tako $TAKO_ACTUAL ($TAKO_SRC)"

# --- msbasic の作業木を用意する ---
if [ -n "${MSBASIC_DIR:-}" ]; then
    MSBASIC_SRC=$MSBASIC_DIR
elif [ -f "$REPO/../../tako-scratch/msbasic/msbasic.s" ]; then
    MSBASIC_SRC=$(cd "$REPO/../../tako-scratch/msbasic" && pwd)
else
    MSBASIC_SRC="$ARCH/.msbasic-src"
    if [ ! -d "$MSBASIC_SRC/.git" ]; then
        echo "tako-materials: clone $MSBASIC_REPO"
        git clone -q "$MSBASIC_REPO" "$MSBASIC_SRC"
    fi
    git -C "$MSBASIC_SRC" fetch -q origin "$MSBASIC_REV" 2>/dev/null || \
        git -C "$MSBASIC_SRC" fetch -q origin
    git -C "$MSBASIC_SRC" checkout -q "$MSBASIC_REV"
fi
MSBASIC_ACTUAL=$(git -C "$MSBASIC_SRC" rev-parse HEAD 2>/dev/null || echo unknown)
echo "tako-materials: msbasic $MSBASIC_ACTUAL ($MSBASIC_SRC)"

# --- IwaC (iwac + nori) を用意する ---
if [ -n "${IWAC_DIR:-}" ]; then
    IWAC_SRC=$IWAC_DIR
elif [ -d "$REPO/../../iwac/iwac/src" ]; then
    IWAC_SRC=$(cd "$REPO/../../iwac/iwac" && pwd)
elif [ -d "$ARCH/.iwac-src/src" ]; then
    IWAC_SRC="$ARCH/.iwac-src"
else
    echo "tako-materials: IwaC が見つかりません" >&2
    echo "  先に build-iwac-materials.sh を回すか IWAC_DIR を指してください" >&2
    exit 1
fi
if [ ! -x "$IWAC_SRC/iwac" ]; then
    (cd "$IWAC_SRC" && ./build.sh >/dev/null)
fi
if [ ! -x "$IWAC_SRC/nori/nori" ]; then
    (cd "$IWAC_SRC/nori" && ./build.sh >/dev/null)
fi
IWAC_ACTUAL=$(git -C "$IWAC_SRC" rev-parse HEAD 2>/dev/null || echo unknown)

# --- cc65 を確認する ---
if [ -n "${CC65_DIR:-}" ]; then
    CA65="$CC65_DIR/ca65"
    LD65="$CC65_DIR/ld65"
else
    CA65=ca65
    LD65=ld65
fi
if ! command -v "$CA65" >/dev/null 2>&1 || \
   ! command -v "$LD65" >/dev/null 2>&1; then
    echo "tako-materials: cc65 (ca65 / ld65) が見つかりません" >&2
    echo "  例: sudo apt install cc65。場所は CC65_DIR で指せます" >&2
    exit 1
fi

# --- 成果物を組む ---
# 作業木を汚さないよう、tako.c と build-basic.sh は
# 一時置き場へ写してから組む
WORK="$ARCH/.tako-work"
rm -rf "$OUT" "$WORK"
mkdir -p "$OUT/licenses" "$WORK"
cp "$TAKO_SRC/tako.c" "$WORK/"
(cd "$WORK" && "$IWAC_SRC/iwac" --kosaba --elf tako.c > tako.eo && \
    "$IWAC_SRC/nori/nori" tako.eo > "$OUT/tako.elf")
cp "$TAKO_SRC/build-basic.sh" "$WORK/"
(cd "$WORK" && MSBASIC_DIR="$MSBASIC_SRC" \
    MSBASIC_WORK="$WORK/msbasic-kosaba" \
    CC65_DIR="${CC65_DIR:-}" sh build-basic.sh >/dev/null)
cp "$WORK/basic.bin" "$OUT/basic.bin"
cp "$TAKO_SRC/doc/license-notice.txt" "$OUT/licenses/tako.txt"
rm -rf "$WORK"

cat > "$OUT/NOTICE.md" <<EOF
# tako + Microsoft BASIC について

この rootfs には 6502 エミュレータ tako と、その上で動く
Microsoft BASIC が入っています。

- 起動: tako /usr/share/tako/basic.bin
- MEMORY SIZE? と TERMINAL WIDTH? はそのまま Enter
- キーワードと変数名は大文字で書きます
- INPUT の区切りはセミコロンです (例: 10 INPUT "A=";A)
- 終了は ESC で Nish へ戻ります
- LOAD / SAVE はファイル名を指定します

## 出所と版

- tako: https://github.com/hrkt/tako
  版 (コミット): $TAKO_ACTUAL
  /usr/bin/tako は IwaC でビルドした自作 6502
  エミュレータです (IwaC 版: $IWAC_ACTUAL)
- Microsoft BASIC: mist64/msbasic
  https://github.com/mist64/msbasic
  版 (コミット): $MSBASIC_ACTUAL
  /usr/share/tako/basic.bin は、msbasic に KosabaOS 用
  ターゲットを足して cc65 で組み立てたものです。
  cc65 はビルド道具のみで、basic.bin には含まれません

ライセンス表記の全文は /usr/share/licenses/tako.txt に
置いてあります (mist64/msbasic の 2-clause BSD 全文と
クレジット、Microsoft BASIC-M6502 の MIT 全文、公式配布・
承認ではない旨)。
EOF
echo "tako-materials: done -> $OUT"
ls -l "$OUT/tako.elf" "$OUT/basic.bin"

#!/bin/sh
# build-demo.sh -- KosabaOS Wasm デモをこのリポジトリから生成する
#
#   sh build-demo.sh                 生成 → 起動確認 (demo/ に一式)
#   sh build-demo.sh --publish DIR   生成 → 確認 → DIR へ写す
#                                    (DIR は公開先の kosabaos/ 相当。
#                                     git の commit/push はしない)
#
# 公開先の既定は無し。公開版は https://hrkt.github.io/KosabaOS/
# で、通常は .github/workflows/pages.yml が main への push で
# 生成して公開する。--publish は手で写したいとき用。
#
# 生成物は demo/ (静的配信する一式) と .build/ .deps/ に置き、
# どれも git 管理外。仕組みと前提は README.md 参照。
set -eu
cd "$(dirname "$0")"
WEB_DIR=$(pwd)
REPO=$(cd .. && pwd)
ARCH="$REPO/build/riscv64"
TOOLS_BUILD="$REPO/tools/build"
DEPS="$WEB_DIR/.deps"
BUILD="$WEB_DIR/.build"
mkdir -p "$DEPS" "$BUILD"

PUBLISH_DIR=""
case "${1:-}" in
    "") ;;
    --publish)
        [ -n "${2:-}" ] || { echo "usage: sh build-demo.sh [--publish DIR]" >&2; exit 2; }
        PUBLISH_DIR=$2 ;;
    *) echo "usage: sh build-demo.sh [--publish DIR]" >&2; exit 2 ;;
esac

# クロスコンパイラは tools/build/build-riscv64.sh と同じ選び方に寄せる:
# 環境変数 → リポジトリの隣の tools/riscv-gcc → システムのもの
if [ -z "${CROSS_COMPILE:-}" ]; then
    if [ -x "$REPO/../tools/riscv-gcc/bin/riscv-none-elf-gcc" ]; then
        CROSS_COMPILE="$REPO/../tools/riscv-gcc/bin/riscv-none-elf-"
    else
        CROSS_COMPILE=riscv64-linux-gnu-
    fi
fi

# --- 前提チェック ---
# ビルドを始める前に、足りないものを全部挙げて止まる。
# 途中で「rustup: not found」のような形で落ちると原因が
# 分かりにくいため (実際に手元でそうなった)
MISSING=""
add_missing() { MISSING="$MISSING
  - $1
      $2"; }
command -v git >/dev/null 2>&1 || \
    add_missing "git (OpenSBI / riscv-rust の clone に使う)" \
        "例: sudo apt install git / brew install git"
command -v python3 >/dev/null 2>&1 || \
    add_missing "python3 (rootfs 生成と配信に使う)" \
        "例: sudo apt install python3 / brew install python3"
command -v node >/dev/null 2>&1 || \
    add_missing "node (起動確認に使う)" \
        "例: sudo apt install nodejs / brew install node"
command -v make >/dev/null 2>&1 || \
    add_missing "make (OpenSBI のビルドに使う)" \
        "例: sudo apt install make / brew install make"
if [ -z "${CC65_DIR:-}" ]; then
    command -v ca65 >/dev/null 2>&1 && command -v ld65 >/dev/null 2>&1 || \
        add_missing "cc65 (ca65 / ld65、tako の basic.bin 組み立てに使う)" \
            "例: sudo apt install cc65 / brew install cc65。場所は CC65_DIR で指せる"
fi
for tool in gcc objcopy ld; do
    command -v "${CROSS_COMPILE}$tool" >/dev/null 2>&1 || \
        add_missing "${CROSS_COMPILE}$tool (カーネルと OpenSBI のビルドに使う)" \
            "例: sudo apt install gcc-riscv64-linux-gnu (その場合は CROSS_COMPILE=riscv64-linux-gnu-)。手持ちの toolchain は CROSS_COMPILE=<接頭辞> で指定できる"
done
if [ -n "$MISSING" ]; then
    echo "build-demo: 前提コマンドが足りません:$MISSING" >&2
    echo "build-demo: 揃えてからもう一度実行してください (詳細は README.md の「単体でデモする手順」)" >&2
    exit 1
fi
# Wasm エミュレータ生成が要る場合だけ Rust 側の前提も先に見る。
# pkg が既にあれば Rust 無しでもデモ生成は通る。ただし
# fork パッチが pkg より新しければ作り直す (古い pkg のまま
# 新しいカーネルを走らせると、デバイス仕様の食い違いで
# 静かに壊れる。仮想オーディオの FREE レジスタ追加時に
# 実際に踏んだ)
if [ ! -f "$BUILD/pkg-web/riscv_emu_rust_wasm_bg.wasm" ] || \
   [ ! -f "$WEB_DIR/node-test/pkg/riscv_emu_rust_wasm_bg.wasm" ] || \
   [ "$WEB_DIR/riscv-rust-fork.patch" -nt \
     "$BUILD/pkg-web/riscv_emu_rust_wasm_bg.wasm" ]; then
    sh "$WEB_DIR/build-wasm.sh" --check
fi

MAIN_HASH=$(git -C "$REPO" rev-parse --short=7 HEAD 2>/dev/null || echo unknown)
if [ -n "$(git -C "$REPO" status --porcelain --untracked-files=no 2>/dev/null)" ]; then
    # 汚れた木では KERNEL_VERSION が -dirty になるので、
    # 起動確認の版照合は行わない
    EXPECT_HASH=""
    echo "build-demo: working tree is dirty (version check skipped)"
else
    EXPECT_HASH=$MAIN_HASH
fi
echo "build-demo: KosabaOS HEAD = $MAIN_HASH"

# --- 1. 素材を用意する ---
# IwaC 一式 (iwac 本体、OpenBSD 移植の wc/cat/head/tail/ls/
# echo/tee/tr/cut/uniq/true/false/od/kill/cp/mv/rm/mkdir/rmdir/chmod/basename/dirname/yes/pwd と自前の
# fgrep/kod/ktime (time は ktime の別名) と gzip/gunzip/zcat/diff/patch/tar/dc/bc/env/printenv、
# libc) と tako + Microsoft BASIC はデモの目玉として常に
# 入れる。取得と版の固定は build-iwac-materials.sh と
# build-tako-materials.sh が担い、手元に無ければ公開
# リポジトリから固定コミットを取得する。
# fnv も同じ IwaC で毎回ビルドし直してソースに追随させる
MATERIALS=iwac,tako
CROSS_COMPILE="$CROSS_COMPILE" sh "$TOOLS_BUILD/build-iwac-materials.sh"
sh "$TOOLS_BUILD/build-tako-materials.sh"
if [ -z "${IWAC_DIR:-}" ] && [ ! -d "$REPO/../../iwac/iwac" ]; then
    IWAC_DIR="$ARCH/.iwac-src"
    export IWAC_DIR
fi
if [ -f "$REPO/userland/apps/fnv/build-fnv.sh" ]; then
    sh "$REPO/userland/apps/fnv/build-fnv.sh" >/dev/null
    echo "build-demo: fnv material built"
    MATERIALS="$MATERIALS,fnv"
fi
# ikesu 素材も同様。無ければ ikesu 無しのデモになる
IKESU_DIR=${IKESU_DIR:-$REPO/../../ikesu}
if [ -f "$IKESU_DIR/build/ikesu.elf" ] && \
   [ -f "$IKESU_DIR/build/player.wasm" ] && \
   [ -f "$IKESU_DIR/testdata/test.mp3" ]; then
    MATERIALS="${MATERIALS:+$MATERIALS,}ikesu"
else
    echo "build-demo: ikesu 素材なしで進める ($IKESU_DIR)" >&2
fi

# --- 2. カーネル (virt) をビルド ---
echo "build-demo: build kernel (virt)"
(cd "$REPO" && BUILD_NO_RUN=1 sh build.sh) > "$BUILD/kernel.log" 2>&1
grep "materials embedded" "$BUILD/kernel.log" || true
grep "KERNEL_VERSION" "$BUILD/kernel.log" || true
KERNEL_BIN="$ARCH/kernel.bin"
ls -l "$KERNEL_BIN"

# --- 3. rootfs.img を作る ---
# /usr (FAT 上の KOSABA.IMG、kfs 読み専用) と man はディスク側にあるので、
# デモにも rootfs.img を載せて virtio-blk の SD 役にする。
# 成果物は virt ビルド直後の姿で読む必要があるため、
# カーネルビルドの直後にここで生成する
# (BOARD=k210 ビルドを挟むと素材が消える)
echo "build-demo: build rootfs.img"
python3 "$REPO/tools/image/make_rootfs.py" --board virt \
    --kernel-version "$MAIN_HASH" \
    --out-dir "$BUILD/rootfs" > "$BUILD/rootfs.log" 2>&1
tail -n 3 "$BUILD/rootfs.log"

# --- 4. OpenSBI v0.8 fw_payload 化 ---
# v0.8 を使う理由は README の「起動方式の判断記録」参照
# (1.5.1 はこのエミュレータで hang する)
if [ ! -d "$DEPS/opensbi-0.8" ]; then
    echo "build-demo: clone OpenSBI v0.8"
    git clone -q --depth 1 -b v0.8 \
        https://github.com/riscv-software-src/opensbi.git \
        "$DEPS/opensbi-0.8"
fi
echo "build-demo: build OpenSBI fw_payload"
FW_DIR="$DEPS/opensbi-0.8/build/platform/generic/firmware"
rm -f "$FW_DIR/fw_payload.elf" "$FW_DIR/fw_payload.bin"
# -std=gnu17 は新しい gcc 対策。既定が C23 だと v0.8 の
# typedef int bool; がキーワードと衝突して落ちる
make -C "$DEPS/opensbi-0.8" PLATFORM=generic \
    PLATFORM_RISCV_ISA=rv64imafdc_zicsr_zifencei \
    CROSS_COMPILE="$CROSS_COMPILE" \
    CC="${CROSS_COMPILE}gcc -std=gnu17" \
    FW_PAYLOAD_PATH="$KERNEL_BIN" > "$BUILD/fw.log" 2>&1

# --- 5. Wasm エミュレータ (pkg) ---
if [ ! -f "$BUILD/pkg-web/riscv_emu_rust_wasm_bg.wasm" ] || \
   [ ! -f "$WEB_DIR/node-test/pkg/riscv_emu_rust_wasm_bg.wasm" ] || \
   [ "$WEB_DIR/riscv-rust-fork.patch" -nt \
     "$BUILD/pkg-web/riscv_emu_rust_wasm_bg.wasm" ]; then
    sh "$WEB_DIR/build-wasm.sh"
fi

# --- 6. demo/ に一式を集める ---
# demo/ 直下は入口ページ (top.html)、RISC-V 版は demo/riscv64/、
# Arm64 版は build-arm64-demo.sh が demo/arm64/ へ集める
echo "build-demo: assemble demo/"
rm -rf "$WEB_DIR/demo"
mkdir -p "$WEB_DIR/demo/riscv64/pkg" "$WEB_DIR/demo/riscv64/xtermjs" \
    "$WEB_DIR/demo/riscv64/LICENSES"
cp "$WEB_DIR/top.html" "$WEB_DIR/demo/index.html"
cp "$WEB_DIR/index.html" "$WEB_DIR/demo/riscv64/index.html"
# ロゴ正本は assets/。header 表示と favicon 用に写す
for d in "$WEB_DIR/demo" "$WEB_DIR/demo/riscv64"; do
    cp "$REPO/assets/logo.svg" "$d/logo.svg"
    cp "$REPO/assets/logo-48.png" "$d/logo-48.png"
    cp "$REPO/assets/logo-32.png" "$d/logo-32.png"
    cp "$REPO/assets/logo-180.png" "$d/logo-180.png"
done
cp "$FW_DIR/fw_payload.elf" "$WEB_DIR/demo/riscv64/kosabaos.elf"
cp "$BUILD/rootfs/rootfs.img" "$WEB_DIR/demo/riscv64/rootfs.img"
cp "$WEB_DIR/riscv-rust-fork.patch" \
    "$WEB_DIR/demo/riscv64/riscv-rust-fork.patch"
cp "$BUILD/pkg-web/"* "$WEB_DIR/demo/riscv64/pkg/"
cp "$WEB_DIR/xtermjs/"* "$WEB_DIR/demo/riscv64/xtermjs/"
cp "$WEB_DIR/LICENSES/"* "$WEB_DIR/demo/riscv64/LICENSES/"
ls -l "$WEB_DIR/demo/riscv64/kosabaos.elf" \
    "$WEB_DIR/demo/riscv64/rootfs.img"

# --- 7. 起動確認 (Node ヘッドレス) ---
# index.html の module スクリプト構文も見る
# (8進エスケープで壊して公開した前例がある)
python3 - "$WEB_DIR/demo/riscv64/index.html" <<'EOF'
import re, sys
html = open(sys.argv[1]).read()
m = re.search(r'<script type="module">(.*?)</script>', html, re.S)
open('/tmp/demo-index-check.mjs', 'w').write(m.group(1))
EOF
node --check /tmp/demo-index-check.mjs
echo "build-demo: index.html syntax OK"
VERIFY_MATERIALS=$MATERIALS \
    node "$WEB_DIR/node-test/verify-demo.js" "$EXPECT_HASH"

echo "build-demo: done. 開き方:"
echo "  cd $WEB_DIR/demo && python3 -m http.server 8000"
echo "  ブラウザで http://localhost:8000/"

# --- 8. 公開先へ写す (指定されたときだけ) ---
if [ -n "$PUBLISH_DIR" ]; then
    mkdir -p "$PUBLISH_DIR"
    cp -R "$WEB_DIR/demo/." "$PUBLISH_DIR/"
    echo "build-demo: copied to $PUBLISH_DIR"
    echo "build-demo: commit/push は公開先リポジトリ側で手で行う"
fi

#!/bin/sh
# build-arm64-demo.sh -- KosabaOS (Arm64) Wasm デモを web-demo/demo/arm64/ へ生成する
#
#   sh web-demo/arm64/build-arm64-demo.sh
#
# RISC-V 版デモ (web-demo/demo/) とは別ページ (web-demo/demo/arm64/)
# として配置する。GitHub Pages では https://hrkt.github.io/KosabaOS/arm64/
# に公開される。
#
# エミュレータは MIT ライセンスの waarm64 (gbl08ma/waarm64) を無改造で使う。
# 環境変数 WAARM64_WASM でビルド済みの waarm64_core.wasm を直接渡すこともできる。
set -eu
cd "$(dirname "$0")"
ARM_WEB_DIR=$(pwd)
WEB_DIR=$(cd .. && pwd)
REPO=$(cd ../.. && pwd)
ARCH_BUILD="$REPO/build/arm64"
TOOLS_BUILD="$REPO/tools/build"
DEPS="$WEB_DIR/.deps/arm64"
BUILD="$WEB_DIR/.build/arm64"
OUT="$WEB_DIR/demo/arm64"
mkdir -p "$DEPS" "$BUILD"

# 固定版の waarm64 (MIT License, ABI 74) と rust-toolchain.toml の nightly 版
WAARM64_REPO="https://github.com/gbl08ma/waarm64.git"
WAARM64_REV="5bc4a58e34d3feaaf8f3221968cd743ddb112171"
WAARM64_TOOLCHAIN="nightly-2026-09-24"

# Arm64 クロスコンパイラの選択 (build-arm64.sh と揃える)
if [ -z "${CROSS_COMPILE:-}" ]; then
    if [ -x "$REPO/../tools/aarch64-gcc/bin/aarch64-none-elf-gcc" ]; then
        CROSS_COMPILE="$REPO/../tools/aarch64-gcc/bin/aarch64-none-elf-"
    else
        CROSS_COMPILE=aarch64-linux-gnu-
    fi
fi

# --- 前提チェック ---
MISSING=""
add_missing() { MISSING="$MISSING
  - $1
      $2"; }
command -v git >/dev/null 2>&1 || \
    add_missing "git" "例: sudo apt install git"
command -v python3 >/dev/null 2>&1 || \
    add_missing "python3" "例: sudo apt install python3"
command -v node >/dev/null 2>&1 || \
    add_missing "node (起動確認に使う)" "例: sudo apt install nodejs"
for tool in gcc objcopy ld; do
    command -v "${CROSS_COMPILE}$tool" >/dev/null 2>&1 || \
        add_missing "${CROSS_COMPILE}$tool (Arm64 カーネルビルドに使う)" \
            "例: sudo apt install gcc-aarch64-linux-gnu"
done
if [ -n "$MISSING" ]; then
    echo "build-arm64-demo: 前提コマンドが足りません:$MISSING" >&2
    exit 1
fi

MAIN_HASH=$(git -C "$REPO" rev-parse --short=7 HEAD 2>/dev/null || echo unknown)
if [ -n "$(git -C "$REPO" status --porcelain --untracked-files=no 2>/dev/null)" ]; then
    EXPECT_HASH=""
    echo "build-arm64-demo: working tree is dirty (version check skipped)"
else
    EXPECT_HASH=$MAIN_HASH
fi
echo "build-arm64-demo: KosabaOS HEAD = $MAIN_HASH"

# --- 1. Arm64 IwaC 素材を用意する ---
echo "build-arm64-demo: build arm64 iwac materials"
if [ -z "${IWAC_DIR:-}" ] && [ -d "$REPO/../IwaC" ]; then
    IWAC_DIR="$REPO/../IwaC"
    export IWAC_DIR
fi
ARCH=arm64 CROSS_COMPILE="$CROSS_COMPILE" \
    sh "$TOOLS_BUILD/build-iwac-materials.sh" > "$BUILD/iwac.log" 2>&1

# --- 2. Arm64 カーネル (virt) をビルド ---
echo "build-arm64-demo: build arm64 kernel (virt)"
(cd "$REPO" && BUILD_NO_RUN=1 CROSS_COMPILE="$CROSS_COMPILE" sh build.sh arm64) \
    > "$BUILD/kernel.log" 2>&1
grep "KERNEL_VERSION" "$BUILD/kernel.log" || true
KERNEL_BIN="$ARCH_BUILD/kernel.bin"
ls -l "$KERNEL_BIN"

# --- 3. Arm64 rootfs.img を作る (DTB initrd として渡す) ---
echo "build-arm64-demo: build arm64 rootfs.img"
python3 "$REPO/tools/image/make_rootfs.py" --arch arm64 --board virt \
    --kernel-version "$MAIN_HASH" \
    --out-dir "$BUILD/rootfs" > "$BUILD/rootfs.log" 2>&1
tail -n 3 "$BUILD/rootfs.log"

# --- 4. waarm64_core.wasm (MIT) を用意する ---
CACHED_WASM="$BUILD/waarm64_core-${WAARM64_REV}.wasm"
if [ -n "${WAARM64_WASM:-}" ] && [ -f "$WAARM64_WASM" ]; then
    echo "build-arm64-demo: using WAARM64_WASM=$WAARM64_WASM"
    WASM_BIN="$WAARM64_WASM"
elif [ -f "$CACHED_WASM" ]; then
    echo "build-arm64-demo: using cached $CACHED_WASM"
    WASM_BIN="$CACHED_WASM"
else
    if ! command -v cargo >/dev/null 2>&1; then
        echo "build-arm64-demo: cargo が見つかりません (WAARM64_WASM でビルド済み wasm を指定することもできます)" >&2
        exit 1
    fi
    if [ ! -d "$DEPS/waarm64/.git" ]; then
        echo "build-arm64-demo: clone waarm64 ($WAARM64_REV)"
        git clone -q --filter=blob:none --no-checkout "$WAARM64_REPO" "$DEPS/waarm64"
    fi
    git -C "$DEPS/waarm64" fetch -q --depth 1 origin "$WAARM64_REV" 2>/dev/null || true
    git -C "$DEPS/waarm64" checkout -q "$WAARM64_REV"

    echo "build-arm64-demo: build waarm64_core.wasm ($WAARM64_TOOLCHAIN)"
    if command -v rustup >/dev/null 2>&1; then
        CARGO_CMD="rustup run $WAARM64_TOOLCHAIN cargo"
    else
        CARGO_CMD="cargo"
    fi
    (cd "$DEPS/waarm64" && $CARGO_CMD build -p waarm64-core \
        --target wasm32-unknown-unknown --release \
        -Zbuild-std=panic_abort,std \
        --config 'profile.release.debug=false' \
        --config 'profile.release.lto="thin"') \
        > "$BUILD/waarm64.log" 2>&1
    cp "$DEPS/waarm64/target/wasm32-unknown-unknown/release/waarm64_core.wasm" "$CACHED_WASM"
    WASM_BIN="$CACHED_WASM"
fi
ls -lh "$WASM_BIN"

# --- 5. demo/arm64/ に一式を集める ---
# COEP: require-corp の Service Worker スコープを arm64/ 配下に閉じるため、
# xtermjs とロゴも arm64/ 配下へ配置する。
# waarm64_core.wasm から DWARF デバッグ用のカスタムセクションを取り除き、
# 配信サイズを約 9.5MB → 約 1.8MB に抑える (target_features は残す)。
echo "build-arm64-demo: assemble demo/arm64/"
rm -rf "$OUT"
mkdir -p "$OUT/xtermjs" "$OUT/LICENSES"
cp "$ARM_WEB_DIR/index.html" "$OUT/index.html"
cp "$ARM_WEB_DIR/arm64-vm.js" "$OUT/arm64-vm.js"
cp "$ARM_WEB_DIR/arm64-worker.js" "$OUT/arm64-worker.js"
cp "$ARM_WEB_DIR/coi-serviceworker.js" "$OUT/coi-serviceworker.js"
python3 - "$WASM_BIN" "$OUT/waarm64_core.wasm" <<'EOF'
import sys
data = open(sys.argv[1], 'rb').read()
def read_leb(b, i):
    v = s = 0
    while True:
        c = b[i]; i += 1
        v |= (c & 0x7f) << s
        if not (c & 0x80): return v, i
        s += 7
out = bytearray(data[:8])
i = 8
while i < len(data):
    start = i
    sid = data[i]; i += 1
    slen, i = read_leb(data, i)
    end = i + slen
    keep = True
    if sid == 0:
        nlen, j = read_leb(data, i)
        name = data[j:j + nlen].decode('utf-8', 'replace')
        if name.startswith('.debug_') or name in ('name', 'producers'):
            keep = False
    if keep:
        out.extend(data[start:end])
    i = end
open(sys.argv[2], 'wb').write(out)
EOF
cp "$KERNEL_BIN" "$OUT/kernel.bin"
cp "$BUILD/rootfs/rootfs.img" "$OUT/rootfs.img"
cp "$REPO/assets/logo.svg" "$OUT/logo.svg"
cp "$REPO/assets/logo-48.png" "$OUT/logo-48.png"
cp "$REPO/assets/logo-32.png" "$OUT/logo-32.png"
cp "$REPO/assets/logo-180.png" "$OUT/logo-180.png"
cp "$WEB_DIR/xtermjs/"* "$OUT/xtermjs/"
cp "$ARM_WEB_DIR/LICENSES/waarm64-MIT.txt" "$OUT/LICENSES/waarm64-MIT.txt"
cp "$WEB_DIR/LICENSES/xterm.js-MIT.txt" "$OUT/LICENSES/xterm.js-MIT.txt"
ls -lh "$OUT/waarm64_core.wasm" "$OUT/kernel.bin" "$OUT/rootfs.img"

# --- 6. 構文チェック + Node ヘッドレス起動確認 ---
node --check "$OUT/arm64-vm.js"
node --check "$OUT/arm64-worker.js"
node --check "$OUT/coi-serviceworker.js"
python3 - "$OUT/index.html" <<'EOF'
import re, sys
html = open(sys.argv[1]).read()
m = re.search(r'<script type="module">(.*?)</script>', html, re.S)
open('/tmp/demo-arm64-index-check.mjs', 'w').write(m.group(1))
EOF
node --check /tmp/demo-arm64-index-check.mjs
echo "build-arm64-demo: JS syntax OK"

node "$ARM_WEB_DIR/verify-arm64-demo.mjs" "$OUT" "$EXPECT_HASH"

echo "build-arm64-demo: done. 開き方:"
echo "  cd $WEB_DIR/demo && python3 -m http.server 8000"
echo "  ブラウザで http://localhost:8000/arm64/"

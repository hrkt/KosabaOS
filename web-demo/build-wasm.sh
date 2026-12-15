#!/bin/sh
# build-wasm.sh -- riscv-rust (fork パッチ適用済み) を Wasm 化し、
# JS グルーを生成する。
#
#   sh build-wasm.sh
#
# 出力:
#   .build/pkg-web/    ブラウザ用 (--target web)。demo/pkg へ写される
#   node-test/pkg/     Node 用 (--target nodejs)。verify-demo.js が使う
#
# 必要なもの: rustup + wasm32-unknown-unknown ターゲット +
# wasm-bindgen-cli 0.2.130 (PATH に無ければ cargo install する)。
# riscv-rust 本体は .deps/riscv-rust に clone して
# riscv-rust-fork.patch を当てる (どちらも git 管理外)。
set -eu
cd "$(dirname "$0")"
WEB_DIR=$(pwd)
export PATH="$HOME/.cargo/bin:$PATH"

# パッチの土台にした upstream のコミット。パッチが当たらなく
# なったら、まずここがずれていないか疑うこと
RISCV_RUST_COMMIT=${RISCV_RUST_COMMIT:-8ee69d7}
DEPS="$WEB_DIR/.deps"
SRC="$DEPS/riscv-rust"

if [ ! -d "$SRC/.git" ]; then
    mkdir -p "$DEPS"
    echo "build-wasm: clone riscv-rust"
    git clone -q https://github.com/takahirox/riscv-rust.git "$SRC"
    git -C "$SRC" checkout -q "$RISCV_RUST_COMMIT"
fi
# パッチ適用済みなら reverse チェックが通る。二重適用を避ける
if git -C "$SRC" apply --reverse --check "$WEB_DIR/riscv-rust-fork.patch" 2>/dev/null; then
    echo "build-wasm: fork patch already applied"
else
    echo "build-wasm: apply fork patch"
    git -C "$SRC" apply "$WEB_DIR/riscv-rust-fork.patch"
fi

if ! rustup target list --installed | grep -qx wasm32-unknown-unknown; then
    echo "build-wasm: add wasm32-unknown-unknown target"
    rustup target add wasm32-unknown-unknown
fi

WBG=${WASM_BINDGEN:-}
if [ -z "$WBG" ]; then
    if command -v wasm-bindgen >/dev/null 2>&1; then
        WBG=wasm-bindgen
    else
        echo "build-wasm: install wasm-bindgen-cli 0.2.130"
        cargo install wasm-bindgen-cli --version 0.2.130 --locked
        WBG=wasm-bindgen
    fi
fi

(cd "$SRC" && cargo build --release --target wasm32-unknown-unknown \
    -p riscv_emu_rust_wasm)
WASM="$SRC/target/wasm32-unknown-unknown/release/riscv_emu_rust_wasm.wasm"
mkdir -p "$WEB_DIR/.build/pkg-web" "$WEB_DIR/node-test/pkg"
"$WBG" "$WASM" --out-dir "$WEB_DIR/.build/pkg-web" \
    --target web --no-typescript
"$WBG" "$WASM" --out-dir "$WEB_DIR/node-test/pkg" \
    --target nodejs --no-typescript
echo "build-wasm: done"

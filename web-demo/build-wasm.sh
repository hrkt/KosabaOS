#!/bin/sh
# build-wasm.sh -- riscv-rust (fork パッチ適用済み) を Wasm 化し、
# JS グルーを生成する。
#
#   sh build-wasm.sh           生成する
#   sh build-wasm.sh --check   前提コマンドの確認だけして終わる
#                              (build-demo.sh が冒頭で呼ぶ)
#
# 出力:
#   .build/pkg-web/    ブラウザ用 (--target web)。demo/pkg へ写される
#   node-test/pkg/     Node 用 (--target nodejs)。verify-demo.js が使う
#
# 必要なもの: git、cargo、wasm32-unknown-unknown ターゲット、
# wasm-bindgen-cli 0.2.130 (PATH に無ければ cargo install する)。
# rustup はターゲット追加のためだけに使うので、cargo と
# ターゲットが既にあれば rustup 無しでも進める。
# riscv-rust 本体は .deps/riscv-rust に clone して
# riscv-rust-fork.patch を当てる (どちらも git 管理外)。
set -eu
cd "$(dirname "$0")"
WEB_DIR=$(pwd)
export PATH="$HOME/.cargo/bin:$PATH"

# --- 前提チェック ---
# clone やビルドを始める前に、足りないものを全部挙げて止まる。
# 「rustup: not found」が途中で出て原因が分からない、を避けるため
check_prereqs() {
    missing=""
    if ! command -v git >/dev/null 2>&1; then
        missing="$missing
  - git (riscv-rust の clone に使う)
      例: sudo apt install git / brew install git"
    fi
    if ! command -v cargo >/dev/null 2>&1; then
        missing="$missing
  - cargo (Rust のビルドに使う)
      例: curl --proto '=https' --tlsv1.2 -sSf https://sh.rustup.rs | sh
      (rustup 経由の導入がおすすめ。入れたら新しいシェルで
       rustup target add wasm32-unknown-unknown も実行する)"
    fi
    # wasm32 ターゲットが入っているか。rustup があれば聞き、
    # 無ければ rustc の sysroot を直接見る (distro の cargo でも
    # ターゲットさえ入っていればビルドできるため)
    wasm_target_ok=""
    if command -v rustup >/dev/null 2>&1; then
        if rustup target list --installed 2>/dev/null | \
                grep -qx wasm32-unknown-unknown; then
            wasm_target_ok=1
        fi
    elif command -v rustc >/dev/null 2>&1; then
        sysroot=$(rustc --print sysroot 2>/dev/null || true)
        if [ -n "$sysroot" ] && \
           [ -d "$sysroot/lib/rustlib/wasm32-unknown-unknown" ]; then
            wasm_target_ok=1
        fi
    fi
    if [ -z "$wasm_target_ok" ]; then
        if command -v rustup >/dev/null 2>&1; then
            # rustup があるなら後段で自動追加できるので止めない
            :
        elif command -v cargo >/dev/null 2>&1; then
            missing="$missing
  - wasm32-unknown-unknown ターゲット (cargo はあるが rustup が無く、自動追加できない)
      例: rustup を入れて rustup target add wasm32-unknown-unknown
      (rustup の入れ方は上の cargo の項を参照)"
        fi
        # cargo 自体が無い場合は上の cargo の項で足りる
    fi
    if [ -n "$missing" ]; then
        echo "build-wasm: 前提コマンドが足りません:$missing" >&2
        echo "build-wasm: 揃えてからもう一度実行してください (詳細は README.md の「単体でデモする手順」)" >&2
        return 1
    fi
    if ! command -v wasm-bindgen >/dev/null 2>&1 && \
       [ -z "${WASM_BINDGEN:-}" ]; then
        echo "build-wasm: wasm-bindgen が無いので cargo install します (初回だけ、少し時間がかかります)" >&2
    fi
}

check_prereqs
if [ "${1:-}" = "--check" ]; then
    echo "build-wasm: 前提 OK"
    exit 0
fi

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

# ターゲット追加は rustup があるときだけ。無い場合は前提チェックで
# 入っていることを確認済み
if command -v rustup >/dev/null 2>&1 && \
   ! rustup target list --installed | grep -qx wasm32-unknown-unknown; then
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

# cargo の target は clone の外に置く。Actions のキャッシュが
# target だけを復元すると、clone 先が空でなくなって
# git clone が失敗し、Pages が古いまま更新されなくなるため
export CARGO_TARGET_DIR="$WEB_DIR/.build/cargo-target"
(cd "$SRC" && cargo build --release --target wasm32-unknown-unknown \
    -p riscv_emu_rust_wasm)
WASM="$CARGO_TARGET_DIR/wasm32-unknown-unknown/release/riscv_emu_rust_wasm.wasm"
mkdir -p "$WEB_DIR/.build/pkg-web" "$WEB_DIR/node-test/pkg"
"$WBG" "$WASM" --out-dir "$WEB_DIR/.build/pkg-web" \
    --target web --no-typescript
"$WBG" "$WASM" --out-dir "$WEB_DIR/node-test/pkg" \
    --target nodejs --no-typescript
echo "build-wasm: done"

#!/bin/sh
# build-iwac-materials.sh -- IwaC 素材を rootfs 用に用意する
#
# Web デモ (web-demo/build-demo.sh) と Docker 版
# (docker/Dockerfile) の両方から呼ばれる共通手順。
# 最新 IwaC をビルドして、rootfs マニフェストの
# optional:iwac 組の成果物を iwac-materials/ 配下へ置く:
#
#   iwac-materials/iwac.elf   KosabaOS 上で動く iwac 本体
#   iwac-materials/wc.elf     OpenBSD wc の移植 (userland/ports/wc/wc.c)
#   iwac-materials/cat.elf    OpenBSD cat の移植
#   iwac-materials/head.elf   OpenBSD head の移植
#   iwac-materials/tail.elf   OpenBSD tail の移植
#   iwac-materials/ls.elf     OpenBSD ls の移植
#   iwac-materials/echo.elf   OpenBSD echo の移植 (ほか tee/tr/
#                             cut/uniq/true/false)
#   iwac-materials/fgrep.elf  固定文字列検索 (自前実装)
#   iwac-materials/od.elf     OpenBSD od (hexdump) の移植
#   iwac-materials/kod.elf    バイト列ダンプ (自前実装)
#   iwac-materials/kill.elf   OpenBSD kill の移植
#   iwac-materials/ktime.elf  実時間を測る自前実装
#                             (time の別名も同じ実体を置く)
#   iwac-materials/cp.elf     OpenBSD cp の移植 (ほか mv/rm/
#                             mkdir/rmdir)
#   iwac-materials/chmod.elf  OpenBSD chmod の移植 (ほか
#                             basename/dirname/yes/pwd)
#   iwac-materials/gunzip.elf gzip 圧縮・伸長 (自前実装、核は
#                             libc/deflate.c。gzip/zcat も同じ実体)
#   iwac-materials/diff.elf   差分表示 (自前実装、核は
#                             libc/diffseq.c)
#   iwac-materials/patch.elf  パッチ適用 (自前実装、核は
#                             libc/patchcore.c)
#   iwac-materials/tar.elf    tar アーカイブ (自前実装、核は
#                             libc/tarcore.c。gzip 核と直接つなぐ)
#   iwac-materials/dc.elf     多倍長電卓 (自前実装、核は
#                             libc/bignum.c と libc/decnum.c)
#   iwac-materials/bc.elf     多倍長電卓の言語 (自前実装、核は
#                             dc と同じ。-l ライブラリ正本は
#                             iwac-materials/bc.library)
#   iwac-materials/env.elf    環境の表示と変更つき起動
#                             (自前実装、核は libc/env.c。
#                             printenv も同じ実体)
#   iwac-materials/libc/...   libc のヘッダとソース一式
#   iwac-materials/examples/  hello 系のサンプル
#   iwac-materials/userland/  BSD ツール (ports/) と自前実装 (own/) の元ソース
#   iwac-materials/NOTICE.md  出所・版・ライセンス表記
#
# IwaC の取得と固定:
#   既定は公開リポジトリ https://github.com/hrkt/IwaC.git を
#   IWAC_REV (下の固定コミット) で取得する。KosabaOS
#   リポジトリへ IwaC のソースやバイナリはコミットしない
#   (fnv / ikesu 等の素材と同じ流儀)。最新へ追随するときは
#   IWAC_REV を新しいコミットへ書き換える。
#   手元に IwaC がある場合は IWAC_DIR で指せる。その場合は
#   その作業木をそのまま使う (版は NOTICE に記録する)。
#
# iwac 本体は kosaba/build-kosaba.sh の形 (アリーナ既定
# 約1.9MB、std プリセット) で組む。virt のデータ領域
# 4MB 向けで、K210 の 1MB には収まらないため、マニフェスト
# 側でも対象は virt のみ。BSD ツールはホスト版 iwac で
# 各ソース冒頭のビルド例どおりに訳す。
set -eu
SCRIPT_DIR=$(CDPATH= cd -- "$(dirname "$0")" && pwd)
REPO=$(CDPATH= cd -- "$SCRIPT_DIR/../.." && pwd)
ARCH=${ARCH:-riscv64}
case "$ARCH" in
    riscv64) IWAC_ARCH_FLAG="" ;;
    arm64)   IWAC_ARCH_FLAG="--arch arm64" ;;
    *)
        echo "iwac-materials: unknown ARCH=$ARCH (riscv64 / arm64)" >&2
        exit 1
        ;;
esac
BUILD_DIR="$REPO/build/$ARCH"
mkdir -p "$BUILD_DIR"

IWAC_REPO=${IWAC_REPO:-https://github.com/hrkt/IwaC.git}
IWAC_REV=${IWAC_REV:-061b9cad82a1ad1b056900acd862e10b3454e03a}
OUT="$BUILD_DIR/iwac-materials"

# --- IwaC の作業木を用意する ---
if [ -n "${IWAC_DIR:-}" ]; then
    SRC=$IWAC_DIR
elif [ -d "$REPO/../../iwac/iwac/src" ]; then
    # 手元の並び (~/workspace/iwac/iwac) があればそれを使う
    SRC=$(cd "$REPO/../../iwac/iwac" && pwd)
else
    SRC="$BUILD_DIR/.iwac-src"
    if [ ! -d "$SRC/.git" ]; then
        echo "iwac-materials: clone $IWAC_REPO"
        git clone -q "$IWAC_REPO" "$SRC"
    fi
    git -C "$SRC" fetch -q origin "$IWAC_REV" 2>/dev/null || \
        git -C "$SRC" fetch -q origin
    git -C "$SRC" checkout -q "$IWAC_REV"
fi
REV=$(git -C "$SRC" rev-parse HEAD 2>/dev/null || echo unknown)
echo "iwac-materials: IwaC $REV ($SRC)"

# --- ホスト版 iwac をビルドする (BSD ツールの翻訳用) ---
(cd "$SRC" && ./build.sh >/dev/null)
IWAC="$SRC/iwac"

# --- KosabaOS 上で動く iwac 本体 ---
# build-kosaba.sh は CC の選び方を内蔵している。ここでは
# 呼び出し側の CROSS_COMPILE があればそれを渡す
if [ -n "${CROSS_COMPILE:-}" ]; then
    (cd "$SRC" && ARCH="$ARCH" CC="${CROSS_COMPILE}gcc" sh kosaba/build-kosaba.sh >/dev/null)
else
    (cd "$SRC" && ARCH="$ARCH" sh kosaba/build-kosaba.sh >/dev/null)
fi

rm -rf "$OUT"
mkdir -p "$OUT/libc/sys" "$OUT/libc/machine" "$OUT/examples" \
    "$OUT/userland/ports/wc" "$OUT/userland/ports/cat" \
    "$OUT/userland/ports/head" "$OUT/userland/ports/tail" \
    "$OUT/userland/ports/ls" "$OUT/userland/ports/echo" \
    "$OUT/userland/ports/tee" "$OUT/userland/ports/tr" \
    "$OUT/userland/ports/cut" "$OUT/userland/ports/uniq" \
    "$OUT/userland/ports/true" "$OUT/userland/ports/false" \
    "$OUT/userland/ports/od" "$OUT/userland/ports/kill" \
    "$OUT/userland/ports/cp" "$OUT/userland/ports/mv" \
    "$OUT/userland/ports/rm" "$OUT/userland/ports/mkdir" \
    "$OUT/userland/ports/rmdir" "$OUT/userland/ports/chmod" \
    "$OUT/userland/ports/basename" "$OUT/userland/ports/dirname" \
    "$OUT/userland/ports/yes" "$OUT/userland/ports/pwd" \
    "$OUT/userland/own/fgrep" "$OUT/userland/own/kod" \
    "$OUT/userland/own/ktime" "$OUT/userland/own/gunzip" \
    "$OUT/userland/own/diff" "$OUT/userland/own/patch" \
    "$OUT/userland/own/tar" "$OUT/userland/own/dc" \
    "$OUT/userland/own/bc" "$OUT/userland/own/env" \
    "$OUT/licenses" "$OUT/man"
cp "$SRC/kosaba/iwac.elf" "$OUT/iwac.elf"

# --- BSD ツール (OpenBSD 移植) ---
# レシピは各ソース冒頭のビルド例と IwaC test.sh の
# KosabaOS 向け ELF 生成に合わせる
LIBC_COMMON="libc/stdio.c libc/fmt_float.c libc/string.c libc/stdlib.c libc/ctype.c libc/errno.c libc/err.c libc/getopt.c libc/locale.c libc/stat.c libc/fmt_scaled.c libc/malloc.c libc/kosaba_io.c"
(cd "$SRC" && "$IWAC" $IWAC_ARCH_FLAG -I libc userland/ports/wc/wc.c $LIBC_COMMON libc/wchar.c libc/getline.c \
    > "$OUT/wc.elf")
(cd "$SRC" && "$IWAC" $IWAC_ARCH_FLAG -I libc userland/ports/cat/cat.c $LIBC_COMMON \
    > "$OUT/cat.elf")
(cd "$SRC" && "$IWAC" $IWAC_ARCH_FLAG -I libc userland/ports/head/head.c \
    libc/stdio.c libc/fmt_float.c libc/string.c libc/stdlib.c \
    libc/ctype.c libc/errno.c libc/err.c libc/getopt.c \
    libc/locale.c libc/stat.c libc/malloc.c \
    libc/kosaba_io.c \
    > "$OUT/head.elf")
(cd "$SRC" && "$IWAC" $IWAC_ARCH_FLAG -I libc userland/ports/tail/tail.c \
    userland/ports/tail/forward.c userland/ports/tail/reverse.c \
    userland/ports/tail/read.c userland/ports/tail/misc.c \
    $LIBC_COMMON > "$OUT/tail.elf")
# ls は userland/ports/ls/README.md のレシピどおり
(cd "$SRC" && "$IWAC" $IWAC_ARCH_FLAG --caps big -I libc -I userland/ports/ls \
    userland/ports/ls/ls.c userland/ports/ls/print.c \
    userland/ports/ls/cmp.c userland/ports/ls/util.c \
    $LIBC_COMMON libc/env.c libc/dirent.c libc/fts.c \
    libc/util.c libc/time.c > "$OUT/ls.elf")
# 小物 (echo/tee/tr/cut/uniq/true/false) は各 README の
# レシピどおり。libc の顔ぶれは共通で getline を含む
LIBC_KOMONO="libc/stdio.c libc/fmt_float.c libc/string.c libc/stdlib.c libc/ctype.c libc/errno.c libc/err.c libc/getopt.c libc/stat.c libc/malloc.c libc/getline.c libc/kosaba_io.c"
for tool in echo tee cut uniq true false; do
    # tee は SIGINT を無視するため signal.c が要る
    # (libc 0.5.0 で signal が本物になった)
    extra=""
    if [ "$tool" = "tee" ]; then extra="libc/signal.c"; fi
    # cut / uniq は mblen / mbtowc を使う
    if [ "$tool" = "cut" ] || [ "$tool" = "uniq" ]; then extra="libc/locale.c libc/wchar.c"; fi
    (cd "$SRC" && "$IWAC" $IWAC_ARCH_FLAG -I libc -I "userland/ports/$tool" \
        "userland/ports/$tool/$tool.c" $extra $LIBC_KOMONO > "$OUT/$tool.elf")
done
(cd "$SRC" && "$IWAC" $IWAC_ARCH_FLAG -I libc -I userland/ports/tr \
    userland/ports/tr/tr.c userland/ports/tr/str.c \
    $LIBC_KOMONO > "$OUT/tr.elf")
# fgrep は自前実装 (userland/own/fgrep/README.md のレシピどおり)
(cd "$SRC" && "$IWAC" $IWAC_ARCH_FLAG -I libc userland/own/fgrep/fgrep.c \
    $LIBC_KOMONO > "$OUT/fgrep.elf")
# od は OpenBSD hexdump 一式の移植。argv[0] が od で終わる
# 名前で起動すると od の書式になるので、配置名は od。
# レシピは userland/ports/od/README.md の形
(cd "$SRC" && "$IWAC" $IWAC_ARCH_FLAG -I libc -I userland/ports/od \
    userland/ports/od/hexdump.c userland/ports/od/conv.c \
    userland/ports/od/display.c userland/ports/od/hexsyntax.c \
    userland/ports/od/odsyntax.c userland/ports/od/parse.c \
    libc/strdup.c $LIBC_KOMONO > "$OUT/od.elf")
# kod は自前実装のバイト列ダンプ (od の自作版)
(cd "$SRC" && "$IWAC" $IWAC_ARCH_FLAG -I libc userland/own/kod/kod.c \
    $LIBC_KOMONO > "$OUT/kod.elf")
# kill は OpenBSD bin/kill の移植。対象は PID で、
# 素の kill はこの外部版が解決される (Nish 内蔵は nikill)。
# レシピは userland/ports/kill/README.md の形 (signal.c を含む)
(cd "$SRC" && "$IWAC" $IWAC_ARCH_FLAG -I libc -I userland/ports/kill \
    userland/ports/kill/kill.c \
    libc/stdio.c libc/fmt_float.c libc/string.c libc/stdlib.c \
    libc/ctype.c libc/errno.c libc/err.c \
    libc/getopt.c libc/stat.c \
    libc/malloc.c libc/signal.c \
    libc/kosaba_io.c > "$OUT/kill.elf")
# ktime は自前実装の time 相当。time の別名は生成時に
# 同じ実体をもう1つ置く (symlink が無い間の段0)。
# レシピは userland/own/ktime/README.md の形 (time.c を含む)
(cd "$SRC" && "$IWAC" $IWAC_ARCH_FLAG -I libc userland/own/ktime/ktime.c \
    libc/stdio.c libc/fmt_float.c libc/string.c \
    libc/stdlib.c libc/ctype.c libc/errno.c \
    libc/err.c libc/env.c libc/getopt.c \
    libc/stat.c libc/malloc.c libc/time.c \
    libc/kosaba_io.c > "$OUT/ktime.elf")
# cp/mv/rm/mkdir/rmdir は OpenBSD bin/ の移植。素の名前は
# この外部版が解決される (Nish 内蔵は nirm/nimkdir/nirmdir)。
# レシピは各 README の形 (libc/file.c を含む)。rename は
# libc 側でコピー+unlink、ディレクトリは EXDEV 経由で
# mv 内蔵の cp+rm 経路へ落ちる割り切り (libc 0.7.0)
LIBC_FILE="libc/stdio.c libc/fmt_float.c libc/string.c libc/stdlib.c libc/ctype.c libc/errno.c libc/err.c libc/getopt.c libc/stat.c libc/malloc.c libc/file.c libc/kosaba_io.c"
(cd "$SRC" && "$IWAC" $IWAC_ARCH_FLAG -I libc -I userland/ports/cp \
    userland/ports/cp/cp.c userland/ports/cp/utils.c \
    $LIBC_FILE libc/dirent.c libc/fts.c > "$OUT/cp.elf")
# mv は libc 0.19.0 の追加 (strtoul 等) で関数の
# 署名表 (128) を超えるようになったため --caps big
# が要る (実測)
(cd "$SRC" && "$IWAC" $IWAC_ARCH_FLAG --caps big -I libc -I userland/ports/mv \
    userland/ports/mv/mv.c userland/ports/mv/cp.c \
    userland/ports/mv/rm.c \
    $LIBC_FILE libc/dirent.c libc/fts.c libc/util.c \
    > "$OUT/mv.elf")
# rm も libc 0.21.0 の追加 (fcntl 等) で関数の
# 署名表 (128) を超えるようになったため
# --caps big が要る (実測、mv と同じ)
(cd "$SRC" && "$IWAC" $IWAC_ARCH_FLAG --caps big -I libc -I userland/ports/rm \
    userland/ports/rm/rm.c \
    $LIBC_FILE libc/dirent.c libc/fts.c libc/util.c \
    > "$OUT/rm.elf")
(cd "$SRC" && "$IWAC" $IWAC_ARCH_FLAG -I libc -I userland/ports/mkdir \
    userland/ports/mkdir/mkdir.c $LIBC_FILE > "$OUT/mkdir.elf")
(cd "$SRC" && "$IWAC" $IWAC_ARCH_FLAG -I libc -I userland/ports/rmdir \
    userland/ports/rmdir/rmdir.c $LIBC_FILE > "$OUT/rmdir.elf")
# chmod と小物の束 (basename/dirname/yes/pwd) は OpenBSD
# bin/chmod・usr.bin/basename ほかの移植。chmod は実行
# ビットを立てる手段として入れた (Nish 組み込みは
# nichmod / nipwd へ改名し、素の名前はこの外部版が
# 解決される。cp 束の nirm 等と同じ約束)。
# レシピは各 README の形。不足分は libc 0.19.0 で
# 足した (libgen.h と basename/dirname、strtoul、
# getcwd(NULL, 0)、fchownat、uid_from_user /
# gid_from_group、strtofflags 等)。chmod に locale.c を
# 入れると関数の署名表を超えるのでこの束では入れない
(cd "$SRC" && "$IWAC" $IWAC_ARCH_FLAG -I libc -I userland/ports/chmod \
    userland/ports/chmod/chmod.c \
    libc/stdio.c libc/fmt_float.c libc/string.c \
    libc/stdlib.c libc/ctype.c libc/errno.c \
    libc/err.c libc/getopt.c libc/stat.c \
    libc/malloc.c libc/file.c libc/dirent.c \
    libc/fts.c libc/util.c libc/pwcache.c \
    libc/kosaba_io.c > "$OUT/chmod.elf")
for tool in basename dirname; do
    (cd "$SRC" && "$IWAC" $IWAC_ARCH_FLAG -I libc -I "userland/ports/$tool" \
        "userland/ports/$tool/$tool.c" \
        libc/stdio.c libc/fmt_float.c libc/string.c \
        libc/stdlib.c libc/ctype.c libc/errno.c \
        libc/err.c libc/getopt.c libc/stat.c \
        libc/malloc.c libc/libgen.c libc/kosaba_io.c \
        > "$OUT/$tool.elf")
done
(cd "$SRC" && "$IWAC" $IWAC_ARCH_FLAG -I libc -I userland/ports/yes \
    userland/ports/yes/yes.c \
    libc/stdio.c libc/fmt_float.c libc/string.c \
    libc/stdlib.c libc/ctype.c libc/errno.c \
    libc/err.c libc/getopt.c libc/stat.c \
    libc/malloc.c libc/kosaba_io.c > "$OUT/yes.elf")
(cd "$SRC" && "$IWAC" $IWAC_ARCH_FLAG -I libc -I userland/ports/pwd \
    userland/ports/pwd/pwd.c \
    libc/stdio.c libc/fmt_float.c libc/string.c \
    libc/stdlib.c libc/ctype.c libc/errno.c \
    libc/err.c libc/getopt.c libc/stat.c \
    libc/malloc.c libc/file.c libc/env.c \
    libc/kosaba_io.c > "$OUT/pwd.elf")
# gzip / gunzip / zcat は自前実装。主成果物は
# libc の核 (deflate.c) で、コマンドは副産物
# として薄い。gzip / zcat は生成時に同じ実体を
# 置く。レシピは userland/own/gunzip/README.md
# の形 (--caps big は翻訳単位のノード数上限の
# ため。実測)
(cd "$SRC" && "$IWAC" $IWAC_ARCH_FLAG --caps big -I libc userland/own/gunzip/gunzip.c \
    libc/deflate.c $LIBC_FILE > "$OUT/gunzip.elf")
# diff は自前実装。主成果物は libc の核
# (diffseq.c、Myers の線形空間版) で、コマンドは
# 副産物として薄い。レシピは
# userland/own/diff/README.md の形
(cd "$SRC" && "$IWAC" $IWAC_ARCH_FLAG --caps big -I libc userland/own/diff/diff.c \
    libc/diffseq.c $LIBC_FILE > "$OUT/diff.elf")
# patch は自前実装。主成果物は libc の核
# (patchcore.c、解析と適用の2段) で、コマンドは
# 副産物として薄い。レシピは
# userland/own/patch/README.md の形
(cd "$SRC" && "$IWAC" $IWAC_ARCH_FLAG --caps big -I libc userland/own/patch/patch.c \
    libc/patchcore.c $LIBC_FILE > "$OUT/patch.elf")
# tar は自前実装。主成果物は libc の核
# (tarcore.c、tar 形式の読み書き) で、コマンドは
# 副産物として薄い。gzip 連携は外部プロセス+
# パイプではなく、tar 核と gzip 核 (deflate.c) を
# ライブラリの中で直接つなぐ BSD 系の形。レシピは
# userland/own/tar/README.md の形 (libc の並びは
# 構造体メンバ合計上限のため必要なものだけに絞る。
# err/getopt/locale/stat 等を足すと上限を超える)
(cd "$SRC" && "$IWAC" $IWAC_ARCH_FLAG --caps big -I libc userland/own/tar/tar.c \
    libc/tarcore.c libc/deflate.c \
    libc/stdio.c libc/fmt_float.c libc/string.c \
    libc/stdlib.c libc/ctype.c libc/malloc.c \
    libc/file.c libc/kosaba_io.c libc/dirent.c \
    > "$OUT/tar.elf")
# dc は自前実装。主成果物は libc の核
# (bignum.c の多倍長整数と decnum.c の10進小数層) で、
# コマンドは副産物として薄い。レシピは
# userland/own/dc/README.md の形 (libc の並びは
# 構造体メンバ合計上限のため必要なものだけに絞る)
(cd "$SRC" && "$IWAC" $IWAC_ARCH_FLAG --caps big -I libc userland/own/dc/dc.c \
    libc/bignum.c libc/decnum.c \
    libc/stdio.c libc/fmt_float.c \
    libc/string.c libc/stdlib.c libc/ctype.c \
    libc/malloc.c libc/file.c libc/kosaba_io.c \
    > "$OUT/dc.elf")
# bc も自前実装。段1で、dc と同じ10進小数層
# (bignum.c / decnum.c) の利用者として足した。
# -l 数学ライブラリ (s/c/a/l/e) は bc 言語で書いた
# bc.library が正本で、コマンドは同じ本文を埋め込んで
# 読むためファイル無しでも -l が使える。同梱では
# 正本として読めるよう /usr/share/bc.library へも置く。
# レシピは userland/own/bc/README.md の形 (dc と同じ
# libc の並び)
(cd "$SRC" && "$IWAC" $IWAC_ARCH_FLAG --caps big -I libc userland/own/bc/bc.c \
    libc/bignum.c libc/decnum.c \
    libc/stdio.c libc/fmt_float.c \
    libc/string.c libc/stdlib.c libc/ctype.c \
    libc/malloc.c libc/file.c libc/kosaba_io.c \
    > "$OUT/bc.elf")
cp "$SRC/userland/own/bc/bc.library" "$OUT/bc.library"
# env / printenv は自前実装。主成果物は libc の
# environ 一族 (env.c) で、コマンドは副産物として
# 薄い。printenv は生成時に同じ実体を置く。
# レシピは userland/own/env/README.md の形
(cd "$SRC" && "$IWAC" $IWAC_ARCH_FLAG -I libc userland/own/env/env.c \
    libc/env.c libc/stdio.c libc/fmt_float.c \
    libc/string.c libc/stdlib.c libc/ctype.c \
    libc/errno.c libc/err.c libc/getopt.c \
    libc/locale.c libc/stat.c libc/malloc.c \
    libc/kosaba_io.c > "$OUT/env.elf")
echo "iwac-materials: wc/cat/head/tail/ls/echo/tee/tr/cut/uniq/true/false/fgrep/od/kod/kill/ktime/cp/mv/rm/mkdir/rmdir/chmod/basename/dirname/yes/pwd/gzip/gunzip/diff/patch/tar/dc/bc/env/printenv built"

# --- libc とサンプルソース ---
# KosabaOS 上で iwac を使ってコンパイルするのに要る一式。
# 例: iwac --out hello.elf -I /usr/include hello.c \
#       /usr/lib/stdio.c /usr/lib/fmt_float.c \
#       /usr/lib/string.c /usr/lib/malloc.c \
#       /usr/lib/kosaba_io.c
cp "$SRC"/libc/*.c "$SRC"/libc/*.h "$OUT/libc/"
cp "$SRC"/libc/sys/*.h "$OUT/libc/sys/"
cp "$SRC"/libc/machine/*.h "$OUT/libc/machine/"
cp "$SRC/examples/hello-libc.c" "$SRC/examples/hello-kosaba.c" \
   "$OUT/examples/"
for tool in wc cat head; do
    cp "$SRC/userland/ports/$tool/$tool.c" \
       "$SRC/userland/ports/$tool/README.md" \
       "$OUT/userland/ports/$tool/"
done
cp "$SRC"/userland/ports/tail/*.c "$SRC"/userland/ports/tail/*.h \
   "$SRC/userland/ports/tail/README.md" "$OUT/userland/ports/tail/"
cp "$SRC"/userland/ports/ls/*.c "$SRC"/userland/ports/ls/*.h \
   "$SRC/userland/ports/ls/README.md" "$OUT/userland/ports/ls/"
for tool in echo tee tr cut uniq true false; do
    cp "$SRC/userland/ports/$tool"/*.c "$SRC/userland/ports/$tool/README.md" \
       "$OUT/userland/ports/$tool/"
done
cp "$SRC/userland/ports/tr/extern.h" "$OUT/userland/ports/tr/"
cp "$SRC/userland/own/fgrep/fgrep.c" "$SRC/userland/own/fgrep/README.md" \
   "$OUT/userland/own/fgrep/"
cp "$SRC"/userland/ports/od/*.c "$SRC"/userland/ports/od/*.h \
   "$SRC/userland/ports/od/README.md" "$OUT/userland/ports/od/"
cp "$SRC/userland/own/kod/kod.c" "$SRC/userland/own/kod/README.md" \
   "$OUT/userland/own/kod/"
cp "$SRC/userland/ports/kill/kill.c" "$SRC/userland/ports/kill/README.md" \
   "$OUT/userland/ports/kill/"
cp "$SRC/userland/own/ktime/ktime.c" "$SRC/userland/own/ktime/README.md" \
   "$OUT/userland/own/ktime/"
cp "$SRC/userland/own/gunzip/gunzip.c" \
   "$SRC/userland/own/gunzip/README.md" \
   "$OUT/userland/own/gunzip/"
cp "$SRC/userland/own/diff/diff.c" \
   "$SRC/userland/own/diff/README.md" \
   "$OUT/userland/own/diff/"
cp "$SRC/userland/own/patch/patch.c" \
   "$SRC/userland/own/patch/README.md" \
   "$OUT/userland/own/patch/"
cp "$SRC/userland/own/tar/tar.c" \
   "$SRC/userland/own/tar/README.md" \
   "$OUT/userland/own/tar/"
cp "$SRC/userland/own/dc/dc.c" \
   "$SRC/userland/own/dc/README.md" \
   "$OUT/userland/own/dc/"
cp "$SRC/userland/own/bc/bc.c" \
   "$SRC/userland/own/bc/bc.library" \
   "$SRC/userland/own/bc/README.md" \
   "$OUT/userland/own/bc/"
cp "$SRC/userland/own/env/env.c" \
   "$SRC/userland/own/env/README.md" \
   "$OUT/userland/own/env/"
cp "$SRC"/userland/ports/cp/*.c "$SRC"/userland/ports/cp/*.h \
   "$SRC/userland/ports/cp/README.md" "$OUT/userland/ports/cp/"
cp "$SRC"/userland/ports/mv/*.c \
   "$SRC/userland/ports/mv/README.md" "$OUT/userland/ports/mv/"
for tool in rm mkdir rmdir chmod basename dirname yes pwd; do
    cp "$SRC/userland/ports/$tool/$tool.c" \
       "$SRC/userland/ports/$tool/README.md" \
       "$OUT/userland/ports/$tool/"
done
cp "$SRC/man/ls.md" "$SRC/man/echo.md" "$SRC/man/tee.md" \
   "$SRC/man/tr.md" "$SRC/man/cut.md" "$SRC/man/uniq.md" \
   "$SRC/man/true.md" "$SRC/man/false.md" "$SRC/man/fgrep.md" \
   "$SRC/man/od.md" "$SRC/man/kod.md" "$SRC/man/kill.md" \
   "$SRC/man/ktime.md" "$SRC/man/cp.md" "$SRC/man/mv.md" \
   "$SRC/man/rm.md" "$SRC/man/mkdir.md" "$SRC/man/rmdir.md" \
   "$SRC/man/fileops.md" "$SRC/man/deflate.md" \
   "$SRC/man/gzip.md" "$SRC/man/gunzip.md" \
   "$SRC/man/zcat.md" "$SRC/man/diffseq.md" \
   "$SRC/man/diff.md" "$SRC/man/patchcore.md" \
   "$SRC/man/patch.md" "$SRC/man/tarcore.md" \
   "$SRC/man/tar.md" "$SRC/man/bignum.md" \
   "$SRC/man/decnum.md" "$SRC/man/dc.md" \
   "$SRC/man/bc.md" "$SRC/man/wc.md" \
   "$SRC/man/cat.md" "$SRC/man/head.md" \
   "$SRC/man/setlocale.md" "$SRC/man/mbrtowc.md" \
   "$SRC/man/iswspace.md" "$SRC/man/getenv.md" \
   "$SRC/man/env.md" "$SRC/man/iwac.md" \
   "$SRC/man/readv.md" "$SRC/man/chmod.md" \
   "$SRC/man/basename.md" "$SRC/man/dirname.md" \
   "$SRC/man/yes.md" "$SRC/man/pwd.md" \
   "$SRC/man/queue.md" \
   "$SRC/man/abort.md" "$SRC/man/endian.md" \
   "$SRC/man/fcntl.md" "$SRC/man/open.md" \
   "$SRC/man/sigprocmask.md" "$SRC/man/mkstemp.md" \
   "$SRC/man/flock.md" \
   "$OUT/man/"
# man time は別名側の参照ページ。実体は ktime と同じ
cat > "$OUT/man/time.md" <<'TIMEMANEOF'
# time(1)

## 名前

time - コマンドの実時間を測る (ktime の別名)

## 書式

```
time [-p] command [args ...]
```

## 説明

/usr/bin/time は ktime と同じ実体を生成時に
複製した別名です。使い方は man ktime を
参照してください。ユーザー時間とシステム
時間は OS に計測が無いので常に 0.00 です。
TIMEMANEOF

# --- BSD ツールのライセンス文 ---
# バイナリ配布時の条件 (著作権表示とライセンス条件の
# 再現) を満たすため、各ソース冒頭の表示をそのまま
# 抜き出して /usr/share/licenses/ 配下へ置く
python3 - "$SRC" "$OUT/licenses" <<'PYEOF'
import os, re, sys
src, out = sys.argv[1], sys.argv[2]
tools = {
    'wc':   [('OpenBSD usr.bin/wc', ['userland/ports/wc/wc.c'])],
    'cat':  [('OpenBSD bin/cat', ['userland/ports/cat/cat.c'])],
    'head': [('OpenBSD usr.bin/head', ['userland/ports/head/head.c'])],
    'tail': [('OpenBSD usr.bin/tail',
              ['userland/ports/tail/tail.c', 'userland/ports/tail/forward.c',
               'userland/ports/tail/reverse.c', 'userland/ports/tail/read.c',
               'userland/ports/tail/misc.c', 'userland/ports/tail/extern.h'])],
    'ls':   [('OpenBSD bin/ls',
              ['userland/ports/ls/ls.c', 'userland/ports/ls/print.c',
               'userland/ports/ls/cmp.c', 'userland/ports/ls/util.c',
               'userland/ports/ls/ls.h', 'userland/ports/ls/extern.h'])],
    'echo': [('OpenBSD bin/echo', ['userland/ports/echo/echo.c'])],
    'tee':  [('OpenBSD usr.bin/tee', ['userland/ports/tee/tee.c'])],
    'tr':   [('OpenBSD usr.bin/tr',
              ['userland/ports/tr/tr.c', 'userland/ports/tr/str.c',
               'userland/ports/tr/extern.h'])],
    'cut':  [('OpenBSD usr.bin/cut', ['userland/ports/cut/cut.c'])],
    'uniq': [('OpenBSD usr.bin/uniq', ['userland/ports/uniq/uniq.c'])],
    'true': [('OpenBSD usr.bin/true', ['userland/ports/true/true.c'])],
    'false': [('OpenBSD usr.bin/false',
               ['userland/ports/false/false.c'])],
    'kill': [('OpenBSD bin/kill', ['userland/ports/kill/kill.c'])],
    'cp':   [('OpenBSD bin/cp',
              ['userland/ports/cp/cp.c', 'userland/ports/cp/utils.c',
               'userland/ports/cp/extern.h'])],
    'mv':   [('OpenBSD bin/mv',
              ['userland/ports/mv/mv.c', 'userland/ports/mv/cp.c',
               'userland/ports/mv/rm.c'])],
    'rm':   [('OpenBSD bin/rm', ['userland/ports/rm/rm.c'])],
    'mkdir': [('OpenBSD bin/mkdir', ['userland/ports/mkdir/mkdir.c'])],
    'rmdir': [('OpenBSD bin/rmdir', ['userland/ports/rmdir/rmdir.c'])],
    'chmod': [('OpenBSD bin/chmod', ['userland/ports/chmod/chmod.c'])],
    'basename': [('OpenBSD usr.bin/basename',
                  ['userland/ports/basename/basename.c'])],
    'dirname': [('OpenBSD usr.bin/dirname',
                 ['userland/ports/dirname/dirname.c'])],
    'yes': [('OpenBSD usr.bin/yes', ['userland/ports/yes/yes.c'])],
    'pwd': [('OpenBSD bin/pwd', ['userland/ports/pwd/pwd.c'])],
    'od':   [('OpenBSD usr.bin/hexdump',
              ['userland/ports/od/hexdump.c', 'userland/ports/od/conv.c',
               'userland/ports/od/display.c', 'userland/ports/od/hexsyntax.c',
               'userland/ports/od/odsyntax.c', 'userland/ports/od/parse.c',
               'userland/ports/od/hexdump.h'])],
}
for name, groups in tools.items():
    parts = []
    for origin, files in groups:
        parts.append('%s (%s)\n' % (name, origin))
        for rel in files:
            text = open(os.path.join(src, rel),
                        encoding='utf-8', errors='replace').read()
            # Copyright を含む最初のブロックコメントを抜く
            m = None
            for cand in re.finditer(r'/\*.*?\*/', text, re.S):
                if ('Copyright' in cand.group(0)
                        or 'Public domain' in cand.group(0)):
                    m = cand
                    break
            if m is None:
                sys.exit('license not found in ' + rel)
            block = m.group(0)
            # コメント記号を外して素の文にする
            lines = []
            for line in block.splitlines():
                line = re.sub(r'^\s*/\*[- ]?', '', line)
                line = re.sub(r'^\s*\* ?', '', line)
                line = re.sub(r'\*/\s*$', '', line)
                lines.append(line.rstrip())
            parts.append('\n[%s]\n%s\n' % (rel, '\n'.join(lines).strip()))
    with open(os.path.join(out, name + '.txt'), 'w',
              encoding='utf-8') as f:
        f.write('\n'.join(parts))
print('iwac-materials: licenses written')
PYEOF

# fgrep は自前実装なので、ライセンス文はその旨を書く
cat > "$OUT/licenses/fgrep.txt" <<'FGREPEOF'
fgrep (fixed-string search)

fgrep は IwaC リポジトリ (https://github.com/hrkt/IwaC) の
userland/own/fgrep/fgrep.c として書かれた自前実装です。
POSIX の fgrep の範囲を目安にしていますが、既存の
実装のコードは使っていません。
FGREPEOF

# kod も自前実装なので、ライセンス文はその旨を書く
cat > "$OUT/licenses/kod.txt" <<'KODEOF'
kod (byte dump)

kod は IwaC リポジトリ (https://github.com/hrkt/IwaC) の
userland/own/kod/kod.c として書かれた自前実装です。
POSIX の od の範囲を目安にしていますが、既存の
実装のコードは使っていません。
KODEOF

# ktime も自前実装なので、ライセンス文はその旨を書く
cat > "$OUT/licenses/ktime.txt" <<'KTIMEEOF'
ktime / time (command timing)

ktime は IwaC リポジトリ (https://github.com/hrkt/IwaC) の
userland/own/ktime/ktime.c として書かれた自前実装です。
POSIX の time の -p 形式に寄せていますが、既存の
実装のコードは使っていません。/usr/bin/time は
同じ実体を生成時に複製した別名です。
KTIMEEOF

# gzip / gunzip / zcat も自前実装なので、ライセンス文は
# その旨を書く。核 (libc/deflate.c) も同じ扱い。
cat > "$OUT/licenses/gunzip.txt" <<'GUNZIPEOF'
gzip / gunzip / zcat (gzip compression and decompression)

gzip / gunzip / zcat と、核である libc/deflate.c は
IwaC リポジトリ (https://github.com/hrkt/IwaC) として
書かれた自前実装です。RFC 1951 (DEFLATE) と
RFC 1952 (gzip) の公開仕様を基準にクリーンルームで
作っており、既存の実装のコードは使っていません。
/usr/bin/gzip と /usr/bin/gzip と zcat は同じ実体を生成時に複製した別名です。

/usr/bin/diff は2ファイルの差分表示の自前実装です。
段0は2ファイル比較、normal 形式と unified 形式、
-q、-a、-L、標準入力、片方ディレクトリまでで、
再帰や context 形式はまだありません。主成果物は
libc の核 (/usr/lib/diffseq.c、/usr/include/diffseq.h)
で、コマンドは副産物として薄く置いています。
元ソースは /usr/share/userland/own/diff/、表記は
/usr/share/licenses/diff.txt にあります。

/usr/bin/patch はパッチ適用の自前実装です。
段0は unified / normal 形式と git ヘッダの
読み飛ばし・作成・削除判定までで、context /
ed 形式や git rename 等はまだありません。
主成果物は libc の核 (/usr/lib/patchcore.c、
/usr/include/patchcore.h) で、コマンドは副産物
として薄く置いています。元ソースは
/usr/share/userland/own/patch/、表記は
/usr/share/licenses/patch.txt にあります。
GUNZIPEOF

# diff も自前実装なので、ライセンス文は
# その旨を書く。核 (libc/diffseq.c) も同じ扱い。
cat > "$OUT/licenses/diff.txt" <<'DIFFEOF'
diff (file comparison)

diff と、核である libc/diffseq.c は
IwaC リポジトリ (https://github.com/hrkt/IwaC) として
書かれた自前実装です。POSIX の diff ユーティリティ
仕様と Myers (1986) の公開情報を基準に
クリーンルームで作っており、既存の実装の
コードは使っていません。
DIFFEOF

# patch も自前実装なので、ライセンス文は
# その旨を書く。核 (libc/patchcore.c) も同じ扱い。
cat > "$OUT/licenses/patch.txt" <<'PATCHEOF'
patch (apply a diff file)

patch と、核である libc/patchcore.c は
IwaC リポジトリ (https://github.com/hrkt/IwaC) として
書かれた自前実装です。POSIX の patch ユーティリティ
仕様と unified / normal 形式、git diff 拡張
ヘッダの公開記述を基準にクリーンルームで
作っており、既存の実装のコードは使っていません。
PATCHEOF

# tar も自前実装なので、ライセンス文は
# その旨を書く。核 (libc/tarcore.c) も同じ扱い。
cat > "$OUT/licenses/tar.txt" <<'TAREOF'
tar (archive files)

tar と、核である libc/tarcore.c は
IwaC リポジトリ (https://github.com/hrkt/IwaC) として
書かれた自前実装です。POSIX の tar ユーティリティ
仕様と ustar 形式、pax 拡張ヘッダの公開記述を
基準にクリーンルームで作っており、既存の実装の
コードは使っていません。gzip 連携は外部プロセス
ではなく、tar 核と gzip 核をライブラリの中で
直接つなぐ形です。
TAREOF

# dc も自前実装なので、ライセンス文は
# その旨を書く。核 (libc/bignum.c と
# libc/decnum.c) も同じ扱い。
cat > "$OUT/licenses/dc.txt" <<'DCEOF'
dc (arbitrary precision calculator)

dc と、核である libc/bignum.c と libc/decnum.c は
IwaC リポジトリ (https://github.com/hrkt/IwaC) として
書かれた自前実装です。演算の scale 規則は POSIX の
bc ユーティリティ仕様 Operations を、コマンドの
範囲は BSD 系 dc の man の基本範囲を基準に
クリーンルームで作っており、既存の実装の
コードは使っていません。
DCEOF

# bc も自前実装なので、ライセンス文は
# その旨を書く。核 (libc/bignum.c と
# libc/decnum.c) と -l ライブラリ
# (bc.library) も同じ扱い。
cat > "$OUT/licenses/bc.txt" <<'BCEOF'
bc (arbitrary precision calculator language)

bc と、核である libc/bignum.c と libc/decnum.c、
-l 数学ライブラリ bc.library は IwaC リポジトリ
(https://github.com/hrkt/IwaC) として書かれた
自前実装です。文法・字句・scale 規則・-l 関数の
範囲は POSIX の bc ユーティリティ仕様を基準に
クリーンルームで作っており、既存の実装の
コードは使っていません。bc.library は bc 言語で
書いた級数展開で、コマンドは同じ本文を埋め込んで
読みます。正本は /usr/share/bc.library にも
置いてあります。
BCEOF

# env / printenv も自前実装なので、ライセンス文は
# その旨を書く。核 (libc/env.c) も同じ扱い。
cat > "$OUT/licenses/env.txt" <<'ENVEOF'
env / printenv (environment display and modified execution)

env / printenv と、核である libc/env.c (environ
一族) は IwaC リポジトリ (https://github.com/hrkt/IwaC)
として書かれた自前実装です。POSIX の env
ユーティリティ仕様と getenv / setenv / unsetenv
の仕様を基準にクリーンルームで作っており、
既存の実装のコードは使っていません。
/usr/bin/printenv は同じ実体を生成時に複製した
別名です。
ENVEOF

# --- 出所とライセンス表記 ---
cat > "$OUT/NOTICE.md" <<EOF
# IwaC 素材について

この rootfs には IwaC (自作 C コンパイラ) 一式が入っています。

- IwaC: https://github.com/hrkt/IwaC
- 版 (コミット): $REV
- /usr/bin/iwac は KosabaOS 上で動く iwac 本体です。
  例: iwac --out hello.elf hello.c、chmod +x hello.elf、
  hello.elf の順で実行
- libc のヘッダは /usr/include/、ソースは /usr/lib/ にあります。
  printf を使う例は /usr/share/examples/hello-libc.c

## BSD ツール

/usr/bin/wc、cat、head、tail、ls、echo、tee、tr、cut、
uniq、true、false、od、kill、cp、mv、rm、mkdir、rmdir、
chmod、basename、dirname、yes、pwd は
OpenBSD のユーティリティを
IwaC + libc へ移植したものです。元ソースは
/usr/share/userland/ports/ にあり、各ファイル冒頭の著作権表示と
BSD 3 条項ライセンスをそのまま保持しています。ライセンス文の
写しは /usr/share/licenses/ 配下 (wc.txt、cat.txt、head.txt、
tail.txt、ls.txt、echo.txt、tee.txt、tr.txt、cut.txt、
uniq.txt、true.txt、false.txt、od.txt、kill.txt、cp.txt、
mv.txt、rm.txt、mkdir.txt、rmdir.txt、chmod.txt、
basename.txt、dirname.txt、yes.txt、pwd.txt) にも
置いてあります。
true と false は public domain です。

- wc: OpenBSD usr.bin/wc (wc.c v1.32)
- cat: OpenBSD bin/cat (cat.c v1.34)
- head: OpenBSD usr.bin/head (head.c v1.25)
- tail: OpenBSD usr.bin/tail (tail.c v1.16 ほか)
- ls: OpenBSD bin/ls (ls.c rev 1.57 ほか)
- echo: OpenBSD bin/echo (echo.c v1.12)
- tee: OpenBSD usr.bin/tee (tee.c v1.15)
- tr: OpenBSD usr.bin/tr (tr.c v1.22、str.c v1.15)
- cut: OpenBSD usr.bin/cut (cut.c v1.28)
- uniq: OpenBSD usr.bin/uniq (uniq.c v1.33)
- true: OpenBSD usr.bin/true (true.c v1.1、public domain)
- false: OpenBSD usr.bin/false (false.c v1.1、public domain)
- od: OpenBSD usr.bin/hexdump (hexdump.c ほか)
- kill: OpenBSD bin/kill (kill.c v1.15)
- cp: OpenBSD bin/cp (cp.c v1.53、utils.c v1.50 ほか)
- mv: OpenBSD bin/mv (mv.c v1.47、内蔵 cp.c v1.11、rm.c v1.11)
- rm: OpenBSD bin/rm (rm.c v1.45)
- mkdir: OpenBSD bin/mkdir (mkdir.c v1.31)
- rmdir: OpenBSD bin/rmdir (rmdir.c v1.15)
- chmod: OpenBSD bin/chmod (chmod.c v1.45)
- basename: OpenBSD usr.bin/basename (basename.c v1.14)
- dirname: OpenBSD usr.bin/dirname (dirname.c v1.17、ISC)
- yes: OpenBSD usr.bin/yes (yes.c v1.9)
- pwd: OpenBSD bin/pwd (pwd.c v1.14)

## fgrep と kod と ktime と gzip と diff と patch と tar と dc と bc と env

/usr/bin/fgrep は固定文字列検索 (grep -F 相当) の
自前実装です。元ソースは /usr/share/userland/own/fgrep/、
表記は /usr/share/licenses/fgrep.txt にあります。
/usr/bin/kod はバイト列ダンプの自前実装です。元ソースは
/usr/share/userland/own/kod/、表記は
/usr/share/licenses/kod.txt にあります。
/usr/bin/ktime はコマンドの実時間を測る自前実装です。
/usr/bin/time は同じ実体を生成時に複製した別名で、
本物の移植ではありません。元ソースは
/usr/share/userland/own/ktime/、表記は
/usr/share/licenses/ktime.txt にあります。

/usr/bin/gzip と /usr/bin/gunzip と /usr/bin/zcat は
gzip 形式の圧縮・伸長の自前実装です。圧縮は
固定 Huffman ブロックと無圧縮ブロックの逃げ道
だけ (段1) で、圧縮レベルは持ちません。主成果物は libc の核
(/usr/lib/deflate.c、/usr/include/deflate.h) で、
コマンドは副産物として薄く置いています。元ソースは
/usr/share/userland/own/gunzip/、表記は
/usr/share/licenses/gunzip.txt にあります。
gzip と zcat は同じ実体を生成時に複製した別名です。

/usr/bin/diff は2ファイルの差分表示の自前実装です。
段0は2ファイル比較、normal 形式と unified 形式、
-q、-a、-L、標準入力、片方ディレクトリまでで、
再帰や context 形式はまだありません。主成果物は
libc の核 (/usr/lib/diffseq.c、/usr/include/diffseq.h)
で、コマンドは副産物として薄く置いています。
元ソースは /usr/share/userland/own/diff/、表記は
/usr/share/licenses/diff.txt にあります。

/usr/bin/patch はパッチ適用の自前実装です。
段0は unified / normal 形式と git ヘッダの
読み飛ばし・作成・削除判定までで、context /
ed 形式や git rename 等はまだありません。
主成果物は libc の核 (/usr/lib/patchcore.c、
/usr/include/patchcore.h) で、コマンドは副産物
として薄く置いています。元ソースは
/usr/share/userland/own/patch/、表記は
/usr/share/licenses/patch.txt にあります。

/usr/bin/tar は tar アーカイブの作成・一覧・
展開の自前実装です。段0は書きが ustar のみ、
読みは ustar と pax 拡張ヘッダ・GNU 形式の
長い名前までで、c/t/x、-f、-z、-v、-C、
stdin/stdout、メンバー指定を持ちます。
gzip 連携は外部 gzip プロセスをパイプで呼ぶ
形ではなく、tar 核と gzip 核をライブラリの
中で直接つなぐ BSD 系の形です。主成果物は
libc の核 (/usr/lib/tarcore.c、
/usr/include/tarcore.h) で、コマンドは副産物
として薄く置いています。元ソースは
/usr/share/userland/own/tar/、表記は
/usr/share/licenses/tar.txt にあります。

/usr/bin/dc は逆ポーランド式の多倍長電卓の
自前実装です。段0は四則・剰余・べき乗・平方根、
レジスタと配列、マクロ、ibase/obase/scale を
持ち、数は任意精度の10進小数で scale を保持
します (演算の scale 規則は POSIX bc の
Operations)。主成果物は libc の核
(/usr/lib/bignum.c、/usr/include/bignum.h と
/usr/lib/decnum.c、/usr/include/decnum.h) で、
コマンドは副産物として薄く置いています。
元ソースは
/usr/share/userland/own/dc/、表記は
/usr/share/licenses/dc.txt にあります。

/usr/bin/bc は多倍長電卓の言語の自前実装です。
段1は C 風の文法 (関数定義・再帰・配列・
制御文)、任意精度の10進小数と scale 規則
(POSIX bc の Operations)、ibase/obase、
-l 数学ライブラリ (s/c/a/l/e、j は無し) を
持ちます。dc と同じ libc の核
(/usr/lib/bignum.c、/usr/lib/decnum.c) の
利用者で、コマンドは副産物として薄く
置いています。-l ライブラリは bc 言語で書いた
bc.library が正本で、コマンドは同じ本文を
埋め込んで読むためファイル無しでも使えます。
正本は /usr/share/bc.library にも置いて
あります。元ソースは
/usr/share/userland/own/bc/、表記は
/usr/share/licenses/bc.txt にあります。

/usr/bin/env と /usr/bin/printenv は環境の表示と、
環境を変えたコマンド起動の自前実装です。
主成果物は libc の environ 一族
(/usr/lib/env.c、getenv / setenv / unsetenv /
putenv / clearenv) で、コマンドは副産物として
薄く置いています。printenv は同じ実体を生成時に
複製した別名です。元ソースは
/usr/share/userland/own/env/、表記は
/usr/share/licenses/env.txt にあります。

名前の約束: 素の名前 (od 等) は本物の移植、k で始まる
名前 (kod、ktime) は自作の別実装、ni で始まる名前
(nils、nirm、nimkdir、nirmdir、nichmod、nipwd 等) は
Nish 組み込みです。
time は例外で、
ktime の別名として同じ実体を置いています。gzip / gunzip / zcat と
diff と patch と tar と dc と bc と env / printenv も例外で、
形式・言語・インターフェース互換で相互運用できる
自作として素の名前を使っています。
EOF
echo "iwac-materials: done -> $OUT"
ls -l "$OUT"/*.elf

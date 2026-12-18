#!/bin/sh
# build-iwac-materials.sh -- IwaC 素材を rootfs 用に用意する
#
# Web デモ (web-demo/build-demo.sh) と Docker 版
# (docker/Dockerfile) の両方から呼ばれる共通手順。
# 最新 IwaC をビルドして、rootfs マニフェストの
# optional:iwac 組の成果物を iwac-materials/ 配下へ置く:
#
#   iwac-materials/iwac.elf   KosabaOS 上で動く iwac 本体
#   iwac-materials/wc.elf     OpenBSD wc の移植 (examples/wc.c)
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
#   iwac-materials/libc/...   libc のヘッダとソース一式
#   iwac-materials/examples/  hello-libc.c と BSD ツールの元ソース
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
cd "$(dirname "$0")"
ARCH=$(pwd)

IWAC_REPO=${IWAC_REPO:-https://github.com/hrkt/IwaC.git}
IWAC_REV=${IWAC_REV:-dd145faed1bc28e7d11d8173630cbdb4c240665c}
OUT="$ARCH/iwac-materials"

# --- IwaC の作業木を用意する ---
if [ -n "${IWAC_DIR:-}" ]; then
    SRC=$IWAC_DIR
elif [ -d "$ARCH/../../../../iwac/iwac/src" ]; then
    # 手元の並び (~/workspace/iwac/iwac) があればそれを使う
    SRC=$(cd "$ARCH/../../../../iwac/iwac" && pwd)
else
    SRC="$ARCH/.iwac-src"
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
    (cd "$SRC" && CC="${CROSS_COMPILE}gcc" sh kosaba/build-kosaba.sh >/dev/null)
else
    (cd "$SRC" && sh kosaba/build-kosaba.sh >/dev/null)
fi

rm -rf "$OUT"
mkdir -p "$OUT/libc/sys" "$OUT/examples/tail" "$OUT/examples/ls" \
    "$OUT/examples/echo" "$OUT/examples/tee" "$OUT/examples/tr" \
    "$OUT/examples/cut" "$OUT/examples/uniq" "$OUT/examples/true" \
    "$OUT/examples/false" "$OUT/examples/fgrep" \
    "$OUT/examples/od" "$OUT/examples/kod" \
    "$OUT/examples/kill" "$OUT/examples/ktime" \
    "$OUT/licenses" "$OUT/man"
cp "$SRC/kosaba/iwac.elf" "$OUT/iwac.elf"

# --- BSD ツール (OpenBSD 移植) ---
# レシピは各ソース冒頭のビルド例と IwaC test.sh の
# KosabaOS 向け ELF 生成に合わせる
LIBC_COMMON="libc/stdio.c libc/fmt_float.c libc/string.c libc/stdlib.c libc/ctype.c libc/errno.c libc/err.c libc/getopt.c libc/locale.c libc/stat.c libc/fmt_scaled.c libc/malloc.c libc/kosaba_io.c"
(cd "$SRC" && "$IWAC" -I libc examples/wc.c $LIBC_COMMON \
    > "$OUT/wc.elf")
(cd "$SRC" && "$IWAC" -I libc examples/cat.c $LIBC_COMMON \
    > "$OUT/cat.elf")
(cd "$SRC" && "$IWAC" -I libc examples/head.c \
    libc/stdio.c libc/fmt_float.c libc/string.c libc/stdlib.c \
    libc/ctype.c libc/errno.c libc/err.c libc/getopt.c \
    libc/malloc.c \
    libc/kosaba_io.c \
    > "$OUT/head.elf")
(cd "$SRC" && "$IWAC" -I libc examples/tail/tail.c \
    examples/tail/forward.c examples/tail/reverse.c \
    examples/tail/read.c examples/tail/misc.c \
    $LIBC_COMMON > "$OUT/tail.elf")
# ls は examples/ls/README.md のレシピどおり
(cd "$SRC" && "$IWAC" -I libc -I examples/ls \
    examples/ls/ls.c examples/ls/print.c \
    examples/ls/cmp.c examples/ls/util.c \
    $LIBC_COMMON libc/dirent.c libc/fts.c \
    libc/util.c libc/time.c > "$OUT/ls.elf")
# 小物 (echo/tee/tr/cut/uniq/true/false) は各 README の
# レシピどおり。libc の顔ぶれは共通で getline を含む
LIBC_KOMONO="libc/stdio.c libc/fmt_float.c libc/string.c libc/stdlib.c libc/ctype.c libc/errno.c libc/err.c libc/getopt.c libc/locale.c libc/stat.c libc/malloc.c libc/getline.c libc/kosaba_io.c"
for tool in echo tee cut uniq true false; do
    # tee は SIGINT を無視するため signal.c が要る
    # (libc 0.5.0 で signal が本物になった)
    extra=""
    if [ "$tool" = "tee" ]; then extra="libc/signal.c"; fi
    (cd "$SRC" && "$IWAC" -I libc -I "examples/$tool" \
        "examples/$tool/$tool.c" $extra $LIBC_KOMONO > "$OUT/$tool.elf")
done
(cd "$SRC" && "$IWAC" -I libc -I examples/tr \
    examples/tr/tr.c examples/tr/str.c \
    $LIBC_KOMONO > "$OUT/tr.elf")
# fgrep は自前実装 (examples/fgrep/README.md のレシピどおり)
(cd "$SRC" && "$IWAC" -I libc examples/fgrep/fgrep.c \
    $LIBC_KOMONO > "$OUT/fgrep.elf")
# od は OpenBSD hexdump 一式の移植。argv[0] が od で終わる
# 名前で起動すると od の書式になるので、配置名は od。
# レシピは examples/od/README.md の形
(cd "$SRC" && "$IWAC" -I libc -I examples/od \
    examples/od/hexdump.c examples/od/conv.c \
    examples/od/display.c examples/od/hexsyntax.c \
    examples/od/odsyntax.c examples/od/parse.c \
    libc/strdup.c $LIBC_KOMONO > "$OUT/od.elf")
# kod は自前実装のバイト列ダンプ (od の自作版)
(cd "$SRC" && "$IWAC" -I libc examples/kod/kod.c \
    $LIBC_KOMONO > "$OUT/kod.elf")
# kill は OpenBSD bin/kill の移植。対象は PID で、
# 素の kill はこの外部版が解決される (Nish 内蔵は nikill)。
# レシピは examples/kill/README.md の形 (signal.c を含む)
(cd "$SRC" && "$IWAC" -I libc -I examples/kill \
    examples/kill/kill.c \
    libc/stdio.c libc/fmt_float.c libc/string.c libc/stdlib.c \
    libc/ctype.c libc/errno.c libc/err.c \
    libc/getopt.c libc/locale.c libc/stat.c \
    libc/malloc.c libc/signal.c \
    libc/kosaba_io.c > "$OUT/kill.elf")
# ktime は自前実装の time 相当。time の別名は生成時に
# 同じ実体をもう1つ置く (symlink が無い間の段0)。
# レシピは examples/ktime/README.md の形 (time.c を含む)
(cd "$SRC" && "$IWAC" -I libc examples/ktime/ktime.c \
    libc/stdio.c libc/fmt_float.c libc/string.c \
    libc/stdlib.c libc/ctype.c libc/errno.c \
    libc/err.c libc/getopt.c libc/locale.c \
    libc/stat.c libc/malloc.c libc/time.c \
    libc/kosaba_io.c > "$OUT/ktime.elf")
echo "iwac-materials: wc/cat/head/tail/ls/echo/tee/tr/cut/uniq/true/false/fgrep/od/kod/kill/ktime built"

# --- libc とサンプルソース ---
# KosabaOS 上で iwac を使ってコンパイルするのに要る一式。
# 例: iwac --out hello.elf -I /usr/include hello.c \
#       /usr/lib/stdio.c /usr/lib/fmt_float.c \
#       /usr/lib/string.c /usr/lib/malloc.c \
#       /usr/lib/kosaba_io.c
cp "$SRC"/libc/*.c "$SRC"/libc/*.h "$OUT/libc/"
cp "$SRC"/libc/sys/*.h "$OUT/libc/sys/"
cp "$SRC/examples/hello-libc.c" "$SRC/examples/hello-kosaba.c" \
   "$SRC/examples/wc.c" "$SRC/examples/cat.c" \
   "$SRC/examples/head.c" "$OUT/examples/"
cp "$SRC"/examples/tail/*.c "$SRC"/examples/tail/*.h \
   "$SRC/examples/tail/README.md" "$OUT/examples/tail/"
cp "$SRC"/examples/ls/*.c "$SRC"/examples/ls/*.h \
   "$SRC/examples/ls/README.md" "$OUT/examples/ls/"
for tool in echo tee tr cut uniq true false; do
    cp "$SRC/examples/$tool"/*.c "$SRC/examples/$tool/README.md" \
       "$OUT/examples/$tool/"
done
cp "$SRC/examples/tr/extern.h" "$OUT/examples/tr/"
cp "$SRC/examples/fgrep/fgrep.c" "$SRC/examples/fgrep/README.md" \
   "$OUT/examples/fgrep/"
cp "$SRC"/examples/od/*.c "$SRC"/examples/od/*.h \
   "$SRC/examples/od/README.md" "$OUT/examples/od/"
cp "$SRC/examples/kod/kod.c" "$SRC/examples/kod/README.md" \
   "$OUT/examples/kod/"
cp "$SRC/examples/kill/kill.c" "$SRC/examples/kill/README.md" \
   "$OUT/examples/kill/"
cp "$SRC/examples/ktime/ktime.c" "$SRC/examples/ktime/README.md" \
   "$OUT/examples/ktime/"
cp "$SRC/man/ls.md" "$SRC/man/echo.md" "$SRC/man/tee.md" \
   "$SRC/man/tr.md" "$SRC/man/cut.md" "$SRC/man/uniq.md" \
   "$SRC/man/true.md" "$SRC/man/false.md" "$SRC/man/fgrep.md" \
   "$SRC/man/od.md" "$SRC/man/kod.md" "$SRC/man/kill.md" \
   "$SRC/man/ktime.md" \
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
    'wc':   [('OpenBSD usr.bin/wc', ['examples/wc.c'])],
    'cat':  [('OpenBSD bin/cat', ['examples/cat.c'])],
    'head': [('OpenBSD usr.bin/head', ['examples/head.c'])],
    'tail': [('OpenBSD usr.bin/tail',
              ['examples/tail/tail.c', 'examples/tail/forward.c',
               'examples/tail/reverse.c', 'examples/tail/read.c',
               'examples/tail/misc.c', 'examples/tail/extern.h'])],
    'ls':   [('OpenBSD bin/ls',
              ['examples/ls/ls.c', 'examples/ls/print.c',
               'examples/ls/cmp.c', 'examples/ls/util.c',
               'examples/ls/ls.h', 'examples/ls/extern.h'])],
    'echo': [('OpenBSD bin/echo', ['examples/echo/echo.c'])],
    'tee':  [('OpenBSD usr.bin/tee', ['examples/tee/tee.c'])],
    'tr':   [('OpenBSD usr.bin/tr',
              ['examples/tr/tr.c', 'examples/tr/str.c',
               'examples/tr/extern.h'])],
    'cut':  [('OpenBSD usr.bin/cut', ['examples/cut/cut.c'])],
    'uniq': [('OpenBSD usr.bin/uniq', ['examples/uniq/uniq.c'])],
    'true': [('OpenBSD usr.bin/true', ['examples/true/true.c'])],
    'false': [('OpenBSD usr.bin/false',
               ['examples/false/false.c'])],
    'kill': [('OpenBSD bin/kill', ['examples/kill/kill.c'])],
    'od':   [('OpenBSD usr.bin/hexdump',
              ['examples/od/hexdump.c', 'examples/od/conv.c',
               'examples/od/display.c', 'examples/od/hexsyntax.c',
               'examples/od/odsyntax.c', 'examples/od/parse.c',
               'examples/od/hexdump.h'])],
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
examples/fgrep/fgrep.c として書かれた自前実装です。
POSIX の fgrep の範囲を目安にしていますが、既存の
実装のコードは使っていません。
FGREPEOF

# kod も自前実装なので、ライセンス文はその旨を書く
cat > "$OUT/licenses/kod.txt" <<'KODEOF'
kod (byte dump)

kod は IwaC リポジトリ (https://github.com/hrkt/IwaC) の
examples/kod/kod.c として書かれた自前実装です。
POSIX の od の範囲を目安にしていますが、既存の
実装のコードは使っていません。
KODEOF

# ktime も自前実装なので、ライセンス文はその旨を書く
cat > "$OUT/licenses/ktime.txt" <<'KTIMEEOF'
ktime / time (command timing)

ktime は IwaC リポジトリ (https://github.com/hrkt/IwaC) の
examples/ktime/ktime.c として書かれた自前実装です。
POSIX の time の -p 形式に寄せていますが、既存の
実装のコードは使っていません。/usr/bin/time は
同じ実体を生成時に複製した別名です。
KTIMEEOF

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
uniq、true、false、od、kill は OpenBSD のユーティリティを
IwaC + libc へ移植したものです。元ソースは
/usr/share/examples/ にあり、各ファイル冒頭の著作権表示と
BSD 3 条項ライセンスをそのまま保持しています。ライセンス文の
写しは /usr/share/licenses/ 配下 (wc.txt、cat.txt、head.txt、
tail.txt、ls.txt、echo.txt、tee.txt、tr.txt、cut.txt、
uniq.txt、true.txt、false.txt、od.txt、kill.txt) にも
置いてあります。
true と false は public domain です。

- wc: OpenBSD usr.bin/wc (wc.c v1.12)
- cat: OpenBSD bin/cat (cat.c v1.19)
- head: OpenBSD usr.bin/head (head.c v1.11)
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

## fgrep と kod と ktime

/usr/bin/fgrep は固定文字列検索 (grep -F 相当) の
自前実装です。元ソースは /usr/share/examples/fgrep/、
表記は /usr/share/licenses/fgrep.txt にあります。
/usr/bin/kod はバイト列ダンプの自前実装です。元ソースは
/usr/share/examples/kod/、表記は
/usr/share/licenses/kod.txt にあります。
/usr/bin/ktime はコマンドの実時間を測る自前実装です。
/usr/bin/time は同じ実体を生成時に複製した別名で、
本物の移植ではありません。元ソースは
/usr/share/examples/ktime/、表記は
/usr/share/licenses/ktime.txt にあります。

名前の約束: 素の名前 (od 等) は本物の移植、k で始まる
名前 (kod、ktime) は自作の別実装、ni で始まる名前
(nils 等) は Nish 組み込みです。time は例外で、
ktime の別名として同じ実体を置いています。
EOF
echo "iwac-materials: done -> $OUT"
ls -l "$OUT"/*.elf

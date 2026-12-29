#!/bin/sh
# test.sh -- KosabaOS の動作確認をまとめて行うスクリプト
#
# ビルドしてから QEMU をシナリオごとに起動し、出力を
# 期待する文字列の「順序どおりの出現」で検証する。
# かつて毎秒出ていた tick 行は 2026-12-05 に引退した
# (strip_ticks は NUL 除去の役目だけが残っている)。
#
#   シナリオ A: 起動 (ページング有効化、hello、時刻の進行)
#   シナリオ B: カーネルの echo と 'x' のページフォルトデモ
#   シナリオ C: 'u' でユーザープログラム (挨拶、ユーザー側 echo、
#               'q' で復帰、カーネル側 echo の再開)
#   シナリオ D: 'm' でマルチタスクのデモ (協調で ABAB 交互、
#               プリエンプティブで塊ごとに交互、全タスク完了)
#   シナリオ E: 'l' でファイル一覧 (hello.txt と uprog)
#
# 使い方: ./test.sh    (このディレクトリで実行)
# 終了コード: すべて PASS なら 0、どこか FAIL なら 1
#
# 部分実行 (設計は doc/test-selection.md):
#   ./test.sh --list            シナリオの一覧を出す
#   ./test.sh --only <語>...    コード一致か見出しに一致する
#                               シナリオだけ実行する
# 引数なしは従来どおり全部実行する
if [ "${1:-}" = "--list" ] || [ "${1:-}" = "--only" ]; then
    exec python3 "$(dirname "$0")/test-select.py" "$@"
fi

set -u
SCRIPT_DIR=$(CDPATH= cd -- "$(dirname "$0")" && pwd)
REPO=$(CDPATH= cd -- "$SCRIPT_DIR/../.." && pwd)
ARCH=${ARCH:-riscv64}
OUT="$REPO/build/$ARCH"
mkdir -p "$OUT"
cd "$OUT"

# QEMU の選択は build.sh と同じ優先順位
TOOLS_DIR=$(CDPATH= cd -- "$REPO/../tools" 2>/dev/null && pwd || true)
if [ "$ARCH" = arm64 ]; then
    if [ -z "${QEMU:-}" ] && [ -n "$TOOLS_DIR" ] && [ -x "$TOOLS_DIR/qemu-arm/qemu-system-aarch64" ]; then
        QEMU="$TOOLS_DIR/qemu-arm/qemu-system-aarch64"
    fi
    QEMU=${QEMU:-qemu-system-aarch64}
    VM_BANNER="vm: ARMv8 39-bit paging on"
    HELLO_BANNER="hello from KosabaOS (EL1)"
    PF_BANNER="page fault (ec=37)"
    PF_ADDR="far=0x0000000060000000"
    POOL_BANNER="page: pool total 24576, free 24576"
    POOL_ALLOC="page: alloc 0x0000000044000000"
else
    if [ -z "${QEMU:-}" ] && [ -n "$TOOLS_DIR" ] && [ -x "$TOOLS_DIR/qemu/qemu-system-riscv64" ]; then
        QEMU="$TOOLS_DIR/qemu/qemu-system-riscv64"
    fi
    QEMU=${QEMU:-qemu-system-riscv64}
    VM_BANNER="vm: Sv39 paging on"
    HELLO_BANNER="hello from KosabaOS (S-mode)"
    PF_BANNER="page fault (code=13)"
    PF_ADDR="stval=0x0000000060000000"
    POOL_BANNER="page: pool total 24064, free 24064"
    POOL_ALLOC="page: alloc 0x0000000082200000"
fi

# Ikesu 合流テスト (シナリオ U) の素材。build.sh と同じ解決
# 方法で、3 点そろっているときだけ U が有効になる
IKESU_DIR=${IKESU_DIR:-$REPO/../../ikesu}
ikesu_have=1
if [ "$ARCH" != riscv64 ]; then
    ikesu_have=0
else
    for f in build/ikesu build/player.wasm testdata/test.mp3; do
        if [ ! -f "$IKESU_DIR/$f" ]; then
            ikesu_have=0
        fi
    done
fi

# nami (シナリオ AC) の素材。userland/nami/build-nami.sh の成果物が
# そろっているときだけ AC が有効になる (U と同じ扱い)
nami_have=1
if [ "$ARCH" != riscv64 ]; then
    nami_have=0
else
    for f in "$REPO/userland/nami/nami" "$REPO/userland/nami/wavgen"; do
        if [ ! -f "$f" ]; then
            nami_have=0
        fi
    done
fi

# recv (シナリオ AL) の素材。userland/apps/recv/build-recv.sh の成果物が
# あるときだけ AL が有効になる (AC と同じ扱い)
recv_have=1
if [ "$ARCH" != riscv64 ] || [ ! -f "$REPO/userland/apps/recv/recv" ]; then
    recv_have=0
fi

# fnv (シナリオ BG) の素材。userland/apps/fnv/build-fnv.sh の成果物が
# あるときだけ BG が有効になる (AL と同じ扱い)
fnv_have=1
if [ "$ARCH" != riscv64 ] || [ ! -f "$REPO/userland/apps/fnv/fnv" ]; then
    fnv_have=0
fi

echo "== build ($ARCH) == (takes a few seconds; QEMU runs make Ctrl-C"
echo "   ineffective while they run -- Ctrl-A x ends that QEMU)"
if ! (cd "$REPO" && BUILD_NO_RUN=1 ./build.sh "$ARCH") > build-test.log 2>&1; then
    echo "FAIL: build (see build-test.log)"
    exit 1
fi
echo "build ok (ARCH=$ARCH, QEMU=$QEMU)"

fails=0

# 順序どおりチェック: $1 = 出力、残りの引数 = 期待する部分文字列
check_order() {
    out=$1; shift
    for want in "$@"; do
        case "$out" in
            *"$want"*) out=${out#*"$want"} ;;
            *)
                echo "  missing (in order): $want"
                return 1
                ;;
        esac
    done
    return 0
}

report() {
    if [ "$2" -eq 0 ]; then
        echo "PASS: $1"
    else
        echo "FAIL: $1"
        fails=$((fails + 1))
    fi
}

# NUL バイトを取り除く (かつては tick の割り込み表示も
# ここで除いていたが、表示自体が 2026-12-05 に引退した)
strip_ticks() {
    tr -d '\000'
}

# シナリオ駆動: ステップ列 (wait/sync/send/sleep/quiet/
# sendfile) を標準入力で受け、test-drive.py が QEMU を
# イベント駆動する。出力にマーカーが現れたら次を送り、
# 最後のステップの後は出力の静止を少し待って QEMU を
# 止める。かつての「sleep で間を取って流し、timeout まで
# 回す」形と違い、待ちは実処理の分だけになる。判定は
# 従来どおり各シナリオの check_order 等がログに対して行う。
# 各シナリオ冒頭の wait nish> は起動完了待ち。getty が
# 常駐ジョブ (clock/vtcon) の初期化を待ってから Nish を
# 起こすので、プロンプトが出た時点で窓の配置やジョブ
# 番号は揃っている。常駐の起動行はコンソールに出ず
# カーネルログ側にある (dmesg で読める)。
# 使い方: drive <ログ> <上限秒> [QEMU 追加引数...] <<'EOF'
#           wait nish>
#           send \n
#           wait nish>
#           send nils\n
#           ...
#         EOF
drive() {
    _log=$1; _tmo=$2; shift 2
    # 古いログが残っていると、駆動に失敗しても前回の
    # 内容で判定が通ってしまうため、先に消す
    rm -f "$_log"
    # QEMU 追加引数 (-smp 2 等) は -- の後ろに置く。
    # 無いと test-drive.py の argparse が未知の
    # オプションとして弾く
    python3 "$SCRIPT_DIR/test-drive.py" --log "$_log" --timeout "$_tmo" \
        --qemu "$QEMU" --arch "$ARCH" -- "$@" || true
}

echo "== scenario A: boot =="
# タイマとスケジューラが生きて時刻が進む証跡は、数秒
# 待ってからジョブを走らせ、その終了の klog 記録
# (job: done) の [秒] スタンプが [2] 以降になっている
# ことで見る (かつてはコンソールの tick 表示で見ていた)
drive test-a.log 14 <<'EOF'
wait nish>
send \n
wait nish>
send run /test/nap 1 &\n
# 時刻の印 [2] 以降が残るまで実時間で待つ
wait nish>
sleep 4
send dmesg\n
wait job: done /test/nap
wait nish>
send exit\n
wait [kernel] back from user program
EOF
out=$(strip_ticks < test-a.log)
if grep -qaE '\[[2-9][0-9]*\]' test-a.log; then tick_ok=0; else tick_ok=1; fi
check_order "$out" "$VM_BANNER" "$HELLO_BANNER"
order_ok=$?
[ "$tick_ok" -eq 0 ] && [ "$order_ok" -eq 0 ]
report "A boot + paging + time advances" $?

echo "== scenario B: kernel echo + page fault demo =="
drive test-b.log 14 <<'EOF'
wait nish>
send \n
wait nish>
send exit\n
wait [kernel] back from user program
send abc
wait abc
send x
wait 0x0000000060000000
EOF
out=$(strip_ticks < test-b.log)
check_order "$out" "$HELLO_BANNER" "abc" \
    "vm: touching unmapped address 0x60000000" \
    "$PF_BANNER" "$PF_ADDR"
report "B echo + fault demo" $?

echo "== scenario C: user program =="
drive test-c.log 14 <<'EOF'
wait nish>
send \n
wait nish>
send exit\n
wait [kernel] back from user program
send u
wait data probe: 8 x
send z
quiet 0.3
send q
wait [kernel] back from user program
send w
quiet 0.3
EOF
out=$(strip_ticks < test-c.log)
check_order "$out" "$HELLO_BANNER" \
    "[kernel] starting sbin/uprog" "hello from user mode!" \
    "data probe: 8 x" "z" \
    "[kernel] back from user program" "w"
report "C user mode round trip" $?

echo "== scenario D: multitasking demo =="
drive test-d.log 22 <<'EOF'
wait nish>
send \n
wait nish>
send exit\n
wait [kernel] back from user program
send m
wait [proc] all tasks done
EOF
out=$(strip_ticks < test-d.log)
check_order "$out" "[proc] cooperative" "ABABAB" \
    "[proc] preemptive" "AAAAAAAA" "BBBBBBBB" \
    "[proc] all tasks done"
report "D cooperative + preemptive multitasking" $?

echo "== scenario E: filesystem listing =="
drive test-e.log 8 <<'EOF'
wait nish>
send \n
wait nish>
send exit\n
wait [kernel] back from user program
send l
wait uprog
EOF
out=$(strip_ticks < test-e.log)
check_order "$out" "[fs] files:" "hello.txt" "sbin/uprog*"
report "E filesystem listing" $?

echo "== scenario F: shell =="
drive test-f.log 20 <<'EOF'
wait nish>
send \n
wait nish>
send nils /bin\n
wait nish>
send nicat hello.txt\n
wait Hello from the KosabaOS RAM filesystem.
wait nish>
send run /sbin/uprog\n
wait hello from user mode!
send q
wait nish>
send exit\n
wait [kernel] back from user program
EOF
out=$(strip_ticks < test-f.log)
check_order "$out" "Nish, the KosabaOS shell" "nish> " "nish*" \
    "Hello from the KosabaOS RAM filesystem." "hello from user mode!" \
    "nish> " "[kernel] back from user program"
report "F shell (nils / nicat / run / exit)" $?

echo "== scenario G: shell write =="
drive test-g.log 18 <<'EOF'
wait nish>
send \n
wait nish>
send write memo.txt hello-write-test\n
wait wrote memo.txt
wait nish>
send nils\n
wait memo.txt
wait nish>
send nicat memo.txt\n
wait hello-write-test
wait nish>
send exit\n
wait [kernel] back from user program
EOF
out=$(strip_ticks < test-g.log)
check_order "$out" "Nish, the KosabaOS shell" "wrote memo.txt" "memo.txt" \
    "hello-write-test" "[kernel] back from user program"
report "G shell write (create / write / nicat)" $?

echo "== scenario H: Nish line editing + history =="
# DEL は \177 と書く (POSIX printf の 8 進形)。\x7f は dash の
# printf が解釈せず文字列のまま送るため、起動シェルで結果が変わる
drive test-h.log 18 <<'EOF'
wait nish>
send \n
wait nish>
send lx\177s\n
wait bin/
wait nish>
send nicat hello.txt\n
wait Hello from the KosabaOS RAM filesystem.
wait nish>
send \033[A\n
wait Hello from the KosabaOS RAM filesystem.
wait nish>
send lxs\033[D\177\n
wait nish>
send exit\n
wait [kernel] back from user program
EOF
out=$(strip_ticks < test-h.log)
cats=$(printf '%s' "$out" | grep -o 'Hello from the KosabaOS RAM filesystem\.' | wc -l)
if [ "$cats" -ge 2 ] && printf '%s' "$out" | grep -q 'bin/'; then rc=0; else rc=1; fi
report "H line editing (BS / arrows) + history recall" $rc

echo "== scenario I: shell run failure =="
drive test-i.log 18 <<'EOF'
wait nish>
send \n
wait nish>
send run nosuch.elf\n
wait run: cannot start
wait nish>
send run hello.txt\n
wait run: permission denied
wait nish>
send nils /bin\n
wait nish*
wait nish>
send exit\n
wait [kernel] back from user program
EOF
out=$(strip_ticks < test-i.log)
check_order "$out" "Nish, the KosabaOS shell" "run: cannot start" \
    "run: permission denied" "nish*" "[kernel] back from user program"
report "I shell run failure (missing / not executable)" $?

echo "== scenario J: exec with arguments =="
drive test-j.log 18 <<'EOF'
wait nish>
send \n
wait nish>
send run /sbin/uprog aa bb cc\n
wait args: aa bb cc
send q
wait nish>
send exit\n
wait [kernel] back from user program
EOF
out=$(strip_ticks < test-j.log)
check_order "$out" "Nish, the KosabaOS shell" "hello from user mode!" \
    "args: aa bb cc" "[kernel] back from user program"
report "J exec args (run uprog aa bb cc)" $?

echo "== scenario K: exit status =="
drive test-k.log 18 <<'EOF'
wait nish>
send \n
wait nish>
send run /sbin/uprog\n
wait hello from user mode!
send e
wait run: exit status 7
wait nish>
send exit\n
wait [kernel] back from user program
EOF
out=$(strip_ticks < test-k.log)
check_order "$out" "Nish, the KosabaOS shell" "hello from user mode!" \
    "run: exit status 7" "[kernel] back from user program"
report "K exit status (uprog exits with 7 via 'e')" $?

echo "== scenario L: SD card (FAT32 on ramdisk) =="
drive test-l.log 25 <<'EOF'
wait nish>
send \n
wait nish>
send nicat /mnt/sd/HELLO.TXT\n
wait SD-END-MARKER
wait nish>
send nicat /mnt/sd/SUB/INNER.TXT\n
wait SD-INNER-MARKER
wait nish>
send nicat /mnt/sd/NOPE.TXT\n
wait nicat: no such file
wait nish>
send exit\n
wait [kernel] back from user program
EOF
out=$(strip_ticks < test-l.log)
check_order "$out" "Nish, the KosabaOS shell" "SD line 0000" \
    "SD-END-MARKER" "SD-INNER-MARKER" "nicat: no such file" \
    "[kernel] back from user program"
report "L SD card (FAT32: root file, subdir file, missing file)" $?

echo "== scenario M: fs stage 2 (17 files + rm) =="
{ printf '%s\n' 'wait nish>' 'send \n' 'wait nish>'; \
  for i in 01 02 03 04 05 06 07 08 09 10 11 12 13 14 15 16 17; do \
    printf 'send write f%s.txt x\\n\n' "$i"; printf '%s\n' 'wait nish>'; \
  done; \
  cat <<'EOF'
send nils\n
wait f17.txt
wait nish>
send nirm f01.txt\n
wait removed f01.txt
wait nish>
send nicat f01.txt\n
wait nicat: no such file
wait nish>
send exit\n
wait [kernel] back from user program
EOF
} | drive test-m.log 40
out=$(strip_ticks < test-m.log)
check_order "$out" "Nish, the KosabaOS shell" "f17.txt" \
    "removed f01.txt" "nicat: no such file" "[kernel] back from user program"
report "M fs stage 2 (create 17 files, rm, nicat fails)" $?

echo "== scenario N: page allocator demo =="
drive test-n.log 15 <<'EOF'
wait nish>
send \n
wait nish>
send exit\n
wait [kernel] back from user program
send p
wait (back to start)
EOF
out=$(strip_ticks < test-n.log)
check_order "$out" "[kernel] back from user program" \
    "$POOL_BANNER" \
    "$POOL_ALLOC" "(reused)" "(back to start)"
report "N page allocator (alloc / free / reuse, no leak)" $?

echo "== scenario O: fs stage 4 (directories + cwd) =="
drive test-o.log 35 <<'EOF'
wait nish>
send \n
wait nish>
send nimkdir work\n
wait created work
wait nish>
send write work/memo.txt dir-test\n
wait wrote work/memo.txt
wait nish>
send nils work\n
wait memo.txt
wait nish>
send cd work\n
wait nish>
send nipwd\n
wait /work
wait nish>
send nicat memo.txt\n
wait dir-test
wait nish>
send nicat ../hello.txt\n
wait Hello from the KosabaOS RAM filesystem.
wait nish>
send cd ..\n
wait nish>
send nils\n
wait work/
wait nish>
send nils /mnt/sd\n
wait SUB/
wait nish>
send nils /mnt/sd/SUB\n
wait INNER.TXT
wait nish>
send nirmdir work\n
wait nirmdir: cannot remove
wait nish>
send nirm work/memo.txt\n
wait removed work/memo.txt
wait nish>
send nirmdir work\n
wait removed work
wait nish>
send cd work\n
wait cd: no such directory
wait nish>
send exit\n
wait [kernel] back from user program
EOF
out=$(strip_ticks < test-o.log)
check_order "$out" "Nish, the KosabaOS shell" "created work" \
    "wrote work/memo.txt" "memo.txt" "/work" "dir-test" \
    "Hello from the KosabaOS RAM filesystem." "work/" \
    "HELLO.TXT" "SUB/" "INNER.TXT" "nirmdir: cannot remove" \
    "removed work/memo.txt" "removed work" \
    "cd: no such directory" "[kernel] back from user program"
report "O fs stage 4 (mkdir/cd/pwd, relative paths, nils /mnt/sd)" $?

echo "== scenario P: exec multilevel (chain) =="
# chain が自分を 3 段まで exec し、終了ステータスが 1 段
# ごとに +1 されて戻ること。一番上は fd を開いたまま子へ行き、
# 戻った後に続きが読めること (親の fd とメモリの生存)。
# スタックは再帰で初期分を超えて使い、fault 伸長も見る。
# deep 25 は sanity 上限 (16) で exec が -1 になり、底には
# 届かないこと ("deep bottom" が出ないことも確認する)
drive test-p.log 20 <<'EOF'
wait nish>
send \n
wait nish>
send run /test/chain 3\n
wait run: exit status 6
wait nish>
send run /test/chain deep 25\n
wait run: exit status 9
wait nish>
send exit\n
wait [kernel] back from user program
EOF
out=$(strip_ticks < test-p.log)
rc=0
check_order "$out" "Nish, the KosabaOS shell" \
    "chain 3 start" "burn=4160" "chain 2 start" "chain 1 start" \
    "chain 0 start" "chain 1 child=3" "chain 2 child=4" \
    "chain 3 child=5" "fdok= fro" "mem=Hello" \
    "run: exit status 6" "deep denied" "run: exit status 9" \
    "[kernel] back from user program" || rc=1
case "$out" in
    *"deep bottom"*) echo "  unexpected: deep bottom (sanity limit not enforced)"; rc=1 ;;
esac
report "P exec multilevel (chain: depth / status / fd survival / limit)" $rc

echo "== scenario Q: kernel log (dmesg) =="
# Nish の dmesg で起動時の記録 (プールの総数など) が読み
# 返せることと、chain の deep 25 (深さ上限の拒否) のあとに
# 拒否の理由がログに残っていること。カーネルのメッセージは
# 起きた瞬間にコンソールにも出るので、2 回目の dmesg では
# 「run: exit status 9 よりあとに、もう一度その行が出る」
# ことで読み返しを確認する (check_order は順序どおりの
# 出現を見るので、2 回目の出現に当たる)
drive test-q.log 20 <<'EOF'
wait nish>
send \n
wait nish>
send dmesg\n
wait page: pool total
wait nish>
send run /test/chain deep 25\n
wait run: exit status 9
wait nish>
send dmesg\n
wait exec: denied, depth limit: /test/chain
wait nish>
send exit\n
wait [kernel] back from user program
EOF
out=$(strip_ticks < test-q.log)
rc=0
check_order "$out" "Nish, the KosabaOS shell" \
    "$POOL_BANNER" \
    "deep denied" "run: exit status 9" \
    "exec: denied, depth limit: /test/chain" || rc=1
case "$out" in
    *"deep bottom"*) echo "  unexpected: deep bottom (sanity limit not enforced)"; rc=1 ;;
esac
report "Q kernel log (dmesg: boot records + exec denial)" $rc

echo "== scenario R: uptime syscall =="
# uptime が syscall 31 (起動以来のミリ秒) を呼んで、
# (1) 2 回の読みが単調 (減らない)、(2) 500ms の待ちで値が
# その分進む、(3) 起動直後の値が大まかな範囲 (1 時間未満)
# に収まる、ことをプログラム側で判定して "uptime ok" と
# 出す。QEMU の時間は揺れるので絶対値の一致は見ず、
# マーカーの順序と "uptime FAIL" の不在で判定する
drive test-r.log 15 <<'EOF'
wait nish>
send \n
wait nish>
send run uptime\n
wait uptime ok
wait nish>
send exit\n
wait [kernel] back from user program
EOF
out=$(strip_ticks < test-r.log)
rc=0
check_order "$out" "Nish, the KosabaOS shell" \
    "uptime t0=" "uptime t1=" "uptime ok" \
    "[kernel] back from user program" || rc=1
case "$out" in
    *"uptime FAIL"*) echo "  unexpected: uptime FAIL"; rc=1 ;;
esac
report "R uptime (monotonic / advances / sane range)" $rc

echo "== scenario S: wall clock (Goldfish RTC) =="
# カーネルコンソールの 't' キーで壁時計を読む (doc/time.md)。
# Goldfish RTC はホストの時刻 (UTC) を返すので、epoch が
# ホストの現在時刻と大きくずれていないこと、2 回読むと
# 進んでいること、設定は read-only で断られることを見る
host_epoch=$(date -u +%s)
drive test-s.log 20 <<'EOF'
wait nish>
send \n
wait nish>
send exit\n
wait [kernel] back from user program
send t
quiet 0.3
send \n
wait time: kept
sleep 1.2
send t
quiet 0.3
send 2031-02-03 04:05:06\n
wait time: cannot set on this board
EOF
out=$(strip_ticks < test-s.log)
rc=0
# epoch の抽出は check_order より先 (check_order は out を
# 消費してしまうため)
epochs=$(printf '%s' "$out" | grep -o 'epoch [0-9][0-9]*' | awk '{print $2}')
check_order "$out" "time: wall clock 20" "wall: 20" \
    "time: kept" "time: cannot set on this board" || rc=1
e1=$(printf '%s\n' "$epochs" | sed -n 1p)
e2=$(printf '%s\n' "$epochs" | sed -n 2p)
if [ -z "$e1" ] || [ -z "$e2" ]; then
    echo "  missing epoch values (e1=$e1 e2=$e2)"
    rc=1
fi
if [ "$rc" -eq 0 ]; then
    if [ "$e2" -le "$e1" ]; then
        echo "  epoch not advancing: $e1 -> $e2"
        rc=1
    fi
    d=$((e1 - host_epoch))
    [ "$d" -lt 0 ] && d=$((-d))
    if [ "$d" -gt 300 ]; then
        echo "  epoch off host by ${d}s: $e1 vs host $host_epoch"
        rc=1
    fi
fi
report "S wall clock (Goldfish RTC: read / advance / read-only)" $rc

echo "== scenario T: audio syscalls (dummy device) + FP =="
# atest が audio_open(44100, 1) → 既知の列を分けて
# audio_write (300 + 300 + 400 = 1000 サンプル) → audio_close
# し、Nish の dmesg に出る "audio: close" 行の samples と
# fnv がホスト側の期待値と一致すること。開く前の write /
# close、変なチャンネル数、再 open、範囲外ポインタなどの
# -1 系は atest 側が確かめて "atest: ... ok" を出す
# (カーネルのメッセージは起きた瞬間にコンソールにも出る
# ので、"audio: close" 行は atest: done より後 = dmesg での
# 読み返しに当たる出現で照合する)
# あわせて fptest (lp64d) で、ユーザープログラム開始時に
# FPU が有効化されており float / double の四則と変換が
# 実行時の命令として正しく動くことを確認する
expected_fnv=$(python3 -c '
h = 0xcbf29ce484222325
for i in range(1000):
    v = (i * 37 + 11) & 0xFFFF
    for b in (v & 0xFF, v >> 8):
        h ^= b
        h = (h * 0x100000001b3) & 0xFFFFFFFFFFFFFFFF
print("%016x" % h)')
drive test-t.log 22 <<'EOF'
wait nish>
send \n
wait nish>
send run /test/atest\n
wait atest: done
wait nish>
send run /test/fptest\n
wait fptest: done
wait nish>
send dmesg\n
wait audio: close rate=44100
wait nish>
send exit\n
wait [kernel] back from user program
EOF
out=$(strip_ticks < test-t.log)
rc=0
check_order "$out" "Nish, the KosabaOS shell" \
    "atest: errors ok" "atest: open ok" "atest: writes ok" \
    "atest: close ok" "atest: done" \
    "fptest: float ok" "fptest: double ok" "fptest: conv ok" \
    "fptest: done" \
    "audio: close rate=44100 channels=1 samples=1000 fnv=$expected_fnv" || rc=1
case "$out" in
    *"atest: FAIL"*) echo "  unexpected: atest reported FAIL"; rc=1 ;;
    *"fptest: FAIL"*) echo "  unexpected: fptest reported FAIL"; rc=1 ;;
esac
report "T audio syscalls (fnv via dmesg) + FP arithmetic" $rc

echo "== scenario U: ikesu join test (optional) =="
# Ikesu との合流テスト。素材 (Ikesu 側のビルド成果物) が
# あるときだけ有効で、無いときは SKIP (数えない)。
# Nish から ikesu で player.wasm を実行し、test.mp3 の
# デコード結果が参照 PCM と一致すること (dmesg の
# audio: close 行の samples と fnv) を見る。デコードには
# QEMU 上で十数秒かかるので待ちは長めに取る
if [ "$ikesu_have" -eq 0 ]; then
    echo "SKIP: U ikesu join test (materials not found: IKESU_DIR=$IKESU_DIR)"
else
    drive test-u.log 85 <<'EOF'
wait nish>
send \n
wait nish>
send run ikesu /test/player.wasm /test/test.mp3\n
wait nish>
send dmesg\n
wait audio: close rate=44100 channels=1 samples=170496
wait nish>
send exit\n
wait [kernel] back from user program
EOF
    out=$(strip_ticks < test-u.log)
    check_order "$out" "Nish, the KosabaOS shell" \
        "audio: close rate=44100 channels=1 samples=170496 fnv=8aa3e97dbcb30c11"
    report "U ikesu join test (mp3 decode, audio close fnv)" $?
fi

echo "== scenario V: SD write (FAT32 write on ramdisk) =="
# /mnt/sd への書き込み対応 (doc/sd-write-design.md 段3)。
# Nish の write (create + write + close) で /mnt/sd にファイルを
# 作り、cat で開き直して中身が一致すること。サブディレクトリ
# の中への作成と、rm (unlink) してから cat が失敗すること、
# 一覧に新しいファイルが見えることもあわせて見る。
# イメージの中身そのものの検証 (バイト一致・鎖の整合) は
# ホスト側の check_sd_image.py が担う (ここは配線の確認)
drive test-v.log 30 <<'EOF'
wait nish>
send \n
wait nish>
send write /mnt/sd/WTEST.TXT sd-write-check\n
wait wrote /mnt/sd/WTEST.TXT
wait nish>
send nicat /mnt/sd/WTEST.TXT\n
wait sd-write-check
wait nish>
send write /mnt/sd/SUB/W2.TXT inner-write\n
wait wrote /mnt/sd/SUB/W2.TXT
wait nish>
send nicat /mnt/sd/SUB/W2.TXT\n
wait inner-write
wait nish>
send nils /mnt/sd\n
wait WTEST.TXT
wait nish>
send nirm /mnt/sd/WTEST.TXT\n
wait removed /mnt/sd/WTEST.TXT
wait nish>
send nicat /mnt/sd/WTEST.TXT\n
wait nicat: no such file
wait nish>
send exit\n
wait [kernel] back from user program
EOF
out=$(strip_ticks < test-v.log)
check_order "$out" "Nish, the KosabaOS shell" \
    "wrote /mnt/sd/WTEST.TXT" "sd-write-check" \
    "wrote /mnt/sd/SUB/W2.TXT" "inner-write" \
    "WTEST.TXT" "removed /mnt/sd/WTEST.TXT" "nicat: no such file" \
    "[kernel] back from user program"
report "V SD write (create/write/read-back/subdir/unlink)" $?

echo "== scenario AA: SD rmdir =="
# /mnt/sd の rmdir 対応 (doc/sd-write-design.md 追補)。シナリオ名は
# A〜X が埋まり、Y・Z は gfx-windows ブランチが使っているため
# AA から続ける。Nish の mkdir で /mnt/sd にディレクトリを作り、
# 中にファイルがある間は rmdir が断られること、ファイルを
# 消せば rmdir が通り、その後は中身に届かないことを見る。
# イメージの整合そのものはホスト側 (ハーネス +
# check_sd_image.py) が担い、ここは配線の確認
drive test-aa.log 30 <<'EOF'
wait nish>
send \n
wait nish>
send nimkdir /mnt/sd/RDTEST\n
wait created /mnt/sd/RDTEST
wait nish>
send write /mnt/sd/RDTEST/F.TXT in-dir\n
wait wrote /mnt/sd/RDTEST/F.TXT
wait nish>
send nirmdir /mnt/sd/RDTEST\n
wait nirmdir: cannot remove
wait nish>
send nirm /mnt/sd/RDTEST/F.TXT\n
wait removed /mnt/sd/RDTEST/F.TXT
wait nish>
send nirmdir /mnt/sd/RDTEST\n
wait removed /mnt/sd/RDTEST
wait nish>
send nicat /mnt/sd/RDTEST/F.TXT\n
wait nicat: no such file
wait nish>
send exit\n
wait [kernel] back from user program
EOF
out=$(strip_ticks < test-aa.log)
check_order "$out" "Nish, the KosabaOS shell" \
    "created /mnt/sd/RDTEST" "wrote /mnt/sd/RDTEST/F.TXT" \
    "nirmdir: cannot remove" "removed /mnt/sd/RDTEST/F.TXT" \
    "removed /mnt/sd/RDTEST" "nicat: no such file" \
    "[kernel] back from user program"
report "AA SD rmdir (mkdir / non-empty refused / unlink / rmdir)" $?

echo "== scenario W: clock task (scheduler stage 1+2) =="
# スケジューラ段1 (sleep) + 段2 (時計タスクの常駐、
# doc/scheduler-plan.md)。Nish の入力待ち (SYS_GETC の中で
# ブロック) の間に何も送らなくても、時計タスクが約 1 秒
# ごとに sleep から起き続けていることを、ps の起床回数
# (wakes) が増えることと、dmesg の "clock: wake" 記録
# (2 回分以上) で見る。段2 より前は、この待ちの間は
# タイマ割り込みが戻らず tick も止まっていた
drive test-w.log 25 <<'EOF'
wait nish>
send \n
# task 3 が一度起きて wakes= が付くまで待つ
wait nish>
sleep 2.5
send ps\n
wait task 3:
wait nish>
sleep 5
send ps\n
wait task 3:
wait nish>
send dmesg\n
wait clock: wake
wait nish>
send exit\n
wait [kernel] back from user program
EOF
out=$(strip_ticks < test-w.log)
rc=0
check_order "$out" "Nish, the KosabaOS shell" \
    "task 3:" "task 3:" "clock: wake" "clock: wake" || rc=1
# 起床回数は生ログから拾う (check_order は $out を消費する)
wakes=$(tr -d '\000' < test-w.log | grep -ao 'wakes=[0-9][0-9]*' | sed 's/wakes=//')
w1=$(printf '%s\n' "$wakes" | sed -n 1p)
w2=$(printf '%s\n' "$wakes" | sed -n 2p)
if [ -z "$w1" ] || [ -z "$w2" ] || [ $((w2 - w1)) -lt 3 ]; then
    echo "  wakes did not advance enough during input wait: $w1 -> $w2"
    rc=1
fi
report "W clock task (wakes advance during Nish input wait)" $rc

echo "== scenario X: job control (bg jobs) =="
# スケジューラ段3 (doc/jobs-design.md): slow を bg で
# 走らせるとプロンプトが即戻り、走っている間に echo が
# 実行でき、jobs に running と見え、fg が完了まで待つ。
# 終わったジョブは次のプロンプトで Done 通知が出て
# (status=5 のもの)、回収されると jobs は空になる。
# crash のフォルトはそのジョブだけを終わらせ
# (status=-2)、Nish は無事で fg が faulted を報告する。
# uprog は bg では getc で stopped になり、fg して
# 初めて入力が効く。ジョブ 1 と 2 は getty が起動時に
# 起こす常駐 (clock と vtcon) が使うので、
# 利用者のジョブは 3 番から始まる
drive test-x.log 40 <<'EOF'
wait nish>
send \n
wait nish>
send run /test/slow 12 &\n
wait job 3: /test/slow started
wait slow 1/12
send niecho during\n
wait during
wait slow 2/12
send jobs\n
wait /test/slow running
wait nish>
send fg\n
wait slow done
wait nish>
send run /test/slow 2 5 &\n
wait job 3: /test/slow started
wait nish>
sleep 1.5
send niecho poke\n
wait /test/slow done status=5
wait nish>
send jobs\n
wait /sbin/clock sleeping
wait nish>
send run /test/crash &\n
wait job 3: /test/crash started
wait nish>
send niecho alive\n
wait alive
wait nish>
send fg\n
wait fg: program faulted
wait nish>
send run /sbin/uprog &\n
wait hello from user mode!
sleep 0.5
send jobs\n
wait /sbin/uprog stopped
wait nish>
send fg\n
quiet 0.3
send z
quiet 0.3
send q
wait nish>
send run /test/slow 30 &\n
wait job 3: /test/slow started
wait slow 1/30
send nikill %3\n
wait killed job 3
wait nish>
send jobs\n
wait /sbin/clock sleeping
wait nish>
send nikill %3\n
wait nikill: no such job
wait nish>
send exit\n
wait [kernel] back from user program
EOF
out=$(strip_ticks < test-x.log)
check_order "$out" "Nish, the KosabaOS shell" \
    "job 3: /test/slow started" "during" \
    "/test/slow running" "slow done" \
    "/test/slow done status=5" "/sbin/clock sleeping" \
    "job 3: /test/crash started" "alive" \
    "/test/crash done status=-2" "fg: program faulted" \
    "job 3: /sbin/uprog started" "hello from user mode!" \
    "/sbin/uprog stopped" \
    "job 3: /test/slow started" "killed job 3" "/sbin/clock sleeping" \
    "nikill: no such job" \
    "[kernel] back from user program"
report "X job control (bg / jobs / fg / nikill / notice / fault isolation)" $?

echo "== scenario AB: SD exec =="
# /mnt/sd 上の ELF の実行 (doc/sd-exec-design.md)。イメージには
# build.sh が user.elf を UPROG.ELF として取り込んである。
# 絶対パスでの実行と終了ステータスの伝播 (シナリオ K の
# SD 版)、cwd を /mnt/sd に移しての相対名での実行、ELF でない
# ファイルが実行ビット無し (permission denied) で
# 断られることを見る
drive test-ab.log 30 <<'EOF'
wait nish>
send \n
wait nish>
send run /mnt/sd/UPROG.ELF\n
wait hello from user mode!
send e
wait run: exit status 7
wait nish>
send cd /mnt/sd\n
wait nish>
send run UPROG.ELF\n
wait hello from user mode!
send e
wait run: exit status 7
wait nish>
send cd /\n
wait nish>
send run /mnt/sd/HELLO.TXT\n
wait run: permission denied
wait nish>
send exit\n
wait [kernel] back from user program
EOF
out=$(strip_ticks < test-ab.log)
check_order "$out" "Nish, the KosabaOS shell" \
    "hello from user mode!" "run: exit status 7" \
    "hello from user mode!" "run: exit status 7" \
    "run: permission denied" "[kernel] back from user program"
report "AB SD exec (absolute + cwd-relative + non-ELF refused)" $?
echo "== scenario Y: gfx syscalls (drawing, stage A) =="
# 画面表示の段A (doc/gfx-design.md): gdemo が前面で
# gfx_info → clear → rect x2 → text → line を呼び、窓の
# 情報 (前面の内容領域 318x202) をコンソールに出す。
# virt では実描画が無いので、照合は dmesg に残る gfx の
# 要約行 (両環境で同じ形) で行う。実機のピクセル確認は
# 目視の担当 (test-k210.py K18 でシリアル側だけ見る)
drive test-y.log 26 <<'EOF'
wait nish>
send \n
wait nish>
send run /test/gdemo\n
wait gdemo: done
wait nish>
send dmesg\n
wait gfx: line r=0
wait nish>
send nikill %1\n
wait killed job 1
wait nish>
send run /test/gdemo\n
wait gdemo: screen 320x240 win 318x226
wait gdemo: done
wait nish>
send exit\n
wait [kernel] back from user program
EOF
out=$(strip_ticks < test-y.log)
check_order "$out" "Nish, the KosabaOS shell" \
    "gdemo: screen 320x240 win 318x202" "gdemo: done" \
    "gfx: info r=0 win=318x202" \
    "gfx: clear r=0 color=0x0010" \
    "gfx: rect r=0 x=10 y=10 w=120 h=60 color=0xf800" \
    "gfx: rect r=0 x=30 y=30 w=60 h=30 color=0x07e0" \
    "gfx: text r=0 x=10 y=80 \"GDEMO\" scale=2 color=0xffff" \
    "gfx: line r=0 x0=0 y0=100 x1=200 y1=130 color=0x07ff" \
    "killed job 1" \
    "gdemo: screen 320x240 win 318x226" "gdemo: done" \
    "[kernel] back from user program"
report "Y gfx syscalls (info/clear/rect/text/line via dmesg)" $?

echo "== scenario Z: gfx windows (stage B) =="
# 画面表示の段B (doc/gfx-design.md): gjob を 2 本 bg で
# 走らせると、それぞれの窓が開き (open r=3 / r=4。r=1 は
# 常駐の時計、r=2 は vtcon)、両方が自分の窓へ描き続ける
# (rect r=3 / r=4 が両方出る)。
# fg (省略時は一番大きい番号 = ジョブ 4) で持ち主が移ると
# フォーカスが移り (focus r=4)、終わると done → 窓が回収
# され (close r=4)、フォーカスが前面へ戻る (focus r=0)。
# 照合は dmesg の gfx 要約行。ピクセルの見た目は目視の担当
drive test-z.log 30 <<'EOF'
wait nish>
send \n
wait nish>
send run /test/gjob 12 &\n
wait job 3: /test/gjob started
wait nish>
send run /test/gjob 12 &\n
wait job 4: /test/gjob started
wait nish>
send niecho during\n
wait during
wait nish>
send jobs\n
wait /test/gjob running
# fg の focus 記録が rect の記録より後になるよう少し走らせる
wait gjob 4/12
send fg\n
wait nish>
send dmesg\n
wait gfx: focus r=0
wait nish>
send exit\n
wait [kernel] back from user program
EOF
out=$(strip_ticks < test-z.log)
check_order "$out" "Nish, the KosabaOS shell" \
    "job 3: /test/gjob started" "job 4: /test/gjob started" "during" \
    "/test/gjob running" \
    "gfx: open r=3 \"/test/gjob\"" "gfx: open r=4 \"/test/gjob\"" \
    "gfx: rect r=3" "gfx: rect r=4" \
    "gfx: focus r=4" "gfx: done r=4" "gfx: close r=4" \
    "gfx: focus r=0" \
    "[kernel] back from user program"
report "Z gfx windows (open/draw/focus/done/close via dmesg)" $?

echo "== scenario AC: nami player (optional) =="
# nami (音声ファイル再生プレーヤー、doc/nami-design.md) の
# 検証。素材 (userland/nami/build-nami.sh の成果物) があるときだけ
# 有効で、無いときは SKIP (U と同じ扱い)。virt の SD
# イメージに入れた TEST.WAV を `run nami` で再生し、
# dmesg の "audio: close" 行の samples / fnv が、test.wav
# の data チャンクからホストで計算した参照と一致する
# ことで、ファイル→読み→再生の経路を通しで見る
# (音そのものはダミー相手なので対象外)。エラー系
# (無いファイル / WAV でない / MP3 / 引数なし) の表示と
# 終了ステータスも見る。Ikesu 側のステレオ素材
# (st44_128j.mp3) が SD イメージに入っているときは、
# ステレオ MP3 の再生も見る (参照は nami float 化
# (2026-12-29 高速化) 後の実測値: 428544 サンプル /
# fnv b1e339e7a1726ec4。float 化前は f002ac917546f7dd。
# 精度は SNR 85.04dB・最大差3 LSB で確認済み)
if [ "$nami_have" -eq 0 ]; then
    echo "SKIP: AC nami player (materials not found: nami/nami, nami/wavgen)"
else
    ac_expect=$(python3 -c '
import struct
d = open("test.wav", "rb").read()
pos = 12
data = None
while pos + 8 <= len(d):
    cid = d[pos:pos + 4]
    size = struct.unpack("<I", d[pos + 4:pos + 8])[0]
    if cid == b"data":
        data = d[pos + 8:pos + 8 + size]
        break
    pos += 8 + size + (size & 1)
h = 0xcbf29ce484222325
for b in data:
    h ^= b
    h = (h * 0x100000001b3) & 0xFFFFFFFFFFFFFFFF
print(len(data) // 2, "%016x" % h)')
    ac_samples=${ac_expect% *}
    ac_fnv=${ac_expect#* }
    ac_st44=0
    ac_timeout=40
    if [ -f st44.mp3 ]; then
        ac_st44=1
        ac_timeout=75
    fi
    { cat <<'EOF'
wait nish>
send \n
wait nish>
send run nami /mnt/sd/TEST.WAV\n
wait nami: done
wait nish>
send dmesg\n
wait audio: close rate=44100 channels=1
wait nish>
EOF
  if [ "$ac_st44" -eq 1 ]; then cat <<'EOF'
send run nami /mnt/sd/ST44.MP3\n
wait nami: done
wait nish>
send dmesg\n
wait audio: close rate=44100 channels=2
wait nish>
EOF
  fi
  cat <<'EOF'
send run nami /mnt/sd/NOPE.WAV\n
wait run: exit status 1
wait nish>
send run nami /mnt/sd/HELLO.TXT\n
wait run: exit status 4
wait nish>
send write /mnt/sd/FAKE.MP3 ID3-notreal\n
wait wrote /mnt/sd/FAKE.MP3
wait nish>
send run nami /mnt/sd/FAKE.MP3\n
wait run: exit status 4
wait nish>
send run nami\n
wait run: exit status 2
wait nish>
send exit\n
wait [kernel] back from user program
EOF
} | drive test-ac.log $ac_timeout
    out=$(strip_ticks < test-ac.log)
    if [ "$ac_st44" -eq 1 ]; then
        check_order "$out" "Nish, the KosabaOS shell" \
            "nami: /mnt/sd/TEST.WAV" \
            "nami: 44100 Hz mono, $ac_samples samples (2 s)" \
            "nami: done" \
            "audio: close rate=44100 channels=1 samples=$ac_samples fnv=$ac_fnv" \
            "nami: /mnt/sd/ST44.MP3" \
            "nami: 44100 Hz stereo (mp3)" \
            "nami: done" \
            "audio: close rate=44100 channels=2 samples=428544 fnv=b1e339e7a1726ec4" \
            "nami: cannot open /mnt/sd/NOPE.WAV" "run: exit status 1" \
            "nami: unknown format" "run: exit status 4" \
            "wrote /mnt/sd/FAKE.MP3" \
            "nami: mp3 has no frames" "run: exit status 4" \
            "usage: nami <file>" "run: exit status 2"
    else
        check_order "$out" "Nish, the KosabaOS shell" \
            "nami: /mnt/sd/TEST.WAV" \
            "nami: 44100 Hz mono, $ac_samples samples (2 s)" \
            "nami: done" \
            "audio: close rate=44100 channels=1 samples=$ac_samples fnv=$ac_fnv" \
            "nami: cannot open /mnt/sd/NOPE.WAV" "run: exit status 1" \
            "nami: unknown format" "run: exit status 4" \
            "wrote /mnt/sd/FAKE.MP3" \
            "nami: mp3 has no frames" "run: exit status 4" \
            "usage: nami <file>" "run: exit status 2"
    fi
    report "AC nami player (wav playback fnv + error statuses)" $?
fi

echo "== scenario AD: screensaver (user program) =="
# スクリーンセーバー (doc/screensaver-design.md) の検証。
# 閾値を差し替えたビルド (SAVER_TEST: 4 秒) が要るので、
# このシナリオ専用にビルドし直して 2 つのセッションで
# 見る (通常ビルドは最後に戻す)。OS は検出と合図だけで、
# 表示は saver。起動はコンソールへ出さず、遷移は
# klog の "saver: on" / "saver: off" だけに残る。
# virt には LCD が無いので、照合はその klog 行
# (両環境で同じ形) の順序と有無で行う:
#   セッション 1: Nish の入力待ちで無入力を続けると
#     シェルが saver を起こす。コンソールに合図は
#     出ないので、閾値 (4 秒) と Nish の見回り (1 秒)
#     を十分超える間を置いてから復帰入力を送り、
#     dmesg に "saver: on" → "saver: off" の順で
#     残ることを見る (起こっていなければ on も off も
#     出ないので、確認の強さは変わらない)。あわせて
#     コンソールに "saver: start" が出ていないことも
#     数える。復帰のキーは saver が console_ungetc
#     (58) で押し戻すので、dmesg そのものを復帰入力
#     として送る (先頭の d が飲まれずに実行されれば、
#     dmesg の出力に "saver: off" が現れる)
#   セッション 2: bg ジョブが走っている間は合図が出ない
#     (dmesg を実行中に読んで、"saver: on" が 1 件も
#     無いことを数える)
if ! (cd "$REPO" && SAVER_TEST=1 BUILD_NO_RUN=1 ./build.sh "$ARCH") \
        > build-test-ad.log 2>&1; then
    echo "FAIL: build for AD (see build-test-ad.log)"
    report "AD screensaver (user program, dmesg order)" 1
else
    drive test-ad1.log 34 <<'EOF'
wait nish>
send \n
wait nish>
sleep 8
send dmesg\n
wait saver: off
wait nish>
send exit\n
wait [kernel] back from user program
EOF
    out=$(strip_ticks < test-ad1.log)
    rc=0
    check_order "$out" "Nish, the KosabaOS shell" \
        "saver: on" "saver: off" || rc=1
    n_start=$(printf '%s' "$out" | grep -ac 'saver: start' || true)
    if [ "$n_start" -ne 0 ]; then
        echo "  console: saver: start x$n_start (want 0)"
        rc=1
    fi
    drive test-ad2.log 48 <<'EOF'
wait nish>
send \n
wait nish>
send run /test/slow 80 &\n
wait job 3: /test/slow started
wait nish>
sleep 13
send dmesg\n
wait nish>
send fg\n
wait slow done
wait nish>
send exit\n
wait [kernel] back from user program
EOF
    out=$(strip_ticks < test-ad2.log)
    n_on=$(printf '%s' "$out" | grep -ac 'saver: on' || true)
    check_order "$out" "job 3: /test/slow started" "slow done" || rc=1
    if [ "$n_on" -ne 0 ]; then
        echo "  during job: saver on x$n_on (want 0)"
        rc=1
    fi
    report "AD screensaver (user program, dmesg order)" $rc
    # 通常ビルドに戻す (以後の利用にテスト閾値を残さない)
    (cd "$REPO" && BUILD_NO_RUN=1 ./build.sh "$ARCH") > build-test.log 2>&1 || true
fi

echo "== scenario AE: perf counters =="
# perf が syscall 33 (性能カウンタ読み) を呼んで、
# 100 万回のループの前後で (1) サイクル数が進む、(2) 命令数
# がループ回数以上増える、(3) 単調 (減らない)、(4) 不正な
# 種類には -1、をプログラム側で判定して "perf ok" と出す
# (詳細は perf.c)。カウンタはマシン全体の通算なので
# 絶対値は見ず、マーカーの順序と "perf FAIL" の不在で判定
drive test-ae.log 15 <<'EOF'
wait nish>
send \n
wait nish>
send run perf\n
wait perf ok
wait nish>
send exit\n
wait [kernel] back from user program
EOF
out=$(strip_ticks < test-ae.log)
rc=0
check_order "$out" "Nish, the KosabaOS shell" \
    "perf cycles=" "perf ok" \
    "[kernel] back from user program" || rc=1
case "$out" in
    *"perf FAIL"*) echo "  unexpected: perf FAIL"; rc=1 ;;
esac
report "AE perf counters (advance / monotonic / bad kind)" $rc

echo "== scenario AF: seek + positioned write =="
# seek が syscall 17 (lseek) と位置指定 write を、
# RAM FS と SD (FAT) の両方で試す: 途中への上書き (大きさ
# 不変)、終端より後ろへの書き込み (間は 0 埋め)、読み側の
# ランダムアクセス、エラー系 (負になる seek と不正な基準
# は -1 で位置不変) をプログラム側で判定して "seek ok" と
# 出す (詳細は seek.c)。マーカーの順序と "seek FAIL" の
# 不在で判定する
drive test-af.log 15 <<'EOF'
wait nish>
send \n
wait nish>
send run /test/seek\n
wait seek ok
wait nish>
send exit\n
wait [kernel] back from user program
EOF
out=$(strip_ticks < test-af.log)
rc=0
check_order "$out" "Nish, the KosabaOS shell" \
    "seek ram ok" "seek sd ok" "seek ok" \
    "[kernel] back from user program" || rc=1
case "$out" in
    *"seek FAIL"*) echo "  unexpected: seek FAIL"; rc=1 ;;
esac
report "AF seek + positioned write (ram + sd)" $rc

echo "== scenario AG: ima status display =="
# ima が引数の単語を大文字化して折り返し、gfx_text で
# 前面窓に描く (詳細は ima.c / doc/ima-design.md。シナリオ
# AF は fs-seek ブランチが使っているので、こちらは AG)。
# virt では実描画が無いので、ima が出す行と dmesg の
# gfx text ログ (描いた文字列と scale) で判定する
drive test-ag.log 15 <<'EOF'
wait nish>
send \n
wait nish>
send run ima fs-seek \\n seek merge\n
wait ima: done
wait nish>
send dmesg\n
wait "SEEK MERGE" scale=4
wait nish>
send exit\n
wait [kernel] back from user program
EOF
out=$(strip_ticks < test-ag.log)
rc=0
check_order "$out" "Nish, the KosabaOS shell" \
    "ima: FS-SEEK" "ima: SEEK MERGE" "ima: done" \
    '"FS-SEEK" scale=4' '"SEEK MERGE" scale=4' || rc=1
report "AG ima status display (wrap / uppercase / gfx text)" $rc

echo "== scenario AH: oled boot display =="
# 起動時に oled_bootstrap が SSD1315 を初期化して
# "KOSABAOS / OLED OK" を出す (doc/oled-design.md)。
# virt の I2C はダミー (常に成功) なので、klog の
# oled 行を dmesg で判定する。実機でモジュールが無い
# ときは "oled: no ack" になる (そちらは K27 の領分外)
drive test-ah.log 15 <<'EOF'
wait nish>
send \n
wait nish>
send dmesg\n
wait oled: text "OLED OK"
wait nish>
send exit\n
wait [kernel] back from user program
EOF
out=$(strip_ticks < test-ah.log)
rc=0
check_order "$out" "Nish, the KosabaOS shell" \
    "oled: init ok" 'oled: text "KOSABAOS"' 'oled: text "OLED OK"' || rc=1
report "AH oled boot display (init + text via dmesg)" $rc

echo "== scenario AI: oled_text syscall =="
# oled が syscall 48 で文字列を OLED に出す
# (doc/oled-design.md)。virt では klog の oled text 行と
# コンソールの "oled: done" で判定する
drive test-ai.log 15 <<'EOF'
wait nish>
send \n
wait nish>
send run oled hello \\n new display\n
wait oled: done
wait nish>
send dmesg\n
wait oled: text "new display"
wait nish>
send exit\n
wait [kernel] back from user program
EOF
out=$(strip_ticks < test-ai.log)
rc=0
check_order "$out" "Nish, the KosabaOS shell" \
    "oled: done" 'oled: text "hello"' 'oled: text "new display"' || rc=1
report "AI oled_text syscall (oled via dmesg)" $rc

echo "== scenario AJ: misaligned access =="
# misalign が境界にそろっていない ld / sd などを実行し、
# 値が正しく読み書きできるかを確認する (詳細は misalign.c /
# doc/trap-recovery-design.md。AH / AI は oled ブランチの
# シナリオで、マージ後に間に来るのでこちらは AJ)。
# virt (QEMU) は misaligned を許容するので素通りが正解。
# K210 では M シムのエミュレーションが効く (実機は K28)
drive test-aj.log 15 <<'EOF'
wait nish>
send \n
wait nish>
send run /test/misalign\n
wait misalign ok
wait nish>
send exit\n
wait [kernel] back from user program
EOF
out=$(strip_ticks < test-aj.log)
rc=0
check_order "$out" "Nish, the KosabaOS shell" \
    "misalign ok" || rc=1
report "AJ misaligned access (emulation smoke)" $rc

echo "== scenario AK: unemulatable trap (forwarding) =="
# badinsn が違法命令を実行する。virt では最初から S へ
# 届き、K210 では段2 の転送で届く。どちらでも落ちるのは
# プログラムだけで、Nish が生きて次のプログラムを実行
# できることを確認する ("SURVIVED" が出たら通り抜けて
# いて失敗。詳細は doc/trap-recovery-design.md)
drive test-ak.log 15 <<'EOF'
wait nish>
send \n
wait nish>
send run /test/badinsn\n
wait user program fault
wait nish>
send run /test/misalign\n
wait misalign ok
wait nish>
send exit\n
wait [kernel] back from user program
EOF
out=$(strip_ticks < test-ak.log)
rc=0
check_order "$out" "Nish, the KosabaOS shell" \
    "badinsn: before" "user program fault" "misalign ok" || rc=1
case "$out" in *SURVIVED*) rc=1;; esac
report "AK unemulatable trap (program dies, shell survives)" $rc

echo "== scenario AL: serial file receive (recv) =="
# recv がコンソールからフレーム列を受けて /mnt/sd へ書く。
# 送信ストリームは recv/mkstream.py が作る (重複フレーム
# と CRC 不正 + 再送を 1 回ずつ混ぜてある)。受け側の
# 印字する DONE の size/fnv が送った payload と一致
# することと、最初の ACK (0x06 0x00) が生ログに出る
# ことを見る (doc/recv-design.md)
if [ "$recv_have" -eq 1 ]; then
    python3 "$REPO/userland/apps/recv/mkstream.py" > test-al-stream.bin 2> test-al-expect.txt
    exp_size=$(sed -n 's/.*size=\([0-9]*\).*/\1/p' test-al-expect.txt)
    exp_fnv=$(sed -n 's/.*fnv=\([0-9a-f]*\).*/\1/p' test-al-expect.txt)
    # このシナリオだけ -nographic を使わない: -nographic の
    # stdio mux は Ctrl-A (0x01) をエスケープとして食べて
    # しまい、プロトコルの SOH が届かない (実機の UART には
    # 無い、QEMU 側だけの都合)。-serial stdio を素で使う
    drive test-al.log 20 -display none -serial stdio -monitor none <<'EOF'
wait nish>
send \n
wait nish>
send run recv TEST.BIN\n
wait RECV1 READY
sendfile test-al-stream.bin
wait RECV1 DONE
wait nish>
send nils /mnt/sd\n
wait TEST.BIN
wait nish>
EOF
    out=$(strip_ticks < test-al.log)
    rc=0
    check_order "$out" "RECV1 READY" \
        "RECV1 DONE size=$exp_size fnv=$exp_fnv" "TEST.BIN" || rc=1
    python3 -c "import sys; sys.exit(0 if b'\x06\x00' in open('test-al.log','rb').read() else 1)" || rc=1
    report "AL serial file receive (recv)" $rc
else
    echo "SKIP: AL (no recv materials)"
fi

echo "== scenario AM: hart1 heartbeat (SMP stage 1) =="
# -smp 2 で起動し、hart1 が SBI HSM で起きてハートビート
# が増え続けることを ps で見る (doc/smp-design.md 段1)。
# 他のシナリオは従来どおり -smp 1 (hart が無い場合は
# "not started" の 1 行だけで起動が続くことも含む)
drive test-am.log 20 -smp 2 <<'EOF'
wait nish>
send \n
wait nish>
send ps\n
wait hart1: alive=1 beat=
wait nish>
sleep 1.5
send ps\n
wait hart1: alive=1 beat=
wait nish>
EOF
out=$(strip_ticks < test-am.log)
rc=0
echo "$out" | grep -q "smp: hart1 start requested" || rc=1
b1=$(echo "$out" | grep -oE "hart1: alive=1 beat=[0-9]+" | head -1 | grep -oE "[0-9]+$")
b2=$(echo "$out" | grep -oE "hart1: alive=1 beat=[0-9]+" | tail -1 | grep -oE "[0-9]+$")
[ -n "$b1" ] && [ -n "$b2" ] && [ "$b2" -gt "$b1" ] || rc=1
report "AM hart1 heartbeat (SMP stage 1)" $rc

echo "== scenario AN: task/runner cpu accounting (ps) =="
# ps (SYS_TASKS) の行に cpu= が付き、走者の行 (pid N) が
# 名前・状態つきで出ること。値はタイミング依存なので
# 形だけを見る (doc/top-design.md 段1)
drive test-an.log 20 <<'EOF'
wait nish>
send \n
wait nish>
send run /test/slow 20 &\n
wait job 3: /test/slow started
wait slow 1/20
sleep 2
send ps\n
wait /test/slow running
wait nish>
sleep 0.7
send ps\n
wait /test/slow running
wait nish>
EOF
out=$(strip_ticks < test-an.log)
rc=0
echo "$out" | grep -Eq "task 3: (sleeping|ready) wakes=[0-9]+ cpu=[0-9]+" || rc=1
echo "$out" | grep -Eq "pid [0-9]+: nish (running|input) cpu=[0-9]+ ppid=[0-9]+" || rc=1
echo "$out" | grep -Eq "pid [0-9]+: /test/slow running cpu=[0-9]+ ppid=[0-9]+ job=3" || rc=1
report "AN task/runner cpu accounting (ps)" $rc

echo "== scenario AO: sleep_ms + getc timeout (top stage 2) =="
# nap が sleep_ms で寝て、経過がほぼ回数×500ms に
# なること。bg では ps に sleeping と出ること。keywait
# .elf が入力なしで getc タイムアウトを数えること
# (doc/top-design.md 段2)
drive test-ao.log 25 <<'EOF'
wait nish>
send \n
wait nish>
send run /test/nap 4 &\n
wait job 3: /test/nap started
wait nish>
sleep 0.8
send ps\n
wait nap sleeping
wait nish>
wait nap: elapsed
send run /test/nap 1\n
wait nap done
wait nish>
send run /test/keywait 2\n
wait keywait done
wait nish>
EOF
out=$(strip_ticks < test-ao.log)
rc=0
echo "$out" | grep -Eq "run 3: /test/nap sleeping cpu=[0-9]+" || rc=1
echo "$out" | grep -Eq "nap: elapsed (19|20|21)[0-9][0-9]" || rc=1
echo "$out" | grep -Eq "nap: elapsed [45][0-9][0-9]" || rc=1
echo "$out" | grep -q "nap done" || rc=1
echo "$out" | grep -q "keywait timeout 1/2" || rc=1
echo "$out" | grep -q "keywait done" || rc=1
report "AO sleep_ms + getc timeout" $rc

echo "== scenario AP: top monitor (stage 3) =="
# top が SYS_TASKS を回数分描き直し、各行に %CPU を
# 付けて終わること。裏で slow を走らせ、run 行に
# % が付くことも見る (doc/top-design.md 段3)
drive test-ap.log 25 <<'EOF'
wait nish>
send \n
wait nish>
send run /test/slow 30 &\n
wait job 3: /test/slow started
wait nish>
send run top 3\n
wait top - up
wait top - up
wait top - up
wait nish>
send niecho top-done\n
wait top-done
wait nish>
EOF
out=$(strip_ticks < test-ap.log)
rc=0
frames=$(echo "$out" | grep -c "top - up")
[ "$frames" -ge 3 ] || rc=1
echo "$out" | grep -Eq "run 3: /test/slow running cpu=[0-9]+ +[0-9]+\.[0-9]%" || rc=1
echo "$out" | grep -q "top-done" || rc=1
report "AP top monitor" $rc


echo "== scenario AQ: audio volume (syscall 50 / vol) =="
# 音量シフトの照会・設定が vol 経由ででき、値が
# プログラムをまたいでカーネルに残ること。不正な引数は
# 使い方 + ステータス 2 (doc/audio-driver-design.md 追補)
drive test-aq.log 30 <<'EOF'
wait nish>
send \n
wait nish>
send run vol\n
wait vol: shift=1 (1/2)
wait nish>
send run vol 3\n
wait vol: shift=3 (1/8)
wait nish>
send run vol\n
wait vol: shift=3 (1/8)
wait nish>
send run vol mute\n
wait vol: shift=5 (mute)
wait nish>
send run vol\n
wait vol: shift=5 (mute)
wait nish>
send run vol 1\n
wait vol: shift=1 (1/2)
wait nish>
send run vol 9\n
wait run: exit status 2
wait nish>
EOF
out=$(strip_ticks < test-aq.log)
rc=0
echo "$out" | grep -q "vol: shift=1 (1/2)" || rc=1
echo "$out" | grep -q "vol: shift=3 (1/8)" || rc=1
echo "$out" | grep -q "vol: shift=5 (mute)" || rc=1
echo "$out" | grep -q "usage: vol \[0-5\]" || rc=1
echo "$out" | grep -q "run: exit status 2" || rc=1
report "AQ audio volume" $rc

echo "== scenario AR: console output destination (syscall 54) =="
# `vt lcd` の後は putc が LCD キューへ行き、シリアルには
# 出ない。`vt serial` で戻すと再び出る。LCD 行きの文字は
# 55 の drain でしか回収できないので、ここでは「シリアルに
# 出ないこと」と「戻した後に出ること」だけを見る (vtcon
# が来たら drain 側も足す)
drive test-ar.log 20 <<'EOF'
wait nish>
send \n
wait nish>
send vt lcd\n
quiet 0.3
send niecho lcd-hidden\n
quiet 0.3
send vt serial\n
quiet 0.3
send niecho serial-shown\n
wait serial-shown
wait nish>
send vt\n
wait vt: serial
wait nish>
send exit\n
wait [kernel] back from user program
EOF
out=$(strip_ticks < test-ar.log)
rc=0
echo "$out" | grep -q "lcd-hidden" && rc=1
echo "$out" | grep -q "serial-shown" || rc=1
echo "$out" | grep -q "vt: serial" || rc=1
report "AR console output destination" $rc

echo "== scenario AS: vtcon drains the LCD queue (vtcon) =="
# getty が vtcon をスタートアップで起こし、LCD 期間に
# キューへ入った出力を drain すること。virt では LCD の絵が
# 見えないので、serial に戻ったときの "vtcon: drained <n>"
# (n > 0) を観測の口にする。起動・診断の行はコンソールに
# 出ずカーネルログ側にあるので、dmesg で読んで数える
# (1 回だけ = 起動時にコンソールへ出ていない証拠も兼ねる)。
# 絵そのものの確認は実機 (W5)
drive test-as.log 20 <<'EOF'
wait nish>
send \n
wait nish>
send jobs\n
wait vtcon
wait nish>
send vt lcd\n
quiet 0.3
send niecho vtcon-check\n
sleep 1.5
send vt serial\n
wait nish>
sleep 0.5
send dmesg\n
wait vtcon: drained
wait nish>
send exit\n
wait [kernel] back from user program
EOF
out=$(strip_ticks < test-as.log)
rc=0
[ "$(echo "$out" | grep -c "vtcon: start")" -eq 1 ] || rc=1
echo "$out" | grep -q "vtcon" || rc=1
echo "$out" | grep -q "^vtcon-check" && rc=1
echo "$out" | grep -q "^nish> echo vtcon-check" && rc=1
echo "$out" | grep -Eq "vtcon: drained [1-9][0-9]*" || rc=1
report "AS vtcon drains the LCD queue" $rc

echo "== scenario AT: getty brings the session up lcd-front (W3) =="
# /etc/VTFRONT があると、getty が行き先を両方 (2) にしてから
# Nish を起こす。流れ: マーカー作成 → exit でカーネル
# コンソールへ → 's' で getty 再起動。シリアルにも出続ける
# こと (保守路) と、LCD 側へも届くこと (vtcon の drained)
# と、lcd front の記録が再起動時の 1 回だけなことを見る。
# 起動・診断の行はカーネルログ側なので dmesg で読む
drive test-at.log 25 <<'EOF'
wait nish>
send \n
wait nish>
send write /etc/VTFRONT x\n
wait wrote /etc/VTFRONT
wait nish>
send exit\n
wait [kernel] back from user program
send s
wait nish>
send niecho at-front-check\n
wait at-front-check
wait nish>
send vt serial\n
wait nish>
sleep 1.5
send dmesg\n
wait vtcon: drained
wait nish>
send exit\n
wait [kernel] back from user program
EOF
out=$(strip_ticks < test-at.log)
rc=0
[ "$(echo "$out" | grep -c "getty: lcd front")" -eq 1 ] || rc=1
echo "$out" | grep -q "at-front-check" || rc=1
echo "$out" | grep -Eq "vtcon: drained [1-9][0-9]*" || rc=1
report "AT getty lcd front" $rc

echo "== scenario AU: ed line editor (W4) =="
# run ed で /mnt/sd にファイルを作り、a で 2 行書いて w で保存、
# cat で中身を見る。再度開いて 1d で 1 行目を消して保存し、
# cat で残りだけになることを回数で見る (入力エコー + cat の
# 出現回数: hello ed は 2 回、second line は 3 回のはず)
drive test-au.log 30 <<'EOF'
wait nish>
send \n
wait nish>
send run ed /mnt/sd/EDTEST.TXT\n
wait ed: new file
send a\n
quiet 0.2
send hello ed\n
wait hello ed
send second line\n
wait second line
send .\n
quiet 0.2
send w\n
quiet 0.2
send q\n
wait nish>
send nicat /mnt/sd/EDTEST.TXT\n
wait second line
wait nish>
send run ed /mnt/sd/EDTEST.TXT\n
quiet 0.3
send 1d\n
quiet 0.2
send w\n
quiet 0.2
send q\n
wait nish>
send nicat /mnt/sd/EDTEST.TXT\n
wait second line
wait nish>
send exit\n
wait [kernel] back from user program
EOF
out=$(strip_ticks < test-au.log)
rc=0
echo "$out" | grep -q "ed: new file" || rc=1
[ "$(echo "$out" | grep -c "hello ed")" -eq 2 ] || rc=1
[ "$(echo "$out" | grep -c "second line")" -eq 3 ] || rc=1
report "AU ed line editor" $rc

echo "== scenario AV: pointer events (WM stage 1) =="
# ptr を起動し、UART にマウスのデバイスフレーム
# (0xFF, ボタン, dx, dy) を流す。先行バイトは UTF-8 に
# 現れない 0xF5〜0xFF の帯 (かつては 0x80 で、日本語入力が
# 食われていた。シナリオ BE 参照)。
# ポインタは中央 (160, 120)
# から始まるので、dx=10, dy=5 で move 170 125、ボタン 2 で
# btn 2 170 125 が出るはず。フレームのバイトは 8 進で送る
# (dash の printf でも効く \0ooo 形式)。
# 注意: ボタンに 0x01 は使えない。QEMU -nographic の
# mux が Ctrl-A (0x01) をエスケープとして次の 1 バイト
# ごと飲み込むため (実機の UART では普通のバイト)
drive test-av.log 25 <<'EOF'
wait nish>
send \n
wait nish>
send run ptr\n
wait ptr: start
send \377\000\012\005
wait ptr: move 170 125
send \377\002\000\000
wait ptr: btn 2 170 125
send q\n
wait ptr: done
wait nish>
send exit\n
wait [kernel] back from user program
EOF
out=$(strip_ticks < test-av.log)
rc=0
check_order "$out" "ptr: start" \
    "ptr: move 170 125" "ptr: btn 2 170 125" "ptr: done" || rc=1
report "AV pointer events" $rc

echo "== scenario AW: oled_line syscall (screen layer stage 2) =="
# oled line が syscall 56 で 1 行だけ描く
# (doc/screen-layer-design.md 段2)。virt では klog の
# oled line 行とコンソールの "oled: line done" で判定する
drive test-aw.log 15 <<'EOF'
wait nish>
send \n
wait nish>
send run oled line 2 hello line\n
wait oled: line done
wait nish>
send dmesg\n
wait oled: line 2 "hello line"
wait nish>
send exit\n
wait [kernel] back from user program
EOF
out=$(strip_ticks < test-aw.log)
rc=0
check_order "$out" "Nish, the KosabaOS shell" \
    "oled: line done" 'oled: line 2 "hello line"' || rc=1
report "AW oled_line syscall (oled via dmesg)" $rc

echo "== scenario AY: virtio-blk persistence =="
# virtio-blk (kernel/boards/virt/virtio_blk.c): ホスト側のイメージ
# ファイルを /mnt/sd として見せ、書いたファイルが再起動を
# またいで残ることを見る。ドライブを付けない他のシナリオ
# では ramdisk に落ちる (従来どおり)。イメージはビルドが
# 作った sd.img の写しを使う
cp sd.img test-vblk.img
drive test-ay1.log 15 -drive file=test-vblk.img,format=raw,if=none,id=vblk0 -device virtio-blk-device,drive=vblk0 <<'EOF'
wait nish>
send \n
wait nish>
send write /mnt/sd/PERSIST.TXT vblk-persist-check\n
wait wrote /mnt/sd/PERSIST.TXT
wait nish>
send exit\n
wait [kernel] back from user program
EOF
drive test-ay2.log 15 -drive file=test-vblk.img,format=raw,if=none,id=vblk0 -device virtio-blk-device,drive=vblk0 <<'EOF'
wait nish>
send \n
wait nish>
send nicat /mnt/sd/PERSIST.TXT\n
wait vblk-persist-check
wait nish>
send exit\n
wait [kernel] back from user program
EOF
out1=$(strip_ticks < test-ay1.log)
out2=$(strip_ticks < test-ay2.log)
rc=0
check_order "$out1" "virtio-blk:" "wrote /mnt/sd/PERSIST.TXT" || rc=1
check_order "$out2" "virtio-blk:" "vblk-persist-check" || rc=1
report "AY virtio-blk persistence (write, reboot, read back)" $rc

echo "== scenario AZ: oledcon drains the queue (OLED front) =="
# /etc/OLEDCON があると、getty が vtcon の代わりに
# oledcon を起こして行き先を両方 (2) にする (AT の
# OLED 版)。virt では OLED の絵が見えないので、serial に
# 戻ったときの "oledcon: drained <n>" (n > 0) を観測の
# 口にする。起動・診断の行はカーネルログ側なので dmesg で
# 読む。あわせて、OLED 前面の起動では vtcon が起きない
# こと (drain する常駐は 1 つだけ) を数える:
# "vtcon: start" はマーカー作成前の初回起動の 1 回だけ
drive test-az.log 25 <<'EOF'
wait nish>
send \n
wait nish>
send write /etc/OLEDCON x\n
wait wrote /etc/OLEDCON
wait nish>
send exit\n
wait [kernel] back from user program
send s
wait nish>
send niecho az-oled-check\n
wait az-oled-check
wait nish>
send vt serial\n
wait nish>
sleep 1.5
send dmesg\n
wait oledcon: drained
wait nish>
send exit\n
wait [kernel] back from user program
EOF
out=$(strip_ticks < test-az.log)
rc=0
[ "$(echo "$out" | grep -c "getty: oled front")" -eq 1 ] || rc=1
echo "$out" | grep -q "oledcon: start" || rc=1
[ "$(echo "$out" | grep -c "vtcon: start")" -eq 1 ] || rc=1
echo "$out" | grep -q "az-oled-check" || rc=1
echo "$out" | grep -Eq "oledcon: drained [1-9][0-9]*" || rc=1
report "AZ oledcon drains the queue (OLED front)" $rc

echo "== scenario BA: standard fd + dup2/fd_kind (stderr stage 1) =="
# fdtest が標準 fd (0/1/2) の初期値と種類、write(2) の
# コンソール出力、open の 3 番からの割り当て、dup2 で fd 1 を
# ファイルへ向ける形 (write(1) と putc がファイルへ、write(2)
# はコンソールに残る)、exec した子への fd 0/1/2 の引き継ぎ、
# fd 0 をファイルへ向けた getc、エラー系をプログラム側で
# 判定する (詳細は fdtest.c、doc/stderr-design.md 段1)。
# 最後に read(0) で "ping" を受け取るので、起動後に送る。
# マーカーの順序と "fdtest FAIL" の不在で判定する
drive test-ba.log 20 <<'EOF'
wait nish>
send \n
wait nish>
send run /test/fdtest\n
wait fdtest child stderr
send ping\n
wait fdtest ok
wait nish>
send exit\n
wait [kernel] back from user program
EOF
out=$(strip_ticks < test-ba.log)
rc=0
check_order "$out" "Nish, the KosabaOS shell" \
    "fdtest stderr ok" "fdtest redirect ok" \
    "fdtest child stderr" "fdtest stdin: ping" \
    "fdtest ok" "[kernel] back from user program" || rc=1
case "$out" in
    *"fdtest FAIL"*) echo "  unexpected: fdtest FAIL"; rc=1 ;;
esac
report "BA standard fd + dup2/fd_kind (stderr stage 1)" $rc

echo "== scenario BB: anonymous mmap/munmap (heap stage 1) =="
# mmaptest が匿名 mmap の確保と読み書き、ゼロ埋め、
# munmap 後の VA 再利用 (first-fit)、エラー系 (長さ 0・
# shared 指定・未知の flags・領域超過・開始アドレスでない
# munmap・長さ違い)、段あたり 16 件の上限、mmap 領域の
# バッファを syscall に渡す形、exec した子との独立
# (子は空の表で始まり親の模様が見えず、親の模様は残る) を
# プログラム側で判定する (詳細は mmaptest.c、
# doc/heap-design.md 段1)。マーカーの順序と
# "mmaptest FAIL" の不在で判定する
drive test-bb.log 20 <<'EOF'
wait nish>
send \n
wait nish>
send run /test/mmaptest\n
wait mmaptest ok
wait nish>
send exit\n
wait [kernel] back from user program
EOF
out=$(strip_ticks < test-bb.log)
rc=0
check_order "$out" "Nish, the KosabaOS shell" \
    "mmaptest alloc ok" "mmaptest reuse ok" \
    "mmaptest errors ok" "mmaptest limit ok" \
    "mmaptest buf ok" "mmaptest child ok" \
    "mmaptest ok" "[kernel] back from user program" || rc=1
case "$out" in
    *"mmaptest FAIL"*) echo "  unexpected: mmaptest FAIL"; rc=1 ;;
esac
report "BB anonymous mmap/munmap (heap stage 1)" $rc

echo "== scenario BC: Nish redirection (stderr stage 2) =="
# redirtest は fd 1 へ "redir-out"、fd 2 へ "redir-err" を
# 出す。> で stdout がファイルへ入り stderr はコンソールに
# 残ること、2> で逆になること、>> で追記されること、
# < で stdin がファイルから来ること、複数指定・くっついた
# 形 (>file)・ジョブ起動 (&) でも効くこと、開けない先では
# エラーになって実行されないことを見る
# (doc/stderr-design.md 段2)。コンソールに出た回数を数える:
# redir-out は cat の読み戻しとリダイレクト無しの分だけ、
# redir-err はコンソールに残った分と cat の読み戻しだけ。
# 打ち込んだコマンド行自体にはどちらの文字列も含まれない
drive test-bc.log 60 <<'EOF'
wait nish>
send \n
wait nish>
send run /test/redirtest > bc-out.txt\n
wait redir-err
wait nish>
send nicat bc-out.txt\n
wait redir-out
wait nish>
send run /test/redirtest 2> bc-err.txt\n
wait redir-out
wait nish>
send nicat bc-err.txt\n
wait redir-err
wait nish>
send run /test/redirtest >> bc-out.txt\n
wait redir-err
wait nish>
send nicat bc-out.txt\n
wait redir-out
wait redir-out
wait nish>
send write bc-in.txt hello-stdin\n
wait wrote bc-in.txt
wait nish>
send run /test/redirtest in < bc-in.txt\n
wait redir-in: hello-stdin
wait nish>
send run /test/redirtest > bc-both.txt 2> bc-both-err.txt\n
wait nish>
send nicat bc-both.txt\n
wait redir-out
wait nish>
send nicat bc-both-err.txt\n
wait redir-err
wait nish>
send run /test/redirtest >bc-att.txt\n
wait redir-err
wait nish>
send nicat bc-att.txt\n
wait redir-out
wait nish>
send run /test/redirtest > bc-bg.txt &\n
wait redir-err
quiet 0.3
send nicat bc-bg.txt\n
wait redir-out
wait nish>
send run /test/redirtest < bc-none.txt\n
wait run: cannot open bc-none.txt
wait nish>
send run /test/redirtest > /no-dir/bc.txt\n
wait run: cannot open /no-dir/bc.txt
wait nish>
send niecho bc-done\n
wait bc-done
wait nish>
send exit\n
wait [kernel] back from user program
EOF
out=$(strip_ticks < test-bc.log)
rc=0
check_order "$out" "Nish, the KosabaOS shell" \
    "redir-err" "redir-out" \
    "redir-in: hello-stdin" \
    "run: cannot open bc-none.txt" \
    "run: cannot open /no-dir/bc.txt" \
    "bc-done" "[kernel] back from user program" || rc=1
# check_order は $out を消費しながら進めるので読み直す
out=$(strip_ticks < test-bc.log)
# redir-out: cat bc-out (1) + 2> 実行のコンソール (1) +
# 追記後の cat bc-out (2) + < 実行のコンソール (1) +
# cat bc-both (1) + cat bc-att (1) + cat bc-bg (1) = 8
[ "$(echo "$out" | grep -c "redir-out")" -eq 8 ] || rc=1
# redir-err: > 実行のコンソール (1) + cat bc-err (1) +
# >> 実行のコンソール (1) + < 実行のコンソール (1) +
# cat bc-both-err (1) + >bc-att 実行のコンソール (1) +
# ジョブ実行のコンソール (1) = 7
[ "$(echo "$out" | grep -c "redir-err")" -eq 7 ] || rc=1
report "BC Nish redirection > >> 2> < (stderr stage 2)" $rc

echo "== scenario BD: host bridge absent on QEMU (uux) =="
# ホストブリッジ (syscall 59、doc/host-bridge-design.md 段1)
# は Wasm デモのエミュレータにだけ在るデバイス。本物の
# QEMU では起動時プローブが access fault を受け止めて
# 不在と記録し、uux はその旨を出して正常に終わること、
# カーネルが落ちないことを見る
drive test-bd.log 30 <<'EOF'
wait nish>
send \n
wait nish>
send run uux wiki KosabaOS\n
wait uux: host bridge not available
wait nish>
send run uux\n
wait usage: uux
wait nish>
send niecho bd-done\n
wait bd-done
wait nish>
send exit\n
wait [kernel] back from user program
EOF
out=$(strip_ticks < test-bd.log)
rc=0
check_order "$out" "bridge: host bridge absent" \
    "Nish, the KosabaOS shell" \
    "uux: host bridge not available" \
    "usage: uux" \
    "bd-done" "[kernel] back from user program" || rc=1
report "BD host bridge absent on QEMU (uux, stage 1)" $rc

echo "== scenario BE: UTF-8 input through Nish =="
# デバイスフレームの先行バイトを 0x80 から UTF-8 に
# 現れない 0xFF へ移したので、日本語のバイト列が
# Nish まで届く。echo の出力、ファイルへの書き込みと
# 読み戻し、バックスペースと ← がマルチバイト文字を
# 途中で切らないことを見る
drive test-be.log 30 <<'EOF'
wait nish>
send \n
wait nish>
send niecho 富士山\n
wait nish>
send write memo.txt 桜の花\n
wait nish>
send nicat memo.txt\n
wait nish>
send niecho 富士山岳\177\n
wait nish>
send niecho 山\033[D富\n
wait nish>
send niecho be-done\n
wait be-done
wait nish>
send exit\n
wait [kernel] back from user program
EOF
out=$(strip_ticks < test-be.log)
rc=0
# 富士山だけの行が 2 本 (1 回目の niecho 出力と、
# 岳をバックスペースで消した niecho 出力)。
# 1 バイトだけ消す作りだと 2 本目は壊れたバイト列になる
[ "$(echo "$out" | grep -ac '^富士山$')" -eq 2 ] || rc=1
# 桜の花は write の入力行と cat の出力で 2 回
[ "$(echo "$out" | grep -ac '桜の花')" -eq 2 ] || rc=1
# ← で山の前に戻って富を挿入した結果が富山の行になる
[ "$(echo "$out" | grep -ac '^富山$')" -eq 1 ] || rc=1
check_order "$out" "Nish, the KosabaOS shell" \
    "be-done" "[kernel] back from user program" || rc=1
report "BE UTF-8 input through Nish" $rc

echo "== scenario BF: FAT read position cache (fattest) =="
# chain_read が毎回先頭から FAT の鎖をたどり直すと、逐次
# 読みでも位置に比例して遅くなる (nami の後半の遅れの
# 主因)。読み位置のクラスタを fat_file に覚える対策の
# 正しさを fattest で見る: 1 MiB の模様ファイルの
# 逐次読み・前方/後方 seek・読み直し・EOF またぎ・
# dup2 の複製からの読みを全部照合する。逐次読みの
# 命令数も fattest seq 行に出る (効き目の物差し)
drive test-bf.log 60 <<'EOF'
wait nish>
send \n
wait nish>
send run /test/fattest\n
wait fattest ok
wait nish>
send niecho bf-done\n
wait bf-done
wait nish>
send exit\n
wait [kernel] back from user program
EOF
out=$(strip_ticks < test-bf.log)
rc=0
check_order "$out" "Nish, the KosabaOS shell" \
    "fattest seq cycles=" "fattest ok" \
    "bf-done" "[kernel] back from user program" || rc=1
case "$out" in
    *"fattest FAIL"*) echo "  unexpected: fattest FAIL"; rc=1 ;;
esac
report "BF FAT read position cache (fattest)" $rc

echo "== scenario BG: fnv command (fnv) =="
# fnv がファイルの FNV-1a-64 とサイズを出す。期待値は
# hello.txt の中身 (fs.c の固定文字列、82 バイト) から
# ホスト側で独立に計算したもの。複数ファイル指定、存在
# しないファイル (エラー行 + 終了ステータス 1)、引数なし
# (usage + 終了ステータス 2) も見る。Nish は終了ステータス
# が 0 でないときだけ "run: exit status N" を出す
if [ "$fnv_have" -eq 1 ]; then
    drive test-bg.log 30 <<'EOF'
wait nish>
send \n
wait nish>
send run fnv hello.txt hello.txt\n
wait fnv=fd855bfc24090793 size=82 hello.txt
wait nish>
send run fnv no-such.txt\n
wait fnv: cannot open no-such.txt
wait run: exit status 1
wait nish>
send run fnv\n
wait usage: fnv <path> [path ...]
wait run: exit status 2
wait nish>
send exit\n
wait [kernel] back from user program
EOF
    out=$(strip_ticks < test-bg.log)
    rc=0
    check_order "$out" "Nish, the KosabaOS shell" \
        "fnv=fd855bfc24090793 size=82 hello.txt" \
        "fnv=fd855bfc24090793 size=82 hello.txt" \
        "fnv: cannot open no-such.txt" \
        "run: exit status 1" \
        "usage: fnv <path> [path ...]" \
        "run: exit status 2" \
        "[kernel] back from user program" || rc=1
    report "BG fnv command (fnv)" $rc
else
    echo "SKIP: BG (no fnv materials)"
fi

echo "== scenario BH: kernel version (boot log + uname) =="
# ブートログに version: 行が出て、uname が
# kernel_version syscall (35) で同じ文字列を出すこと。
# 番号とハッシュ自体は環境依存 (dirty の有無も含む) なので、
# 形式 (番号+build.<ビルド番号> + 括弧内の 7 桁 16 進、
# -dirty 付き可、または unknown) と両者の一致だけを見る
drive test-bh.log 30 <<'EOF'
wait nish>
send \n
wait nish>
send run uname\n
wait KosabaOS
wait nish>
send exit\n
wait [kernel] back from user program
EOF
out=$(strip_ticks < test-bh.log)
rc=0
boot_ver=$(echo "$out" | sed -n 's/^version: KosabaOS //p' | head -1 | tr -d '\r')
uname_ver=$(echo "$out" | sed -n 's/^KosabaOS //p' | head -1 | tr -d '\r')
echo "  boot version: $boot_ver / uname: $uname_ver"
case "$boot_ver" in
    unknown+build.unknown\ \(unknown\)) ;;
    [0-9]*.[0-9]*.[0-9]*+build.[0-9]*\ \([0-9a-f][0-9a-f][0-9a-f][0-9a-f][0-9a-f][0-9a-f][0-9a-f]\)) ;;
    [0-9]*.[0-9]*.[0-9]*+build.[0-9]*\ \([0-9a-f][0-9a-f][0-9a-f][0-9a-f][0-9a-f][0-9a-f][0-9a-f]-dirty\)) ;;
    *) echo "  unexpected version format: $boot_ver"; rc=1 ;;
esac
[ -n "$boot_ver" ] && [ "$boot_ver" = "$uname_ver" ] || rc=1
check_order "$out" "hello from KosabaOS" \
    "version: KosabaOS" "Nish, the KosabaOS shell" \
    "[kernel] back from user program" || rc=1
report "BH kernel version (boot log + uname)" $rc

echo "== scenario BI: sh-style command resolution (no run, no .elf) =="
# 組み込みでない名前は実行ファイルとして探す: cwd →
# /bin → /mnt/sd の順、各場所で名前そのまま → 名前.elf。
# run なし・.elf なしの実行、cwd を移した先からの
# /bin へのフォールバック、/mnt/sd 上の 8.3 名 (BIUNAME.ELF) への小文字での
# 到達、リダイレクト、& 起動、見つからない名前の
# エラー、組み込みの優先 (niecho.elf があっても niecho は
# 組み込み)、run 形式の互換 (run uname / run uname)
# を見る。使うプログラムは常時埋め込まれる uname / copy /
# slow だけなので素材に依存しない
drive test-bi.log 60 <<'EOF'
wait nish>
send \n
wait nish>
send uname\n
wait KosabaOS
wait nish>
send nimkdir bi\n
wait nish>
send cd bi\n
wait nish>
send uname\n
wait KosabaOS
wait nish>
send cd /\n
wait nish>
send copy /bin/uname /mnt/sd/BIUNAME.ELF\n
wait copied
wait nish>
send cd bi\n
wait nish>
send biuname\n
wait KosabaOS
wait nish>
send cd /\n
wait nish>
send uname > bi-out.txt\n
wait nish>
send nicat bi-out.txt\n
wait KosabaOS
wait nish>
send /test/slow &\n
wait started
wait nish>
send fg\n
wait slow done
wait nish>
send nosuchcmd\n
wait nosuchcmd: command not found
wait nish>
send copy /bin/uname niecho.elf\n
wait copied
wait nish>
send niecho bi-builtin\n
wait bi-builtin
wait nish>
send run uname\n
wait KosabaOS
wait nish>
send run uname\n
wait KosabaOS
wait nish>
send niecho bi-done\n
wait bi-done
wait nish>
send exit\n
wait [kernel] back from user program
EOF
out=$(strip_ticks < test-bi.log)
rc=0
# uname の出力は裸・cwd 移動後・/mnt/sd 経由・リダイレクト
# 読み戻し・run 形式 x2 の計 6 回出るはず
[ "$(echo "$out" | grep -ac '^KosabaOS ')" -ge 6 ] || rc=1
# 組み込み niecho が優先されれば bi-builtin だけの行が出る
# (niecho.elf が実行されると KosabaOS の行になる)
[ "$(echo "$out" | grep -ac '^bi-builtin$')" -eq 1 ] || rc=1
check_order "$out" "Nish, the KosabaOS shell" \
    "job " "slow started" "slow done" \
    "nosuchcmd: command not found" \
    "bi-done" "[kernel] back from user program" || rc=1
report "BI sh-style command resolution (no run, no .elf)" $rc

echo "== scenario BJ: execute bit + chmod (mode) =="
# ファイルのモード (実行ビット、doc/syscalls.md のモードの
# 節)。ls の * 印、実行ビット無しの permission denied、
# copy で作ったファイル (既定は実行ビット無し) を
# chmod +x / -x / 8進で切り替えること、SD では拡張子
# .ELF だけが実行可能で chmod は断られることを見る。
# 素材に依存しない uname / copy だけで構成する
drive test-bj.log 60 <<'EOF'
wait nish>
send \n
wait nish>
send nils /bin\n
wait uname*
wait nish>
send hello.txt\n
wait hello.txt: permission denied
wait nish>
send copy /bin/uname bjprog\n
wait copied
wait nish>
send bjprog\n
wait bjprog: permission denied
wait nish>
send nichmod +x bjprog\n
wait nish>
send bjprog\n
wait KosabaOS
wait nish>
send nichmod -x bjprog\n
wait nish>
send bjprog\n
wait bjprog: permission denied
wait nish>
send nichmod 755 bjprog\n
wait nish>
send bjprog\n
wait KosabaOS
wait nish>
send copy /bin/uname /mnt/sd/BJPROG\n
wait copied
wait nish>
send run /mnt/sd/BJPROG\n
wait run: permission denied
wait nish>
send copy /bin/uname /mnt/sd/BJPROG.ELF\n
wait copied
wait nish>
send run /mnt/sd/BJPROG.ELF\n
wait KosabaOS
wait nish>
send nichmod +x /mnt/sd/BJPROG\n
wait nichmod: cannot change mode
wait nish>
send nils /mnt/sd\n
wait BJPROG.ELF*
wait nish>
send niecho bj-done\n
wait bj-done
wait nish>
send exit\n
wait [kernel] back from user program
EOF
out=$(strip_ticks < test-bj.log)
rc=0
# ls で hello.txt に * が付いていないこと
case "$out" in
    *"hello.txt*"*) echo "  unexpected: hello.txt* in ls"; rc=1 ;;
esac
check_order "$out" "Nish, the KosabaOS shell" \
    "uname*" "hello.txt: permission denied" \
    "bjprog: permission denied" "KosabaOS" \
    "bjprog: permission denied" "KosabaOS" \
    "run: permission denied" "KosabaOS" \
    "nichmod: cannot change mode" "BJPROG.ELF*" \
    "bj-done" "[kernel] back from user program" || rc=1
report "BJ execute bit + chmod (mode)" $rc

echo "== scenario BK: quiet startup log (klog_write) =="
# 常駐ジョブ (clock/vtcon) と getty の起動行はコンソールに
# 出ず、カーネルログにだけ残ること。dmesg で 1 回だけ
# 現れることで両方を見る (起動時にコンソールへ出ていれば
# 2 回になる)。プロンプトが出た時点で常駐の初期化が
# 済んでいること (getty が待ってから Nish を起こす) も
# jobs の表示で確かめる
drive test-bk.log 20 <<'EOF'
wait nish>
send \n
wait nish>
send jobs\n
wait /sbin/clock
wait /sbin/vtcon
wait nish>
send dmesg\n
wait getty: start
wait clock: start
wait vtcon: start
wait nish>
send exit\n
wait [kernel] back from user program
EOF
out=$(strip_ticks < test-bk.log)
rc=0
[ "$(echo "$out" | grep -c "getty: start")" -eq 1 ] || rc=1
[ "$(echo "$out" | grep -c "clock: start")" -eq 1 ] || rc=1
[ "$(echo "$out" | grep -c "vtcon: start")" -eq 1 ] || rc=1
report "BK quiet startup log (klog_write)" $rc

echo "== scenario BL: WM stage 2 (fb_claim/fb_flush) =="
# ウィンドウマネージャ段2 (doc/wm-design.md 案B)。
# wm once が desktop を描いて fb_flush し、終了で claim
# が自動解放されること。wm をジョブで握らせた間は
# 二重 claim が断られ、カーネル gfx の実描画が抑止
# されること (gdemo の clear 要約行に (fb owned) の印)。
# nikill で解放され、再び wm once と抑止なしの gdemo が
# 通ること。描画内容は fb_flush の FNV (ホスト側で
# 独立計算した期待値) で照合する
drive test-bl.log 60 <<'EOF'
wait nish>
send \n
wait nish>
send wm once\n
wait wm: desktop drawn
wait nish>
send wm &\n
wait wm: desktop drawn
send \n
wait nish>
send wm once\n
wait wm: fb claim failed
wait nish>
send /test/gdemo\n
wait gdemo: done
wait nish>
send nikill %3\n
wait killed job 3
wait nish>
send wm once\n
wait wm: desktop drawn
wait nish>
send /test/gdemo\n
wait gdemo: done
wait nish>
send dmesg\n
wait gfx: fb flush
wait nish>
send exit\n
wait [kernel] back from user program
EOF
out=$(strip_ticks < test-bl.log)
rc=0
[ "$(echo "$out" | grep -c "wm: desktop drawn")" -eq 3 ] || rc=1
[ "$(echo "$out" | grep -c "wm: fb claim failed")" -eq 1 ] || rc=1
[ "$(echo "$out" | grep -c "gfx: fb flush .*fnv=18522b3e70de61f9")" -eq 3 ] || rc=1
[ "$(echo "$out" | grep -c "gfx: fb claim denied")" -eq 1 ] || rc=1
[ "$(echo "$out" | grep -c "gfx: fb release")" -eq 3 ] || rc=1
[ "$(echo "$out" | grep -c "gfx: clear r=0 color=0x0010 (fb owned)")" -eq 1 ] || rc=1
[ "$(echo "$out" | grep -c "gfx: clear r=0 color=0x0010")" -eq 2 ] || rc=1
check_order "$out" "Nish, the KosabaOS shell" \
    "wm: desktop drawn" "wm: fb claim failed" \
    "gdemo: done" "killed job 3" "wm: desktop drawn" \
    "gdemo: done" "[kernel] back from user program" || rc=1
report "BL WM stage 2 (fb_claim/fb_flush)" $rc


echo "== scenario BM: /dev device files stage 1 =="
# デバイスファイル段1 (doc/dev-design.md)。ls /dev に
# console / null / zero が出て、ls / の末尾に dev/ と
# etc/ が見えること。devtest が zero の有限読み、null の
# 終端と捨て書き、console のアクセス方式と fd_kind、
# 逆向き操作と予約名操作の -1 を確かめること。Nish の
# リダイレクトが /dev 配下では書き専用 open になり、
# > /dev/null で stdout が消え、2> /dev/null で stderr
# が消え、> /dev/console ではコンソールへ出ること。
# cd /dev して相対名でもリダイレクトできること。
# /dev/null の実行は permission denied になること
drive test-bm.log 60 <<'EOF'
wait nish>
send nils /dev\n
wait console
wait null
wait zero
wait nish>
send nils /\n
wait dev/
wait etc/
wait nish>
send nicat /dev/null\n
wait nish>
send /test/devtest\n
wait devtest console
wait devtest ok
wait nish>
send /test/redirtest > /dev/null\n
wait redir-err
wait nish>
send /test/redirtest 2> /dev/null\n
wait redir-out
wait nish>
send /test/redirtest > /dev/console\n
wait redir-out
wait redir-err
wait nish>
send /test/redirtest >> /dev/null\n
wait redir-err
wait nish>
send cd /dev\n
wait nish>
send nipwd\n
wait /dev
wait nish>
send /test/redirtest > null\n
wait redir-err
wait nish>
send cd ..\n
wait nish>
send /dev/null\n
wait permission denied
wait nish>
send nimkdir /dev/x\n
wait mkdir: cannot create
wait nish>
send nirm /dev/null\n
wait rm: cannot remove
wait nish>
send nichmod +x /dev/null\n
wait nichmod: cannot change mode
wait nish>
send exit\n
wait [kernel] back from user program
EOF
out=$(strip_ticks < test-bm.log)
rc=0
[ "$(echo "$out" | grep -c "devtest ok")" -eq 1 ] || rc=1
case "$out" in *"devtest FAIL"*) echo "  unexpected: devtest FAIL"; rc=1 ;; esac
# redir-out は 2> /dev/null と > /dev/console の 2 回だけ
# (> /dev/null、>> /dev/null、相対 > null では消える)
[ "$(echo "$out" | grep -c "^redir-out$")" -eq 2 ] || rc=1
# redir-err は > /dev/null、> /dev/console、>> /dev/null、
# 相対 > null の 4 回 (2> /dev/null では消える)
[ "$(echo "$out" | grep -c "^redir-err$")" -eq 4 ] || rc=1
check_order "$out" "console" "null" "zero" "mnt/" "tmp/" \
    "dev/" "etc/" "usr/" \
    "devtest ok" "permission denied" \
    "[kernel] back from user program" || rc=1
report "BM /dev device files stage 1" $rc

echo "== scenario BN: program layout (/bin /sbin /test) =="
# 埋め込みプログラムの配置整理 (2026-12-15)。ルートの
# ls は hello.txt とディレクトリだけになり、普段使う
# コマンドは /bin から裸で打て、起動・常駐系 (/sbin)
# とテスト用 (/test) は裸では見つからず、パス指定で
# 打てること。cd /test すれば cwd 検索で裸でも打てる
drive test-bn.log 60 <<'EOF'
wait nish>
send \n
wait nish>
send nils /\n
wait hello.txt
wait bin/
wait sbin/
wait test/
wait mnt/
wait tmp/
wait dev/
wait etc/
wait usr/
wait nish>
send nils /bin\n
wait nish*
wait uptime*
wait uname*
wait nish>
send uname\n
wait KosabaOS
wait nish>
send uptime\n
wait uptime ok
wait nish>
send clock\n
wait clock: command not found
wait nish>
send fdtest\n
wait fdtest: command not found
wait nish>
send /test/fdtest\n
wait fdtest child stderr
send ping\n
wait fdtest ok
wait nish>
send cd /test\n
wait nish>
send devtest\n
wait devtest ok
wait nish>
send cd /\n
wait nish>
send niecho bn-done\n
wait bn-done
wait nish>
send exit\n
wait [kernel] back from user program
EOF
out=$(strip_ticks < test-bn.log)
rc=0
check_order "$out" "hello.txt" "bin/" "sbin/" "test/" \
    "mnt/" "tmp/" "dev/" "etc/" "usr/" "nish*" "uptime*" "uname*" \
    "clock: command not found" \
    "fdtest: command not found" "fdtest ok" "devtest ok" \
    "bn-done" "[kernel] back from user program" || rc=1
report "BN program layout (/bin /sbin /test)" $rc


echo "== scenario BO: kfs stage 0 (VFS + readonly /usr) =="
# kfs 段0 (doc/kosaba-fs-design.md)。/usr は FAT 上の
# KOSABA.IMG (kfs 1.0) を読み専用で付け、ls / man /
# コマンド実行が従来どおり動くこと。名前は大文字小文字を
# 区別し、別名 (.ELF) は無い。/usr への書き込み・削除は
# 失敗し、マウント中の KOSABA.IMG 自身も消せないこと。
# ディスクが無い ramdisk では ls / に usr/ が見えて配下は
# 失敗し、man は見つからないこと
if ! python3 "$REPO/tools/image/make_rootfs.py" --arch "$ARCH" > test-bo-rootfs.log 2>&1; then
    echo "  rootfs image generation failed (see test-bo-rootfs.log)"
    report "BO kfs stage 0 (VFS + readonly /usr)" 1
else
cp rootfs.img test-rootfs.img
drive test-bo1.log 30 <<'EOF'
wait nish>
send nils /\n
wait hello.txt
wait dev/
wait etc/
wait usr/
wait nish>
send nils /usr\n
wait nils: no such directory
wait nish>
send man wm\n
wait man: command not found
wait nish>
send niecho bo-nodisk\n
wait bo-nodisk
wait nish>
send exit\n
wait [kernel] back from user program
EOF
drive test-bo2.log 60 -drive file=test-rootfs.img,format=raw,if=none,id=vblk0 -device virtio-blk-device,drive=vblk0 <<'EOF'
wait [kfs] /usr mounted (kfs 1.0, readonly
wait nish>
send nils /\n
wait usr/
wait nish>
send nils /usr\n
wait MANIFEST.TXT
wait VERSION.TXT
wait bin/
wait sbin/
wait share/
wait test/
wait nish>
send nils /usr/bin\n
wait man*
wait wm*
wait nish>
send nils /usr/share/man\n
wait fnv.md
wait wm.md
wait nish>
send man wm\n
wait wm - window manager
wait ## Synopsis
wait nish>
send man nosuchpage\n
wait man: no manual entry for nosuchpage
wait nish>
send nicat /usr/VERSION.TXT\n
wait kfs-version: 1.0
wait nish>
send nicat /usr/share/man/WM.MD\n
wait nicat: no such file
wait nish>
send nils /mnt/sd\n
wait ETC/
wait KOSABA.IMG
wait nish>
send /usr/bin/wm once\n
wait wm: desktop drawn
wait nish>
send /usr/test/redirtest\n
wait redir-out
wait redir-err
wait nish>
send cd /usr/bin\n
wait nish>
send nipwd\n
wait /usr/bin
wait nish>
send cd ../..\n
wait nish>
send nipwd\n
wait nish>
send nimkdir /usr\n
wait mkdir: cannot create
wait nish>
send nirm /usr\n
wait rm: cannot remove
wait nish>
send write /usr/bin/uname not-an-elf\n
wait write: cannot create
wait nish>
send /usr/bin/uname\n
wait KosabaOS
wait nish>
send nirm /usr/share/man/fnv.md\n
wait rm: cannot remove
wait nish>
send nicat /usr/share/man/fnv.md\n
wait fnv - FNV-1a-64
wait nish>
send nirm /mnt/sd/KOSABA.IMG\n
wait rm: cannot remove
wait nish>
send write /mnt/sd/kosaba.img x\n
wait write: cannot create
wait nish>
send man wm\n
wait wm - window manager
wait nish>
send niecho bo-done\n
wait bo-done
wait nish>
send exit\n
wait [kernel] back from user program
EOF
out1=$(strip_ticks < test-bo1.log)
out2=$(strip_ticks < test-bo2.log)
rc=0
check_order "$out1" "hello.txt" "mnt/" "tmp/" "dev/" "etc/" "usr/" \
    "nils: no such directory" "man: command not found" \
    "bo-nodisk" "[kernel] back from user program" || rc=1
check_order "$out2" "[kfs] /usr mounted (kfs 1.0, readonly" \
    "usr/" "MANIFEST.TXT" "bin/" "man*" "wm*" \
    "wm - window manager" \
    "man: no manual entry for nosuchpage" "kfs-version: 1.0" \
    "nicat: no such file" "wm: desktop drawn" "redir-out" \
    "/usr/bin" "mkdir: cannot create" "rm: cannot remove" \
    "write: cannot create" "KosabaOS" \
    "bo-done" "[kernel] back from user program" || rc=1
report "BO kfs stage 0 (VFS + readonly /usr)" $rc
fi

echo "== scenario BP: paint (mouse input + fb_claim) =="
# お絵描き paint (doc/wasm-display-design.md 段4 の入力接続)。
# マウスのデバイスフレーム (0xFF, ボタン, dx, dy) で移動と
# ボタン押下を送り、キーで色替えして、q で終了すること。
# 描画そのものは fb_flush の要約行が dmesg に複数残ることで
# 確かめる (画素の照合は Node ハーネスの領分)。ボタンに
# 0x01 は使えない (シナリオ AV の注意書き参照) ので 2 を使う
drive test-bp.log 30 <<'EOF'
wait nish>
send \n
wait nish>
send paint\n
wait paint: start
send \377\000\012\005
send \377\002\000\000
send \377\002\024\000
send \377\000\000\000
send 2
send \377\002\000\000
send \377\002\000\024
send \377\000\000\000
send c
send q
wait paint: done
wait nish>
send dmesg\n
wait gfx: fb flush
wait nish>
send niecho bp-done\n
wait bp-done
wait nish>
send exit\n
wait [kernel] back from user program
EOF
out=$(strip_ticks < test-bp.log)
rc=0
[ "$(echo "$out" | grep -c "gfx: fb flush")" -ge 3 ] || rc=1
[ "$(echo "$out" | grep -c "gfx: fb claim denied")" -eq 0 ] || rc=1
check_order "$out" "paint: start" "paint: done" \
    "bp-done" "[kernel] back from user program" || rc=1
report "BP paint (mouse input + fb_claim)" $rc

echo "== scenario BQ: stat syscalls (fstat/stat) =="
# stat 系 syscall (64 / 65、doc/stat-design.md 段1)。
# stattest が RAM・/dev・標準 fd・閉じた fd・無いパス・
# flags・位置不変・書き込み中 FAT の現在の大きさを確かめ、
# rootfs 付きでは kfs の実モード・uid/gid・inode も見る
if ! python3 "$REPO/tools/image/make_rootfs.py" --arch "$ARCH" > test-bq-rootfs.log 2>&1; then
    echo "  rootfs image generation failed (see test-bq-rootfs.log)"
    report "BQ stat syscalls (fstat/stat)" 1
else
cp rootfs.img test-rootfs.img
drive test-bq1.log 30 <<'EOF'
wait nish>
send /test/stattest\n
wait stattest ok
wait nish>
send niecho bq-nodisk\n
wait bq-nodisk
wait nish>
send exit\n
wait [kernel] back from user program
EOF
drive test-bq2.log 60 -drive file=test-rootfs.img,format=raw,if=none,id=vblk0 -device virtio-blk-device,drive=vblk0 <<'EOF'
wait nish>
send /test/stattest\n
wait stattest rootfs ok
wait stattest ok
wait nish>
send niecho bq-done\n
wait bq-done
wait nish>
send exit\n
wait [kernel] back from user program
EOF
out=$(strip_ticks < test-bq1.log; strip_ticks < test-bq2.log)
rc=0
[ "$(echo "$out" | grep -c "stattest ok")" -eq 2 ] || rc=1
[ "$(echo "$out" | grep -c "stattest rootfs ok")" -eq 1 ] || rc=1
case "$out" in *"stattest FAIL"*) echo "  unexpected: stattest FAIL"; rc=1 ;; esac
check_order "$out" "stattest ok" "bq-nodisk" \
    "stattest rootfs ok" "bq-done" \
    "[kernel] back from user program" || rc=1
report "BQ stat syscalls (fstat/stat)" $rc
fi

echo "== scenario BR: namespace (/mnt/sd, /etc, /tmp) =="
# 名前空間整理 (doc/namespace-design.md、移行期間 0)。
# ルートは bin / sbin / test / mnt / tmp の実体と
# dev / etc / usr の合成で、/mnt の下に sd が合成され、
# 旧入口 /sd は無く、/tmp に書けて、幹 (/mnt・/tmp) と
# /mnt 直下は守られること。/etc は ramdisk の ETC/ を指す
drive test-br.log 60 <<'EOF'
wait nish>
send \n
wait nish>
send nils /\n
wait hello.txt
wait mnt/
wait tmp/
wait dev/
wait etc/
wait usr/
wait nish>
send nils /mnt\n
wait sd/
wait nish>
send nils /mnt/sd\n
wait HELLO.TXT
wait SUB/
wait ETC/
wait nish>
send nils /etc\n
wait nish>
send nils /sd\n
wait nils: no such directory
wait nish>
send write /tmp/br.txt br-tmp\n
wait wrote /tmp/br.txt
wait nish>
send nicat /tmp/br.txt\n
wait br-tmp
wait nish>
send nimkdir /mnt/x\n
wait mkdir: cannot create
wait nish>
send write /mnt/x y\n
wait write: cannot create
wait nish>
send nirm /tmp\n
wait rm: cannot remove
wait nish>
send nichmod +x /tmp\n
wait nichmod: cannot change mode
wait nish>
send cd /mnt/sd\n
wait nish>
send nipwd\n
wait /mnt/sd
wait nish>
send cd ../..\n
wait nish>
send nipwd\n
wait nish>
send niecho br-done\n
wait br-done
wait nish>
send exit\n
wait [kernel] back from user program
EOF
out=$(strip_ticks < test-br.log)
rc=0
check_order "$out" "hello.txt" "mnt/" "tmp/" "dev/" "etc/" \
    "usr/" "sd/" "HELLO.TXT" "SUB/" "ETC/" \
    "nils: no such directory" "br-tmp" \
    "mkdir: cannot create" "rm: cannot remove" \
    "nichmod: cannot change mode" "/mnt/sd" "br-done" \
    "[kernel] back from user program" || rc=1
report "BR namespace (/mnt/sd, /etc, /tmp)" $rc

echo "== scenario BS: pipe + Nish pipeline (pipe stage 0) =="
# パイプ (pipe 67、doc/pipe-design.md 段0)。pipetest の
# 自己確認 (作成・fd_kind/fstat・dup2 参照数・EOF・
# 読み手不在)、容量 4096 を超える流れ、読み手が先に
# 終わる形、終了ステータスは最後の段、リダイレクトとの
# 組み合わせ、構文エラーで起動しないこと、ジョブ枠不足、
# 背景パイプライン、常駐ジョブの生存を見る。
# rootfs 付きでは man pipe / man nish と、IwaC 素材が
# ある環境では cat hello.txt | wc も見る
drive test-bs1.log 60 <<'EOF'
wait nish>
send /test/pipetest\n
wait pipetest ok
wait nish>
send /test/pipetest gen 100000 | /test/pipetest sink\n
wait sink 100000 12492401
wait nish>
send /test/pipetest gen 100000 | /test/pipetest head1\n
wait head1 10
wait nish>
send /test/pipetest gen 5 | /test/pipetest fail\n
wait exit status 7
wait nish>
send set\n
wait verbose jobs off
wait nish>
send set -v\n
wait verbose jobs on
wait nish>
send /test/pipetest gen 5 | /test/pipetest sink\n
wait job: done /test/pipetest status=0
wait nish>
send set +v\n
wait verbose jobs off
wait nish>
send /test/nap 1 &\n
wait started
wait nish>
sleep 2
send niecho bs-bg-check\n
wait bs-bg-check
wait done status=0
wait nish>
send fg 3\n
wait nish>
send /test/pipetest gen 5 2> bs-err.txt | /test/pipetest sink\n
wait sink 5 10
wait nish>
send /test/pipetest gen 5 | /test/pipetest sink > bs-out.txt\n
wait nish>
send nicat bs-out.txt\n
wait sink 5 10
wait nish>
send | /test/pipetest sink\n
wait pipeline: empty stage
wait nish>
send /test/pipetest gen 5 |\n
wait pipeline: empty stage
wait nish>
send /test/pipetest gen 5 || /test/pipetest sink\n
wait pipeline: || is not supported
wait nish>
send echo x | /test/pipetest sink\n
wait echo: command not found
wait nish>
send /test/pipetest gen 5 | /test/pipetest sink | /test/pipetest sink\n
wait pipeline: only 2 stages for now
wait nish>
send /test/nap 4 &\n
wait started
wait nish>
send /test/pipetest gen 5 | /test/pipetest sink\n
wait pipeline: no free job slot
wait nish>
send nikill %3\n
wait killed job 3
wait nish>
send /test/pipetest gen 5 | /test/pipetest sink &\n
wait sink 5 10
send jobs\n
wait /sbin/clock
wait /sbin/vtcon
wait nish>
send niecho bs-done\n
wait bs-done
wait nish>
send exit\n
wait [kernel] back from user program
EOF
out=$(strip_ticks < test-bs1.log)
rc=0
case "$out" in *"pipetest FAIL"*) echo "  unexpected: pipetest FAIL"; rc=1 ;; esac
# job: done は set -v 中のパイプライン2段分だけ。
# 既定の前面・パイプラインでは出ず、背景ジョブの完了通知
# (job N: ... done status=0) は既定でも出る
job_done_count=$(printf '%s' "$out" | grep -o "job: done" | wc -l)
[ "$job_done_count" -eq 2 ] || rc=1
check_order "$out" "pipetest ok" "sink 100000 12492401" \
    "head1 10" "exit status 7" "verbose jobs off" \
    "verbose jobs on" "job: done /test/pipetest status=0" \
    "job: done /test/pipetest status=0" "verbose jobs off" \
    "done status=0" "sink 5 10" \
    "pipeline: empty stage" "pipeline: || is not supported" \
    "echo: command not found" \
    "pipeline: only 2 stages for now" \
    "pipeline: no free job slot" "killed job 3" \
    "/sbin/clock" "/sbin/vtcon" "bs-done" \
    "[kernel] back from user program" || rc=1
if ! python3 "$REPO/tools/image/make_rootfs.py" --arch "$ARCH" > test-bs-rootfs.log 2>&1; then
    echo "  rootfs image generation failed (see test-bs-rootfs.log)"
    rc=1
else
cp rootfs.img test-rootfs.img
drive test-bs2.log 60 -drive file=test-rootfs.img,format=raw,if=none,id=vblk0 -device virtio-blk-device,drive=vblk0 <<'EOF'
wait nish>
send man pipe\n
wait anonymous pipe
wait nish>
send man nish\n
wait KosabaOS shell
wait nish>
send niecho bs-man-done\n
wait bs-man-done
wait nish>
send exit\n
wait [kernel] back from user program
EOF
out=$(strip_ticks < test-bs2.log)
check_order "$out" "anonymous pipe" "KosabaOS shell" \
    "bs-man-done" "[kernel] back from user program" || rc=1
if [ -f iwac-materials/wc.elf ] && [ -f iwac-materials/cat.elf ]; then
drive test-bs3.log 60 -drive file=test-rootfs.img,format=raw,if=none,id=vblk0 -device virtio-blk-device,drive=vblk0 <<'EOF'
wait nish>
send cat hello.txt | wc\n
wait 82
wait nish>
send niecho bs-catwc-done\n
wait bs-catwc-done
wait nish>
send exit\n
wait [kernel] back from user program
EOF
out=$(strip_ticks < test-bs3.log)
check_order "$out" "82" "bs-catwc-done" \
    "[kernel] back from user program" || rc=1
else
echo "  (iwac materials absent: cat | wc skipped)"
fi
fi
report "BS pipe + Nish pipeline (pipe stage 0)" $rc

echo "== scenario BT: Ctrl-C + signal + nikill (signal stage 0-2) =="
# シグナル (doc/signal-design.md 段0〜2 と段3の一部)。
# 計算中・sleep 中の前面プログラムへの Ctrl-C、捕捉の
# EINTR (-4)、raw モードで Ctrl-C が文字として届くこと、
# プロンプトの行キャンセル、無視設定の背景ジョブが
# Ctrl-C で死なないこと、nikill -TERM の理由付き
# ステータス (-115)、オーディオ所有者の強制後始末
# (止めた後にもう一度開ける)、素の kill が組み込みで
# ないこと (外部版の名前として空けてある)、
# パイプラインの Ctrl-C で両段が終わることを見る。
# rootfs 付きでは man signal / man nish も見る
drive test-bt1.log 60 <<'EOF'
wait nish>
send /test/sigtest spin\n
wait sigtest spin ready
sleep 1
send \003
wait ^C
wait nish>
send niecho after-spin\n
wait after-spin
wait nish>
send /test/sigtest sleep\n
wait sigtest sleep ready
send \003
wait nish>
send /test/sigtest catch\n
wait sigtest catch ready
send \003
wait sigtest eintr
wait nish>
send /test/sigtest raw\n
wait sigtest raw ready
send \003
wait sigtest raw got 3
wait nish>
send abc\003
wait ^C
wait nish>
send niecho line-cancel-ok\n
wait line-cancel-ok
wait nish>
send /test/sigtest ignore &\n
wait sigtest ignore ready
send \003
wait nish>
send niecho ignore-survived\n
wait ignore-survived
wait nish>
send nikill -TERM %3\n
wait sent SIGTERM to job 3
wait done status=-115
wait nish>
send /test/sigtest audio\n
wait sigtest audio ready
send \003
wait audio: close interrupted
wait nish>
send /test/sigtest audio2\n
wait sigtest audio ok
wait nish>
send kill 3\n
wait kill: command not found
wait nish>
send help\n
wait nikill
wait nish>
send /test/sigtest spin | /test/pipetest sink\n
sleep 1
send \003
wait sink 19 1820
wait nish>
send niecho bt-done\n
wait bt-done
wait nish>
send exit\n
wait [kernel] back from user program
EOF
out=$(strip_ticks < test-bt1.log)
rc=0
check_order "$out" "sigtest spin ready" "^C" "after-spin" \
    "sigtest sleep ready" "sigtest catch ready" \
    "sigtest eintr" "sigtest raw got 3" "line-cancel-ok" \
    "ignore-survived" "sent SIGTERM to job 3" \
    "done status=-115" "audio: close interrupted" \
    "sigtest audio ok" "kill: command not found" \
    "sink 19 1820" "bt-done" \
    "[kernel] back from user program" || rc=1
if ! python3 "$REPO/tools/image/make_rootfs.py" --arch "$ARCH" > test-bt-rootfs.log 2>&1; then
    echo "  rootfs image generation failed (see test-bt-rootfs.log)"
    rc=1
else
cp rootfs.img test-rootfs.img
drive test-bt2.log 60 -drive file=test-rootfs.img,format=raw,if=none,id=vblk0 -device virtio-blk-device,drive=vblk0 <<'EOF'
wait nish>
send man signal\n
wait SIGINT
wait nish>
send man nish\n
wait nikill
wait nish>
send niecho bt-man-done\n
wait bt-man-done
wait nish>
send exit\n
wait [kernel] back from user program
EOF
out=$(strip_ticks < test-bt2.log)
check_order "$out" "SIGINT" "nikill" \
    "bt-man-done" "[kernel] back from user program" || rc=1
fi
report "BT Ctrl-C + signal + nikill (signal stage 0-2)" $rc

echo "== scenario BU: pid (getpid / kill by pid / ps / jobs) =="
# PID (doc/fork-design.md 段0の先行分)。getty が 1、
# 常駐 clock / vtcon が 2 / 3、
# Nish が 4。ps に pid と ppid、jobs に pid が出ること、
# getpid (83) の自他、nikill の PID 指定で背景ジョブが
# 理由付きステータスで終わること、自分宛て kill (84)、
# Ctrl-C が従来どおり効くことを見る。rootfs 付きでは
# man ps / man signal も見る
drive test-bu1.log 60 <<'EOF'
wait nish>
send ps\n
wait pid 1: getty
wait pid 4: nish
wait nish>
send /test/sigtest pid\n
wait sigtest pid=5 ppid=4
wait nish>
send /test/sigtest ignore &\n
wait sigtest ignore ready
send jobs\n
wait job 3: pid=6 /test/sigtest
wait nish>
send nikill -TERM 6\n
wait sent SIGTERM to pid 6
wait done status=-115
wait nish>
send nikill 9999\n
wait nikill: no such pid
wait nish>
send /test/sigtest selfterm\n
wait terminated by signal 15
wait nish>
send /test/sigtest spin\n
wait sigtest spin ready
sleep 1
send \003
wait ^C
wait nish>
send niecho bu-done\n
wait bu-done
wait nish>
send exit\n
wait [kernel] back from user program
EOF
out=$(strip_ticks < test-bu1.log)
rc=0
check_order "$out" "pid 1: getty" "pid 4: nish" \
    "sigtest pid=5 ppid=4" "job 3: pid=6 /test/sigtest" \
    "sent SIGTERM to pid 6" "done status=-115" \
    "nikill: no such pid" "terminated by signal 15" \
    "^C" "bu-done" \
    "[kernel] back from user program" || rc=1
if ! python3 "$REPO/tools/image/make_rootfs.py" --arch "$ARCH" > test-bu-rootfs.log 2>&1; then
    echo "  rootfs image generation failed (see test-bu-rootfs.log)"
    rc=1
else
cp rootfs.img test-rootfs.img
drive test-bu2.log 60 -drive file=test-rootfs.img,format=raw,if=none,id=vblk0 -device virtio-blk-device,drive=vblk0 <<'EOF'
wait nish>
send man ps\n
wait pid
wait nish>
send man signal\n
wait kill
wait nish>
send niecho bu-man-done\n
wait bu-man-done
wait nish>
send exit\n
wait [kernel] back from user program
EOF
out=$(strip_ticks < test-bu2.log)
check_order "$out" "pid" "kill" \
    "bu-man-done" "[kernel] back from user program" || rc=1
fi
report "BU pid (getpid / kill by pid / ps / jobs)" $rc

echo "== scenario BV: pid max wrap (KOSABA_PID_MAX=32) =="
# PID 上限のパラメータ化と一周・再利用。上限を 32 に
# したビルドで sigtest pid を繰り返し、32 の次が
# 使用中の 1〜4 (getty / clock / vtcon / Nish) を
# 飛ばして 5 に戻ること、背景ジョブが握っている
# 29 を一周後に飛ばして 30 になること (使用中と
# 衝突しないこと) を見る。通常ビルドは最後に戻す
if ! (cd "$REPO" && KOSABA_PID_MAX=32 BUILD_NO_RUN=1 ./build.sh "$ARCH") \
        > build-test-bv.log 2>&1; then
    echo "FAIL: build for BV (see build-test-bv.log)"
    report "BV pid max wrap (KOSABA_PID_MAX=32)" 1
else
    python3 - <<'PYEOF' | drive test-bv1.log 120
print("wait nish>")
# 前面で 24 回: pid 5..28
for pid in range(5, 29):
    print("send /test/sigtest pid\\n")
    print("wait sigtest pid=%d ppid=4" % pid)
    print("wait nish>")
# 背景ジョブが pid 29 を握る
print("send /test/sigtest ignore &\\n")
print("wait sigtest ignore ready")
print("send jobs\\n")
print("wait job 3: pid=29 /test/sigtest")
print("wait nish>")
# 前面で 30, 31, 32 の後、一周して 1〜4 を飛ばし 5..28
for pid in list(range(30, 33)) + list(range(5, 29)):
    print("send /test/sigtest pid\\n")
    print("wait sigtest pid=%d ppid=4" % pid)
    print("wait nish>")
# 次の候補 29 は背景ジョブが使用中なので飛ばして 30
print("send /test/sigtest pid\\n")
print("wait sigtest pid=30 ppid=4")
print("wait nish>")
print("send ps\\n")
print("wait pid 29: /test/sigtest")
print("wait nish>")
print("send nikill -TERM 29\\n")
print("wait sent SIGTERM to pid 29")
print("wait done status=-115")
print("wait nish>")
print("send niecho bv-done\\n")
print("wait bv-done")
print("wait nish>")
print("send exit\\n")
print("wait [kernel] back from user program")
PYEOF
    out=$(strip_ticks < test-bv1.log)
    rc=0
    check_order "$out" "sigtest pid=32 ppid=4" \
        "sigtest pid=5 ppid=4" "sigtest pid=28 ppid=4" \
        "sigtest pid=30 ppid=4" "pid 29: /test/sigtest" \
        "sent SIGTERM to pid 29" "done status=-115" \
        "bv-done" "[kernel] back from user program" || rc=1
    report "BV pid max wrap (KOSABA_PID_MAX=32)" $rc
    # 通常ビルドに戻す (上限 32 のビルドを残さない)
    (cd "$REPO" && BUILD_NO_RUN=1 ./build.sh "$ARCH") > build-test.log 2>&1 || true
fi

echo "== scenario BW: gzip / gunzip / zcat (deflate stage 1) =="
# 圧縮・伸長 段0・段1。主成果物は libc の核
# (deflate.c) で、gzip / gunzip / zcat は副産物
# として薄い。ホスト gzip で作った
# /usr/share/hello.txt.gz をゲストで伸長して
# 中身が一致すること、ゲストで圧縮して伸長し
# 直して一致すること、zcat とパイプ、ファイル
# 置き換えで元が消えること、壊れた入力で
# エラーになり元が残ることを見る。
# IwaC 素材が無い環境では飛ばす
rc=0
if [ ! -f iwac-materials/gunzip.elf ]; then
    echo "  (iwac materials absent: gunzip skipped)"
else
if ! python3 "$REPO/tools/image/make_rootfs.py" --arch "$ARCH" > test-bw-rootfs.log 2>&1; then
    echo "  rootfs image generation failed (see test-bw-rootfs.log)"
    rc=1
else
cp rootfs.img test-rootfs.img
drive test-bw1.log 60 -drive file=test-rootfs.img,format=raw,if=none,id=vblk0 -device virtio-blk-device,drive=vblk0 <<'EOF'
wait nish>
send zcat /usr/share/hello.txt.gz\n
wait Hello from the KosabaOS RAM filesystem.
wait nish>
send zcat /usr/share/hello.txt.gz | wc\n
wait 82
wait nish>
send gunzip -t /usr/share/hello.txt.gz\n
wait nish>
send cp /usr/share/hello.txt.gz /tmp/hello.txt.gz\n
wait nish>
send gunzip /tmp/hello.txt.gz\n
wait nish>
send cat /tmp/hello.txt\n
wait This file lives only in memory (for now).
wait nish>
send ls /tmp\n
wait hello.txt
wait nish>
send nicat /tmp/hello.txt.gz\n
wait nicat: no such file
wait nish>
send gzip /tmp/hello.txt\n
wait nish>
send ls /tmp\n
wait hello.txt.gz
wait nish>
send zcat /tmp/hello.txt.gz | wc\n
wait 82
wait nish>
send gzip -c /usr/share/hello.txt > /tmp/hello2.gz\n
wait nish>
send zcat /tmp/hello2.gz | wc\n
wait 82
wait nish>
send gunzip /tmp/hello.txt.gz\n
wait nish>
send cat /tmp/hello.txt\n
wait This file lives only in memory (for now).
wait nish>
send write /tmp/bad.gz notgzip\n
wait nish>
send gunzip /tmp/bad.gz\n
wait invalid gzip data
wait nish>
send ls /tmp\n
wait bad.gz
wait nish>
send man gzip\n
wait gzip -
wait nish>
send man gunzip\n
wait gunzip -
wait nish>
send niecho bw-done\n
wait bw-done
wait nish>
send exit\n
wait [kernel] back from user program
EOF
out=$(strip_ticks < test-bw1.log)
check_order "$out" "Hello from the KosabaOS RAM filesystem." \
    "82" "This file lives only in memory (for now)." \
    "hello.txt" "nicat: no such file" "hello.txt.gz" "82" \
    "invalid gzip data" "bad.gz" \
    "gzip -" "gunzip -" "bw-done" \
    "[kernel] back from user program" || rc=1
fi
fi
report "BW gzip / gunzip / zcat (deflate stage 1)" $rc

echo "== scenario BX: diff (diffseq stage 0) =="
# diff 段0。主成果物は libc の核 (diffseq.c、
# Myers の線形空間版) で、diff コマンドは
# 副産物として薄い。normal / unified 形式、
# 同一で終了ステータス0、差異で1、パイプ経由の
# stdin、man を見る。
# IwaC 素材が無い環境では飛ばす
rc=0
if [ ! -f iwac-materials/diff.elf ]; then
    echo "  (iwac materials absent: diff skipped)"
else
if ! python3 "$REPO/tools/image/make_rootfs.py" --arch "$ARCH" > test-bx-rootfs.log 2>&1; then
    echo "  rootfs image generation failed (see test-bx-rootfs.log)"
    rc=1
else
cp rootfs.img test-rootfs.img
drive test-bx1.log 60 -drive file=test-rootfs.img,format=raw,if=none,id=vblk0 -device virtio-blk-device,drive=vblk0 <<'EOF'
wait nish>
send echo alpha > /tmp/diff-a.txt\n
wait nish>
send echo beta >> /tmp/diff-a.txt\n
wait nish>
send echo gamma >> /tmp/diff-a.txt\n
wait nish>
send echo alpha > /tmp/diff-b.txt\n
wait nish>
send echo BETA >> /tmp/diff-b.txt\n
wait nish>
send echo gamma >> /tmp/diff-b.txt\n
wait nish>
send diff /tmp/diff-a.txt /tmp/diff-b.txt\n
wait 2c2
wait < beta
wait > BETA
wait nish>
send diff -u /tmp/diff-a.txt /tmp/diff-b.txt\n
wait @@ -1,3 +1,3 @@
wait -beta
wait +BETA
wait nish>
send set -v\n
wait verbose jobs on
wait nish>
send diff /tmp/diff-a.txt /tmp/diff-a.txt\n
wait status=0
wait nish>
send diff -q /tmp/diff-a.txt /tmp/diff-b.txt\n
wait differ
wait status=1
wait nish>
send set +v\n
wait verbose jobs off
wait nish>
send echo alpha | diff - /tmp/diff-a.txt\n
wait 1a2,3
wait > beta
wait > gamma
wait nish>
send man diff\n
wait diff -
wait nish>
send man diffseq\n
wait diffseq_work_words
wait nish>
send niecho bx-done\n
wait bx-done
wait nish>
send exit\n
wait [kernel] back from user program
EOF
out=$(strip_ticks < test-bx1.log)
check_order "$out" "2c2" "< beta" "> BETA" \
    "@@ -1,3 +1,3 @@" "-beta" "+BETA" \
    "status=0" "differ" "status=1" \
    "1a2,3" "> beta" "> gamma" \
    "diff -" "diffseq_work_words" "bx-done" \
    "[kernel] back from user program" || rc=1
fi
fi
report "BX diff (diffseq stage 0)" $rc

echo "== scenario BY: patch (patchcore stage 0) =="
# patch 段0。主成果物は libc の核 (patchcore.c、
# 解析と適用の2段) で、patch コマンドは副産物
# として薄い。diff で作ったパッチの往復、逆適用、
# 失敗時に元が残ること、man を見る。
# IwaC 素材が無い環境では飛ばす
rc=0
if [ ! -f iwac-materials/patch.elf ]; then
    echo "  (iwac materials absent: patch skipped)"
else
if ! python3 "$REPO/tools/image/make_rootfs.py" --arch "$ARCH" > test-by-rootfs.log 2>&1; then
    echo "  rootfs image generation failed (see test-by-rootfs.log)"
    rc=1
else
cp rootfs.img test-rootfs.img
drive test-by1.log 60 -drive file=test-rootfs.img,format=raw,if=none,id=vblk0 -device virtio-blk-device,drive=vblk0 <<'EOF'
wait nish>
send echo alpha > /tmp/patch-a.txt\n
wait nish>
send echo beta >> /tmp/patch-a.txt\n
wait nish>
send echo gamma >> /tmp/patch-a.txt\n
wait nish>
send echo alpha > /tmp/patch-b.txt\n
wait nish>
send echo BETA >> /tmp/patch-b.txt\n
wait nish>
send echo gamma >> /tmp/patch-b.txt\n
wait nish>
send diff -u /tmp/patch-a.txt /tmp/patch-b.txt > /tmp/change.patch\n
wait nish>
send patch /tmp/patch-a.txt < /tmp/change.patch\n
wait patching file /tmp/patch-a.txt
wait nish>
send cat /tmp/patch-a.txt\n
wait BETA
wait nish>
send patch -R /tmp/patch-a.txt < /tmp/change.patch\n
wait patching file /tmp/patch-a.txt
wait nish>
send cat /tmp/patch-a.txt\n
wait beta
wait nish>
send echo WRONG > /tmp/patch-c.txt\n
wait nish>
send set -v\n
wait verbose jobs on
wait nish>
send patch /tmp/patch-c.txt < /tmp/change.patch\n
wait FAILED
wait status=1
wait nish>
send set +v\n
wait verbose jobs off
wait nish>
send cat /tmp/patch-c.txt\n
wait WRONG
wait nish>
send ls /tmp\n
wait patch-c.txt.rej
wait nish>
send man patch\n
wait patch -
wait nish>
send man patchcore\n
wait patch_parse
wait nish>
send niecho by-done\n
wait by-done
wait nish>
send exit\n
wait [kernel] back from user program
EOF
out=$(strip_ticks < test-by1.log)
check_order "$out" "patching file /tmp/patch-a.txt" "BETA" \
    "patching file /tmp/patch-a.txt" "beta" \
    "FAILED" "status=1" "WRONG" "patch-c.txt.rej" \
    "patch -" "patch_parse" "by-done" \
    "[kernel] back from user program" || rc=1
fi
fi
report "BY patch (patchcore stage 0)" $rc

echo "== scenario BZ: tar (tarcore stage 0) =="
# tar 段0。主成果物は libc の核 (tarcore.c、
# tar 形式の読み書き) で、tar コマンドは副産物
# として薄い。gzip 連携は外部プロセス+パイプ
# ではなく tar 核と gzip 核を直接つなぐ BSD 系
# の形。czf で固めて tzf 一覧、xzf 展開して
# diff で中身一致、.. 指定の拒否と絶対パスの
# 先頭 / 落とし (作成側の安全規則。展開側の
# 拒否は IwaC 側のホスト相互運用で確認済み)、
# man を見る。
# IwaC 素材が無い環境では飛ばす
rc=0
if [ ! -f iwac-materials/tar.elf ]; then
    echo "  (iwac materials absent: tar skipped)"
else
if ! python3 "$REPO/tools/image/make_rootfs.py" --arch "$ARCH" > test-bz-rootfs.log 2>&1; then
    echo "  rootfs image generation failed (see test-bz-rootfs.log)"
    rc=1
else
cp rootfs.img test-rootfs.img
drive test-bz1.log 60 -drive file=test-rootfs.img,format=raw,if=none,id=vblk0 -device virtio-blk-device,drive=vblk0 <<'EOF'
wait nish>
send mkdir /tmp/tarsrc\n
wait nish>
send echo alpha > /tmp/tarsrc/a.txt\n
wait nish>
send echo beta > /tmp/tarsrc/b.txt\n
wait nish>
send tar czf /tmp/backup.tgz -C /tmp tarsrc\n
wait nish>
send tar tzf /tmp/backup.tgz\n
wait tarsrc/a.txt
wait tarsrc/b.txt
wait nish>
send mkdir /tmp/tarout\n
wait nish>
send tar xzf /tmp/backup.tgz -C /tmp/tarout\n
wait nish>
send set -v\n
wait verbose jobs on
wait nish>
send diff /tmp/tarsrc/a.txt /tmp/tarout/tarsrc/a.txt\n
wait status=0
wait nish>
send diff /tmp/tarsrc/b.txt /tmp/tarout/tarsrc/b.txt\n
wait status=0
wait nish>
send tar cf /tmp/evil.tar ../hello.txt\n
wait invalid name
wait status=1
wait nish>
send set +v\n
wait verbose jobs off
wait nish>
send tar cf /tmp/abs.tar /hello.txt\n
wait removing leading '/'
wait nish>
send tar tf /tmp/abs.tar\n
wait hello.txt
wait nish>
send man tar\n
wait tar -
wait nish>
send man tarcore\n
wait tar_read
wait nish>
send niecho bz-done\n
wait bz-done
wait nish>
send exit\n
wait [kernel] back from user program
EOF
out=$(strip_ticks < test-bz1.log)
check_order "$out" "tarsrc/a.txt" "tarsrc/b.txt" \
    "status=0" "status=0" \
    "invalid name" "status=1" \
    "removing leading '/'" "hello.txt" \
    "tar -" "tar_read" "bz-done" \
    "[kernel] back from user program" || rc=1
fi
fi
report "BZ tar (tarcore stage 0)" $rc

echo "== scenario CA: dc (bignum/decnum stage 0) =="
# 多倍長計算 段0。主成果物は libc の核
# (bignum.c の多倍長整数と decnum.c の10進
# 小数層) で、dc コマンドは副産物として薄い。
# 2の1000乗と50の階乗 (大きな数の正確さ)、
# scale を使った除算 (POSIX bc の scale 規則、
# 先頭ゼロ無しの表示)、16進入力、man を見る。
# IwaC 素材が無い環境では飛ばす
rc=0
if [ ! -f iwac-materials/dc.elf ]; then
    echo "  (iwac materials absent: dc skipped)"
else
if ! python3 "$REPO/tools/image/make_rootfs.py" --arch "$ARCH" > test-ca-rootfs.log 2>&1; then
    echo "  rootfs image generation failed (see test-ca-rootfs.log)"
    rc=1
else
cp rootfs.img test-rootfs.img
drive test-ca1.log 60 -drive file=test-rootfs.img,format=raw,if=none,id=vblk0 -device virtio-blk-device,drive=vblk0 <<'EOF'
wait nish>
send echo 2 1000 ^ p | dc\n
wait 1071508607186267320948425049060001810561404811705533607443750388370351051
wait 54182153046474983581941267398767559165543946077062914571196477686542167660429831652624386837205668069376
wait nish>
send echo 1 2*3*4*5*6*7*8*9*10* > /tmp/fact.dc\n
wait nish>
send echo 11*12*13*14*15*16*17*18*19*20* >> /tmp/fact.dc\n
wait nish>
send echo 21*22*23*24*25*26*27*28*29*30* >> /tmp/fact.dc\n
wait nish>
send echo 31*32*33*34*35*36*37*38*39*40* >> /tmp/fact.dc\n
wait nish>
send echo 41*42*43*44*45*46*47*48*49*50* p >> /tmp/fact.dc\n
wait nish>
send cat /tmp/fact.dc | dc\n
wait 30414093201713378043612608166064768844377641568960512000000000000
wait nish>
send echo 10k 1 3 / p | dc\n
wait .3333333333
wait nish>
send echo 16i FF p | dc\n
wait 255
wait nish>
send man dc\n
wait 逆ポーランド式の多倍長電卓
wait nish>
send man bignum\n
wait bn_add
wait nish>
send man decnum\n
wait dec_add
wait nish>
send niecho ca-done\n
wait ca-done
wait nish>
send exit\n
wait [kernel] back from user program
EOF
out=$(strip_ticks < test-ca1.log)
check_order "$out" \
    "1071508607186267320948425049060001810561404811705533607443750388370351051" \
    "54182153046474983581941267398767559165543946077062914571196477686542167660429831652624386837205668069376" \
    "30414093201713378043612608166064768844377641568960512000000000000" \
    ".3333333333" "255" \
    "逆ポーランド式の多倍長電卓" "bn_add" "dec_add" \
    "ca-done" \
    "[kernel] back from user program" || rc=1
fi
fi
report "CA dc (bignum/decnum stage 0)" $rc

echo "== scenario CB: bc (bignum/decnum stage 1) =="
# 多倍長計算 段1。dc と同じ libc の核
# (bignum.c / decnum.c) の利用者としての bc。
# 関数定義と再帰で50の階乗、-l ライブラリで
# 円周率 (4*a(1)) と s(1)・e(1)、scale 除算、
# bc.library 正本の配置、man、Bundled 行を見る。
# IwaC 素材が無い環境では飛ばす
rc=0
if [ ! -f iwac-materials/bc.elf ]; then
    echo "  (iwac materials absent: bc skipped)"
else
if ! python3 "$REPO/tools/image/make_rootfs.py" --arch "$ARCH" > test-cb-rootfs.log 2>&1; then
    echo "  rootfs image generation failed (see test-cb-rootfs.log)"
    rc=1
else
cp rootfs.img test-rootfs.img
drive test-cb1.log 60 -drive file=test-rootfs.img,format=raw,if=none,id=vblk0 -device virtio-blk-device,drive=vblk0 <<'EOF'
wait nish>
send echo define fact(n) { > /tmp/fact.bc\n
wait nish>
send echo if (n == 0) return (1) >> /tmp/fact.bc\n
wait nish>
send echo return (n * fact(n - 1)) >> /tmp/fact.bc\n
wait nish>
send echo } >> /tmp/fact.bc\n
wait nish>
send echo fact(50) >> /tmp/fact.bc\n
wait nish>
send echo scale=20 >> /tmp/fact.bc\n
wait nish>
send echo 4*a(1) >> /tmp/fact.bc\n
wait nish>
send echo s(1) >> /tmp/fact.bc\n
wait nish>
send echo e(1) >> /tmp/fact.bc\n
wait nish>
send cat /tmp/fact.bc | bc -l\n
wait 30414093201713378043612608166064768844377641568960512000000000000
wait 3.14159265358979323844
wait .84147098480789650665
wait 2.71828182845904523536
wait nish>
send echo scale=2 > /tmp/div.bc\n
wait nish>
send echo 1/3 >> /tmp/div.bc\n
wait nish>
send cat /tmp/div.bc | bc\n
wait .33
wait nish>
send head -n 1 /usr/share/bc.library\n
wait bc.library -- bc -l math library
wait nish>
send man bc\n
wait 多倍長電卓の言語
wait nish>
send niecho cb-done\n
wait cb-done
wait nish>
send exit\n
wait [kernel] back from user program
EOF
out=$(strip_ticks < test-cb1.log)
check_order "$out" \
    "fgrep/kod/ktime/time/gzip/gunzip/zcat/diff/patch/tar/dc/bc/env/printenv (own)" \
    "30414093201713378043612608166064768844377641568960512000000000000" \
    "3.14159265358979323844" \
    ".84147098480789650665" \
    "2.71828182845904523536" \
    ".33" \
    "bc.library -- bc -l math library" \
    "多倍長電卓の言語" \
    "cb-done" \
    "[kernel] back from user program" || rc=1
fi
fi
report "CB bc (bignum/decnum stage 1)" $rc

echo "== scenario CC: locale / wc -m =="
# ロケール実体化 (libc 0.14.0)。日本語ファイルで
# wc -m (文字数) と wc -c (バイト数) が分かれる
# こと、全角空白が単語区切りになること、man を
# 見る。IwaC 素材が無い環境では飛ばす
rc=0
if [ ! -f iwac-materials/wc.elf ]; then
    echo "  (iwac materials absent: locale skipped)"
else
if ! python3 "$REPO/tools/image/make_rootfs.py" --arch "$ARCH" > test-cc-rootfs.log 2>&1; then
    echo "  rootfs image generation failed (see test-cc-rootfs.log)"
    rc=1
else
cp rootfs.img test-rootfs.img
drive test-cc1.log 60 -drive file=test-rootfs.img,format=raw,if=none,id=vblk0 -device virtio-blk-device,drive=vblk0 <<'EOF'
wait nish>
send echo あいうえお > /tmp/jp.txt\n
wait nish>
send wc -m /tmp/jp.txt\n
wait        6 /tmp/jp.txt
wait nish>
send wc -c /tmp/jp.txt\n
wait       16 /tmp/jp.txt
wait nish>
send wc -mlw /tmp/jp.txt\n
wait        1       1       6 /tmp/jp.txt
wait nish>
send echo あ　い > /tmp/jp2.txt\n
wait nish>
send wc -mw /tmp/jp2.txt\n
wait        2       4 /tmp/jp2.txt
wait nish>
send echo hello world | wc -w\n
wait        2
wait nish>
send wc -hc /tmp/jp.txt\n
wait      16 /tmp/jp.txt
wait nish>
send wc /tmp/nope.txt\n
wait wc: /tmp/nope.txt: No such file or directory
wait nish>
send man wc\n
wait 文字数
wait nish>
send man setlocale\n
wait C.UTF-8
wait nish>
send niecho cc-done\n
wait cc-done
wait nish>
send exit\n
wait [kernel] back from user program
EOF
out=$(strip_ticks < test-cc1.log)
check_order "$out" \
    "6 /tmp/jp.txt" \
    "16 /tmp/jp.txt" \
    "1       1       6 /tmp/jp.txt" \
    "2       4 /tmp/jp2.txt" \
    "16 /tmp/jp.txt" \
    "wc: /tmp/nope.txt: No such file or directory" \
    "文字数" \
    "C.UTF-8" \
    "cc-done" \
    "[kernel] back from user program" || rc=1
fi
fi
report "CC locale / wc -m" $rc

echo "== scenario CD: cat / head latest =="
# cat v1.34 / head v1.25 (OpenBSD 最新版、本体無改変)。
# 日本語表示、複数ファイル、stdin (パイプ)、
# 無いファイルの warn、man を見る。
# IwaC 素材が無い環境では飛ばす
rc=0
if [ ! -f iwac-materials/cat.elf ]; then
    echo "  (iwac materials absent: cat/head skipped)"
else
if ! python3 "$REPO/tools/image/make_rootfs.py" --arch "$ARCH" > test-cd-rootfs.log 2>&1; then
    echo "  rootfs image generation failed (see test-cd-rootfs.log)"
    rc=1
else
cp rootfs.img test-rootfs.img
drive test-cd1.log 60 -drive file=test-rootfs.img,format=raw,if=none,id=vblk0 -device virtio-blk-device,drive=vblk0 <<'EOF'
wait nish>
send echo あいうえお > /tmp/jp.txt\n
wait nish>
send cat -n /tmp/jp.txt\n
wait あいうえお
wait nish>
send echo second > /tmp/second.txt\n
wait nish>
send cat /tmp/jp.txt /tmp/second.txt\n
wait second
wait nish>
send echo こんにちは | cat\n
wait こんにちは
wait nish>
send cat /tmp/nope.txt\n
wait cat: /tmp/nope.txt: No such file or directory
wait nish>
send head -c 6 /tmp/jp.txt\n
wait あい
wait nish>
send head -n 1 /tmp/jp.txt /tmp/second.txt\n
wait ==> /tmp/jp.txt <==
wait ==> /tmp/second.txt <==
wait nish>
send echo こんにちは | head -n 1\n
wait こんにちは
wait nish>
send head /tmp/nope.txt\n
wait head: /tmp/nope.txt: No such file or directory
wait nish>
send man cat\n
wait ファイルを連結して
wait nish>
send man head\n
wait ファイルの先頭部分を
wait nish>
send niecho cd-done\n
wait cd-done
wait nish>
send exit\n
wait [kernel] back from user program
EOF
out=$(strip_ticks < test-cd1.log)
check_order "$out" \
    "あいうえお" \
    "second" \
    "こんにちは" \
    "cat: /tmp/nope.txt: No such file or directory" \
    "あい" \
    "==> /tmp/jp.txt <==" \
    "==> /tmp/second.txt <==" \
    "こんにちは" \
    "head: /tmp/nope.txt: No such file or directory" \
    "ファイルを連結して" \
    "ファイルの先頭部分を" \
    "cd-done" \
    "[kernel] back from user program" || rc=1
fi
fi
report "CD cat / head latest" $rc

echo "== scenario CE: environment variables (env stage 0-1) =="
# 環境変数段0・段1 (doc/env-design.md)。getty の初期環境、
# Nish の変数・export・unset・展開・前置き代入、前面・背景・
# パイプライン両段への継承、空白を含む値、cd の PWD /
# OLDPWD / HOME、envtest spawn による上限・不正入力の
# 起動失敗、古い入口 (envold / uprog) の互換を見る。
# env コマンド同梱の確認はシナリオ CF
drive test-ce.log 90 <<'EOF'
wait nish>
send /test/envtest initial\n
wait envtest initial ok
wait nish>
send export\n
wait PATH=.:/bin:/usr/bin:/mnt/sd
wait TERM=vt100
wait PWD=/
wait nish>
send MARKER=front\n
wait nish>
send export MARKER\n
wait nish>
send /test/envtest get MARKER\n
wait envget MARKER=front
wait nish>
send LOCAL=secret\n
wait nish>
send /test/envtest get LOCAL MARKER\n
wait envget LOCAL=<unset>
wait envget MARKER=front
wait nish>
send niecho $MARKER-${LOCAL}-$UNDEF-end\n
wait front-secret--end
wait nish>
send MARKER=prefix /test/envtest get MARKER\n
wait envget MARKER=prefix
wait nish>
send /test/envtest get MARKER\n
wait envget MARKER=front
wait nish>
send /test/envtest get MARKER &\n
wait started
wait envget MARKER=front
send niecho ce-bg-done\n
wait ce-bg-done
wait nish>
send fg 3\n
wait nish>
send MARKER=stage1 /test/envtest get MARKER | /test/pipetest copy\n
wait envget MARKER=stage1
wait nish>
send /test/pipetest gen 5 | MARKER=stage2 /test/envtest get MARKER\n
wait envget MARKER=stage2
wait nish>
send CMD=/test/envtest\n
wait nish>
send $CMD get MARKER\n
wait envget MARKER=front
wait nish>
send OUT=ce-out.txt\n
wait nish>
send /test/envtest get MARKER > $OUT\n
wait nish>
send nicat ce-out.txt\n
wait envget MARKER=front
wait nish>
send nimkdir sp dir\n
wait created sp dir
wait nish>
send cd sp dir\n
wait nish>
send nipwd\n
wait /sp dir
wait nish>
send /test/envtest show $PWD\n
wait envtest argc=3
wait argv[2] len=7 </sp dir>
wait nish>
send /test/envtest get PWD OLDPWD\n
wait envget PWD=/sp dir
wait envget OLDPWD=/
wait nish>
send FOO=$PWD /test/envtest get FOO\n
wait envget FOO=/sp dir
wait nish>
send cd\n
wait nish>
send nipwd\n
wait nish>
send niecho $OLDPWD\n
wait /sp dir
wait nish>
send nirmdir sp dir\n
wait removed sp dir
wait nish>
send unset MARKER\n
wait nish>
send /test/envtest get MARKER\n
wait envget MARKER=<unset>
wait nish>
send export MARKER=again\n
wait nish>
send MARKER=changed\n
wait nish>
send /test/envtest get MARKER\n
wait envget MARKER=changed
wait nish>
send export LATER\n
wait nish>
send /test/envtest get LATER\n
wait envget LATER=<unset>
wait nish>
send LATER=now\n
wait nish>
send /test/envtest get LATER\n
wait envget LATER=now
wait nish>
send HOME=/test\n
wait nish>
send cd\n
wait nish>
send nipwd\n
wait /test
wait nish>
send cd /\n
wait nish>
send HOME=/\n
wait nish>
send MARKER=spawnmark\n
wait nish>
send /test/envtest spawn\n
wait envtest spawn ok
wait nish>
send MARKER=oldmark\n
wait nish>
send /test/envold\n
wait envget MARKER=oldmark
wait envold ok
wait nish>
send run /sbin/uprog aa bb\n
wait args: aa bb
send q
wait nish>
send help\n
wait export [NAME[=value] ...]
wait nish>
send set\n
wait verbose jobs off
wait nish>
send niecho ce-done\n
wait ce-done
wait nish>
send exit\n
wait [kernel] back from user program
EOF
out=$(strip_ticks < test-ce.log)
rc=0
case "$out" in *"envtest FAIL"*) echo "  unexpected: envtest FAIL"; rc=1 ;; esac
case "$out" in *"envget MARKER=bad"*) echo "  unexpected: rejected env ran"; rc=1 ;; esac
case "$out" in *"envget LOCAL=secret"*) echo "  unexpected: unexported var leaked"; rc=1 ;; esac
check_order "$out" \
    "envtest initial ok" \
    "PATH=.:/bin:/usr/bin:/mnt/sd" \
    "TERM=vt100" \
    "envget MARKER=front" \
    "envget LOCAL=<unset>" \
    "front-secret--end" \
    "envget MARKER=prefix" \
    "envget MARKER=stage1" \
    "envget MARKER=stage2" \
    "argv[2] len=7 </sp dir>" \
    "envget PWD=/sp dir" \
    "envget FOO=/sp dir" \
    "envget MARKER=<unset>" \
    "envget MARKER=changed" \
    "envget LATER=now" \
    "envget MARKER=spawnmark" \
    "envget MARKER=explicit" \
    "envget MARKER=argvform" \
    "argv[2] len=11 <hello world>" \
    "envget MARKER=jobargv" \
    "envc=64 envtotal=4096" \
    "envc=1 envtotal=1024" \
    "envtest argc=32" \
    "argvlen=7,3,1023,1023,1023,11" \
    "envtest reject env duplicate ok" \
    "envtest reject argv bad array ptr ok" \
    "envtest reject job env duplicate ok" \
    "envtest spawn ok" \
    "envget MARKER=oldmark" \
    "envold ok" \
    "args: aa bb" \
    "ce-done" \
    "[kernel] back from user program" || rc=1
report "CE environment variables (env stage 0-1)" $rc


echo "== scenario CF: env / printenv commands (iwac libc 0.16.0) =="
# 環境変数段0・段1 の IwaC 側。env / printenv の表示と
# 変更つき起動、export の継承、ls の COLUMNS、man を見る。
# IwaC 素材が無い環境では飛ばす
rc=0
if [ ! -f iwac-materials/env.elf ]; then
    echo "  (iwac materials absent: env commands skipped)"
else
if ! python3 "$REPO/tools/image/make_rootfs.py" --arch "$ARCH" > test-cf-rootfs.log 2>&1; then
    echo "  rootfs image generation failed (see test-cf-rootfs.log)"
    rc=1
else
cp rootfs.img test-rootfs.img
drive test-cf1.log 90 -drive file=test-rootfs.img,format=raw,if=none,id=vblk0 -device virtio-blk-device,drive=vblk0 <<'EOF'
wait nish>
send env\n
wait PATH=.:/bin:/usr/bin:/mnt/sd
wait HOME=/
wait nish>
send printenv HOME\n
wait /
wait nish>
send export CF_MARK=cf-value\n
wait nish>
send printenv CF_MARK\n
wait cf-value
wait nish>
send env CF_MARK=changed printenv CF_MARK\n
wait changed
wait nish>
send printenv CF_MARK\n
wait cf-value
wait nish>
send env -i ONLY=this env\n
wait ONLY=this
wait nish>
send env -u CF_MARK printenv CF_MARK\n
wait nish>
send niecho cf-after-unset\n
wait cf-after-unset
wait nish>
send COLUMNS=20 ls /usr/bin\n
wait env
wait nish>
send man env\n
wait env, printenv -
wait nish>
send man getenv\n
wait putenv は写しを取る
wait nish>
send niecho cf-done\n
wait cf-done
wait nish>
send exit\n
wait [kernel] back from user program
EOF
out=$(strip_ticks < test-cf1.log)
check_order "$out" \
    "PATH=.:/bin:/usr/bin:/mnt/sd" \
    "cf-value" \
    "changed" \
    "cf-value" \
    "ONLY=this" \
    "cf-after-unset" \
    "env, printenv -" \
    "putenv は写しを取る" \
    "cf-done" \
    "[kernel] back from user program" || rc=1
case "$out" in *"ONLY=this"*"PATH="*) echo "  unexpected: env -i kept PATH"; rc=1 ;; esac
fi
fi
report "CF env / printenv commands" $rc

echo "== scenario CG: CSI screen layer and sl =="
# 画面層核の CSI 最小セットはホスト側単体テストで、
# sl は QEMU で、既定の最大スピードで小さい機関車が
# 横切ってプロンプトへ戻ること、大文字 LS でも同じ
# 機関車が走ること、-s で速度を指定できること、
# 不正な -s の値で usage になること、遅い速度の
# 途中で Ctrl-C で止まれることを見る
rc=0
if ! cc -I "$REPO/userland/system" -o screen-test \
        "$REPO/tests/host/screen-test.c" \
        "$REPO/userland/system/screen.c" > test-cg-host.log 2>&1; then
    echo "  screen-test build failed (see test-cg-host.log)"
    rc=1
elif ! ./screen-test >> test-cg-host.log 2>&1; then
    echo "  screen-test failed (see test-cg-host.log)"
    rc=1
fi
drive test-cg1.log 60 <<'CG_EOF'
wait nish>
send COLUMNS=30 LINES=12 sl -l\n
wait (__)
wait nish>
send niecho cg-after-sl\n
wait cg-after-sl
wait nish>
send COLUMNS=30 LINES=12 LS -l\n
wait (__)
wait nish>
send niecho cg-after-LS\n
wait cg-after-LS
wait nish>
send COLUMNS=30 LINES=12 sl -als 10\n
wait (__)
wait nish>
send niecho cg-speed\n
wait cg-speed
wait nish>
send sl -s abc\n
wait usage: sl
wait nish>
send sl -s 50\n
sleep 2.5
send \003
wait nish>
send niecho cg-done\n
wait cg-done
wait nish>
send exit\n
wait [kernel] back from user program
CG_EOF
out=$(strip_ticks < test-cg1.log)
check_order "$out" \
    "(__)" \
    "cg-after-sl" \
    "cg-after-LS" \
    "cg-speed" \
    "usage: sl" \
    "K O S A B A" \
    "cg-done" \
    "[kernel] back from user program" || rc=1
# 終了時の端末リセット (ESC c) が出ていること
# (Web デモのスクロール位置ずれ対策、2026-12-25)
grep -a -q -F "$(printf '\033c')" test-cg1.log || rc=1
report "CG CSI screen layer and sl" $rc

echo "== scenario CH: readv / writev (syscall 68 / 69) =="
# 分散・集合入出力。iovtest の自己検査 (ファイル往復、
# 順序、長さ 0、部分読み、iovcnt = 0、無効引数、
# 向きの誤り、パイプ、容量超えの部分書き込み、
# 1024 件、/dev/null・/dev/zero、コンソール writev) と、
# パイプラインでの writev / readv の大量転送
# (1000 バイト単位の writev はパイプ容量 4096 に対して
# 全部入るまで待つ経路を通る)、コンソール入力の
# readv を見る
rc=0
drive test-ch1.log 60 <<'CH_EOF'
wait nish>
send /test/iovtest\n
wait iovtest ok
wait nish>
send /test/iovtest genv 100000 | /test/iovtest sinkv\n
wait sinkv 100000 12492401
wait nish>
send /test/iovtest conread\n
wait conread ready
send abcdef
wait conread abcdef
wait nish>
send niecho ch-done\n
wait ch-done
wait nish>
send exit\n
wait [kernel] back from user program
CH_EOF
out=$(strip_ticks < test-ch1.log)
case "$out" in *"iovtest FAIL"*) echo "  unexpected: iovtest FAIL"; rc=1 ;; esac
check_order "$out" \
    "iovtest console ok" \
    "iovtest ok" \
    "sinkv 100000 12492401" \
    "conread abcdef" \
    "ch-done" \
    "[kernel] back from user program" || rc=1
report "CH readv / writev" $rc

echo "== scenario CI: xmas (snow on a Christmas tree) =="
# ジョークコマンド xmas。小さい画面で色なし・待ちなしの
# 3 コマが描けてプロンプトへ戻ること、BGM ありでも
# デバイス不在の QEMU では無音ダミーで完走して
# audio close の帳簿が残ること、-q で無音になること、
# man xmas が引けること、不正な値で usage になること、
# 降っている途中で Ctrl-C で止まれることを見る
rc=0
if ! python3 "$REPO/tools/image/make_rootfs.py" --arch "$ARCH" > test-ci-rootfs.log 2>&1; then
    echo "  rootfs image generation failed (see test-ci-rootfs.log)"
    rc=1
else
cp rootfs.img test-rootfs.img
drive test-ci1.log 60 -drive file=test-rootfs.img,format=raw,if=none,id=vblk0 -device virtio-blk-device,drive=vblk0 <<'CI_EOF'
wait nish>
send COLUMNS=30 LINES=12 XMAS_SEED=42 xmas -c -n 3 -s 0\n
wait Merry Christmas!
wait nish>
send niecho ci-after-xmas\n
wait ci-after-xmas
wait nish>
send COLUMNS=30 LINES=12 xmas -c -n 3 -s 10\n
wait Merry Christmas!
wait nish>
send dmesg\n
wait audio: close rate=8000
wait nish>
send COLUMNS=30 LINES=12 xmas -q -c -n 2 -s 10\n
wait Merry Christmas!
wait nish>
send niecho ci-after-quiet\n
wait ci-after-quiet
wait nish>
send man xmas\n
wait xmas - 
wait nish>
send xmas -n abc\n
wait usage: xmas
wait nish>
send xmas -x\n
wait usage: xmas
wait nish>
send COLUMNS=30 LINES=12 xmas -s 50 -n 100000\n
sleep 1
send \003
wait nish>
send niecho ci-done\n
wait ci-done
wait nish>
send exit\n
wait [kernel] back from user program
CI_EOF
out=$(strip_ticks < test-ci1.log)
check_order "$out" \
    "Merry Christmas!" \
    "ci-after-xmas" \
    "Merry Christmas!" \
    "audio: close rate=8000" \
    "Merry Christmas!" \
    "ci-after-quiet" \
    "xmas - " \
    "usage: xmas" \
    "usage: xmas" \
    "Merry Christmas!" \
    "ci-done" \
    "[kernel] back from user program" || rc=1
# 終了時の端末リセット (ESC c) が出ていること
# (Web デモのスクロール位置ずれ対策、2026-12-25)
grep -a -q -F "$(printf '\033c')" test-ci1.log || rc=1
fi
report "CI xmas" $rc

echo "== scenario CJ: chmod bundle (chmod/basename/dirname/yes/pwd) =="
# OpenBSD chmod v1.45 と小物の束の移植 (libc 0.19.0)。
# 素の chmod / pwd は外部版が解決され、Nish 組み込みは
# nichmod / nipwd へ改名した。chmod -x で実行が止まり
# +x / u+x で戻ること、basename / dirname / pwd の
# 基本動作、yes が Ctrl-C で止まること、man 5 ページを
# 見る。IwaC 素材が無い環境では飛ばす
rc=0
if [ ! -f iwac-materials/chmod.elf ]; then
    echo "  (iwac materials absent: chmod bundle skipped)"
else
if ! python3 "$REPO/tools/image/make_rootfs.py" --arch "$ARCH" > test-cj-rootfs.log 2>&1; then
    echo "  rootfs image generation failed (see test-cj-rootfs.log)"
    rc=1
else
cp rootfs.img test-rootfs.img
drive test-cj1.log 60 -drive file=test-rootfs.img,format=raw,if=none,id=vblk0 -device virtio-blk-device,drive=vblk0 <<'CJ_EOF'
wait nish>
send cp /usr/bin/true /tmp/cjprog\n
wait nish>
send chmod -x /tmp/cjprog\n
wait nish>
send /tmp/cjprog\n
wait permission denied
wait nish>
send chmod +x /tmp/cjprog\n
wait nish>
send /tmp/cjprog\n
wait nish>
send niecho cj-run-ok\n
wait cj-run-ok
wait nish>
send nichmod -x /tmp/cjprog\n
wait nish>
send /tmp/cjprog\n
wait permission denied
wait nish>
send chmod u+x /tmp/cjprog\n
wait nish>
send /tmp/cjprog\n
wait nish>
send niecho cj-ux-ok\n
wait cj-ux-ok
wait nish>
send basename foo/bar/baz.qux .qux\n
wait baz
wait nish>
send dirname foo/bar/baz.qux\n
wait foo/bar
wait nish>
send cd /tmp\n
wait nish>
send pwd\n
wait /tmp
wait nish>
send pwd -P\n
wait /tmp
wait nish>
send nipwd\n
wait /tmp
wait nish>
send cd /\n
wait nish>
send yes cj-yes\n
wait cj-yes
sleep 0.3
send \003
wait nish>
send niecho cj-after-yes\n
wait cj-after-yes
wait nish>
send man chmod\n
wait chmod -
wait nish>
send man basename\n
wait basename -
wait nish>
send man dirname\n
wait dirname -
wait nish>
send man yes\n
wait yes -
wait nish>
send man pwd\n
wait pwd -
wait nish>
send niecho cj-done\n
wait cj-done
wait nish>
send exit\n
wait [kernel] back from user program
CJ_EOF
out=$(strip_ticks < test-cj1.log)
check_order "$out" \
    "permission denied" \
    "cj-run-ok" \
    "permission denied" \
    "cj-ux-ok" \
    "baz" \
    "foo/bar" \
    "/tmp" \
    "cj-yes" \
    "cj-after-yes" \
    "chmod -" \
    "basename -" \
    "dirname -" \
    "yes -" \
    "pwd -" \
    "cj-done" \
    "[kernel] back from user program" || rc=1
fi
fi
report "CJ chmod bundle" $rc

echo "== scenario CK: signal mask (sig_mask 85) =="
# シグナルマスク (POSIX sigprocmask 相当、doc/syscalls.md
# のシグナルの節)。sigtest の自己完結モードで、全ビット
# BLOCK でも old / 問い合わせに KILL が現れないこと、
# マスク中の自分宛て INT / TERM が保留になって生き残り
# 解除で既定動作により終わること、捕捉では保留確認が
# 解除前 0・解除後 1 で sleep が -4 にならないこと、
# SIGKILL がマスクをすり抜けること、exec の子へマスクが
# 継承されること、Ctrl-C がマスク中は sleep を打ち切らず
# 解除で届くことを見る
drive test-ck1.log 60 <<'EOF'
wait nish>
send /test/sigtest mask\n
wait sigtest mask alive
wait nish>
send /test/sigtest maskterm\n
wait sigtest maskterm alive
wait nish>
send /test/sigtest maskcatch\n
wait sigtest maskcatch delivered=1
wait nish>
send /test/sigtest maskkill\n
wait sigtest maskkill ready
wait nish>
send /test/sigtest maskexec\n
wait sigtest maskexec returned 0
wait nish>
send /test/sigtest maskwait\n
wait sigtest maskwait ready
send \003
wait sigtest maskwait woke 0
wait nish>
send niecho ck-done\n
wait ck-done
wait nish>
send exit\n
wait [kernel] back from user program
EOF
out=$(strip_ticks < test-ck1.log)
rc=0
check_order "$out" "sigtest mask old=0" \
    "sigtest mask query=32772" \
    "sigtest mask pending=0" \
    "sigtest mask badhow=-1" \
    "sigtest mask alive" \
    "sigtest maskterm alive" \
    "sigtest maskcatch pending=0" \
    "sigtest maskcatch sleep=0" \
    "sigtest maskcatch delivered=1" \
    "sigtest maskkill ready" \
    "sigtest maskquery 32768" \
    "sigtest maskexec returned 0" \
    "sigtest maskwait ready" \
    "sigtest maskwait woke 0" \
    "ck-done" \
    "[kernel] back from user program" || rc=1
case "$out" in
    *"sigtest mask survived"*|*"sigtest maskterm survived"*|\
    *"sigtest maskkill survived"*|*"sigtest maskwait survived"*)
        echo "  masked signal was not delivered on unblock"
        rc=1
        ;;
esac
report "CK signal mask (sig_mask 85)" $rc

echo "== scenario CL: file entity/OFD, open_ex/fsync/ftruncate/flock =="
# 段0: ファイル実体と OFD の分離 (dup2 の位置共有、別 fd 間の
# 大きさ一致) と open_ex (86) の各旗、fsync (88) の目録確定、
# ftruncate (89) の縮小・再延長。段1: flock (87) の
# 共有/排他・NONBLOCK・待ちと解除・終了時解放・
# open_ex の SHLOCK/EXLOCK。検査本体は locktest
drive test-cl.log 60 <<'EOF'
wait nish>
send \n
wait nish>
send run /test/locktest self\n
wait locktest self ok
wait nish>
send run /test/locktest fat\n
wait locktest fat ok
wait nish>
send run /test/locktest lock\n
wait locktest lock ok
wait nish>
send run /test/locktest hold /tmp/lockdb /tmp/lock-ready /tmp/lock-release &\n
wait locktest hold ready
send run /test/locktest try /tmp/lockdb\n
wait locktest try busy
wait nish>
send run /test/locktest wait /tmp/lockdb /tmp/lock-waited &\n
wait locktest wait start
sleep 1
send jobs\n
wait /test/locktest lock
wait nish>
send niecho x > /tmp/lock-release\n
wait locktest hold done
wait locktest wait acquired
send fg 3\n
wait nish>
send fg 4\n
wait nish>
send run /test/locktest hold /tmp/lockdb /tmp/lock-ready /tmp/lock-release &\n
wait locktest hold ready
send run /test/locktest try /tmp/lockdb\n
wait locktest try busy
wait nish>
send nikill %3\n
sleep 1
send run /test/locktest try /tmp/lockdb\n
wait locktest try acquired
wait nish>
send niecho cl-done\n
wait cl-done
wait nish>
send exit\n
wait [kernel] back from user program
EOF
out=$(strip_ticks < test-cl.log)
rc=0
check_order "$out" "locktest self ok" "locktest fat ok" \
    "locktest lock ok" "locktest hold ready" \
    "locktest try busy" "locktest wait start" \
    "/test/locktest lock" "locktest hold done" \
    "locktest wait acquired" "locktest hold ready" \
    "locktest try busy" "locktest try acquired" \
    "cl-done" "[kernel] back from user program" || rc=1
case "$out" in
    *"locktest FAIL"*) echo "  unexpected: locktest FAIL"; rc=1 ;;
esac
report "CL file entity/OFD + open_ex/fsync/ftruncate/flock" $rc

echo "== summary =="
if [ "$fails" -eq 0 ]; then
    echo "ALL PASS"
else
    echo "$fails scenario(s) failed (logs: test-a.log test-b.log test-c.log)"
fi
exit "$fails"

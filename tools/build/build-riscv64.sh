#!/bin/sh
# Build the riscv64 kernel and boot it in QEMU for 5 seconds.
#
# Board selection: BOARD=<name> picks kernel/boards/<name>/ (board.h,
# kernel.ld, start.S, uart.c). Default is virt (QEMU). Board-specific
# parts live only in boards/; the common code sees board.h alone.
# Example: BOARD=k210 ./build.sh   (build only; flashing is separate)
#
# Toolchain selection (first match wins):
#   1. $CC / $QEMU environment variables, if set
#   2. The project-local tools in ../../../tools (not committed to git,
#      survives machine refreshes): riscv-gcc (xPack) + bundled QEMU
#   3. System tools: riscv64-linux-gnu-gcc + qemu-system-riscv64
set -e
SCRIPT_DIR=$(CDPATH= cd -- "$(dirname "$0")" && pwd)
REPO=$(CDPATH= cd -- "$SCRIPT_DIR/../.." && pwd)
OUT="$REPO/build/riscv64"
KCOMMON="$REPO/kernel/common"
KARCH="$REPO/kernel/arch/riscv64"
KBOARDS="$REPO/kernel/boards"
mkdir -p "$OUT"
cd "$OUT"
TOOLS_DIR=$(CDPATH= cd -- "$REPO/../tools" 2>/dev/null && pwd || true)

if [ -z "$CC" ] && [ -n "$TOOLS_DIR" ] && [ -x "$TOOLS_DIR/riscv-gcc/bin/riscv-none-elf-gcc" ]; then
    CC="$TOOLS_DIR/riscv-gcc/bin/riscv-none-elf-gcc"
    OBJCOPY="$TOOLS_DIR/riscv-gcc/bin/riscv-none-elf-objcopy"
fi
if [ -z "$QEMU" ] && [ -n "$TOOLS_DIR" ] && [ -x "$TOOLS_DIR/qemu/qemu-system-riscv64" ]; then
    QEMU="$TOOLS_DIR/qemu/qemu-system-riscv64"
fi
CC=${CC:-riscv64-linux-gnu-gcc}
OBJCOPY=${OBJCOPY:-riscv64-linux-gnu-objcopy}
QEMU=${QEMU:-qemu-system-riscv64}
BOARD=${BOARD:-virt}
if [ ! -d "$KBOARDS/$BOARD" ]; then
    echo "build: unknown BOARD=$BOARD (no kernel/boards/$BOARD/)" >&2
    exit 1
fi
echo "build: CC=$CC"
echo "build: QEMU=$QEMU"
echo "build: BOARD=$BOARD"

# -march/-mabi are pinned on purpose: toolchain defaults differ
# (riscv64-linux-gnu-gcc defaults to rv64, xPack riscv-none-elf-gcc
# defaults to rv32). Target baseline is RV64G (decided 2026-11-01,
# see doc/roadmap-multitasking.md): G = I+M+A+F+D, so multiply and
# divide are real instructions and libgcc helpers are not needed.
# G also covers the Zicsr extension the CSR instructions belong to.
# The ABI stays lp64 (integer-only calling convention; the kernel
# uses no floating point).
# -mcmodel=medany: the kernel sits at 0x80200000, outside the range
# the default code model can address; medany uses PC-relative
# addressing instead. -ffreestanding: no libc, no hosted assumptions.
# User programs first: their ELFs are embedded into the kernel
# via embed.S and loaded by the kernel's ELF loader (elf.c).
"$CC" -march=rv64gc -mabi=lp64 -mcmodel=medany -ffreestanding -nostdlib -no-pie -Wl,--build-id=none -I"$REPO/userland" -T "$REPO/tools/build/user.ld" -o user.elf "$REPO/tests/guest/uprog.c"
"$CC" -march=rv64gc -mabi=lp64 -mcmodel=medany -ffreestanding -nostdlib -no-pie -Wl,--build-id=none -I"$REPO/userland" -T "$REPO/tools/build/user.ld" -o nish.elf "$REPO/userland/system/nish.c"
"$CC" -march=rv64gc -mabi=lp64 -mcmodel=medany -ffreestanding -nostdlib -no-pie -Wl,--build-id=none -I"$REPO/userland" -T "$REPO/tools/build/user.ld" -o chain.elf "$REPO/tests/guest/chain.c"
"$CC" -march=rv64gc -mabi=lp64 -mcmodel=medany -ffreestanding -nostdlib -no-pie -Wl,--build-id=none -I"$REPO/userland" -T "$REPO/tools/build/user.ld" -o eat.elf "$REPO/tests/guest/eat.c"
"$CC" -march=rv64gc -mabi=lp64 -mcmodel=medany -ffreestanding -nostdlib -no-pie -Wl,--build-id=none -I"$REPO/userland" -T "$REPO/tools/build/user.ld" -o uptime.elf "$REPO/tests/guest/uptime.c"
"$CC" -march=rv64gc -mabi=lp64 -mcmodel=medany -ffreestanding -nostdlib -no-pie -Wl,--build-id=none -I"$REPO/userland" -T "$REPO/tools/build/user.ld" -o perf.elf "$REPO/tests/guest/perf.c"
"$CC" -march=rv64gc -mabi=lp64 -mcmodel=medany -ffreestanding -nostdlib -no-pie -Wl,--build-id=none -I"$REPO/userland" -T "$REPO/tools/build/user.ld" -o ima.elf "$REPO/userland/apps/ima.c"
"$CC" -march=rv64gc -mabi=lp64 -mcmodel=medany -ffreestanding -nostdlib -no-pie -Wl,--build-id=none -I"$REPO/userland" -T "$REPO/tools/build/user.ld" -o clock.elf "$REPO/userland/system/clock.c"
"$CC" -march=rv64gc -mabi=lp64 -mcmodel=medany -ffreestanding -nostdlib -no-pie -Wl,--build-id=none -I"$REPO/userland" -T "$REPO/tools/build/user.ld" -o saver.elf "$REPO/userland/system/saverprog.c"
"$CC" -march=rv64gc -mabi=lp64 -mcmodel=medany -ffreestanding -nostdlib -no-pie -Wl,--build-id=none -I"$REPO/userland" -T "$REPO/tools/build/user.ld" -o getty.elf "$REPO/userland/system/getty.c"
"$CC" -march=rv64gc -mabi=lp64 -mcmodel=medany -ffreestanding -nostdlib -no-pie -Wl,--build-id=none -I"$REPO/userland" -T "$REPO/tools/build/user.ld" -o vtcon.elf "$REPO/userland/system/vtcon.c" "$REPO/userland/system/screen.c"
"$CC" -march=rv64gc -mabi=lp64 -mcmodel=medany -ffreestanding -nostdlib -no-pie -Wl,--build-id=none -I"$REPO/userland" -T "$REPO/tools/build/user.ld" -o oledcon.elf "$REPO/userland/system/oledcon.c" "$REPO/userland/system/screen.c"
"$CC" -march=rv64gc -mabi=lp64 -mcmodel=medany -ffreestanding -nostdlib -no-pie -Wl,--build-id=none -I"$REPO/userland" -T "$REPO/tools/build/user.ld" -o ed.elf "$REPO/userland/apps/ed.c"
"$CC" -march=rv64gc -mabi=lp64 -mcmodel=medany -ffreestanding -nostdlib -no-pie -Wl,--build-id=none -I"$REPO/userland" -T "$REPO/tools/build/user.ld" -o ptr.elf "$REPO/tests/guest/ptr.c"
# wm はウィンドウマネージャの最小実装 (WM 段2、fb_claim/fb_flush)
"$CC" -march=rv64gc -mabi=lp64 -mcmodel=medany -ffreestanding -nostdlib -no-pie -Wl,--build-id=none -I"$REPO/userland" -T "$REPO/tools/build/user.ld" -o wm.elf "$REPO/userland/apps/wm.c"
# paint はごく簡単なお絵描き (fb_claim/fb_flush + input_event、シナリオ BP)
"$CC" -march=rv64gc -mabi=lp64 -mcmodel=medany -ffreestanding -nostdlib -no-pie -Wl,--build-id=none -I"$REPO/userland" -T "$REPO/tools/build/user.ld" -o paint.elf "$REPO/userland/apps/paint.c"
"$CC" -march=rv64gc -mabi=lp64 -mcmodel=medany -ffreestanding -nostdlib -no-pie -Wl,--build-id=none -I"$REPO/userland" -T "$REPO/tools/build/user.ld" -o seek.elf "$REPO/tests/guest/seek.c"
# fdtest は標準 fd (0/1/2) と dup2 / fd_kind の検証用 (シナリオ BA)
"$CC" -march=rv64gc -mabi=lp64 -mcmodel=medany -ffreestanding -nostdlib -no-pie -Wl,--build-id=none -I"$REPO/userland" -T "$REPO/tools/build/user.ld" -o fdtest.elf "$REPO/tests/guest/fdtest.c"
# redirtest は Nish のリダイレクト検証用 (シナリオ BC)
"$CC" -march=rv64gc -mabi=lp64 -mcmodel=medany -ffreestanding -nostdlib -no-pie -Wl,--build-id=none -I"$REPO/userland" -T "$REPO/tools/build/user.ld" -o redirtest.elf "$REPO/tests/guest/redirtest.c"
# stattest は stat 系 syscall (64 / 65) の検証用 (シナリオ BQ)
"$CC" -march=rv64gc -mabi=lp64 -mcmodel=medany -ffreestanding -nostdlib -no-pie -Wl,--build-id=none -I"$REPO/userland" -T "$REPO/tools/build/user.ld" -o stattest.elf "$REPO/tests/guest/stattest.c"
# pipetest はパイプ (pipe 67) の検証用 (シナリオ BS)
"$CC" -march=rv64gc -mabi=lp64 -mcmodel=medany -ffreestanding -nostdlib -no-pie -Wl,--build-id=none -I"$REPO/userland" -T "$REPO/tools/build/user.ld" -o pipetest.elf "$REPO/tests/guest/pipetest.c"
# iovtest は readv / writev (68 / 69) の検証用 (シナリオ CH)
"$CC" -march=rv64gc -mabi=lp64 -mcmodel=medany -ffreestanding -nostdlib -no-pie -Wl,--build-id=none -I"$REPO/userland" -T "$REPO/tools/build/user.ld" -o iovtest.elf "$REPO/tests/guest/iovtest.c"
# sigtest はシグナル (Ctrl-C / nikill) の検証用 (シナリオ BT)
"$CC" -march=rv64gc -mabi=lp64 -mcmodel=medany -ffreestanding -nostdlib -no-pie -Wl,--build-id=none -I"$REPO/userland" -T "$REPO/tools/build/user.ld" -o sigtest.elf "$REPO/tests/guest/sigtest.c"
# envtest / envold は環境変数段0・段1の検証用 (シナリオ CE)。envold は古い入口の互換確認
"$CC" -march=rv64gc -mabi=lp64 -mcmodel=medany -ffreestanding -nostdlib -no-pie -Wl,--build-id=none -I"$REPO/userland" -T "$REPO/tools/build/user.ld" -o envtest.elf "$REPO/tests/guest/envtest.c"
"$CC" -march=rv64gc -mabi=lp64 -mcmodel=medany -ffreestanding -nostdlib -no-pie -Wl,--build-id=none -I"$REPO/userland" -T "$REPO/tools/build/user.ld" -o envold.elf "$REPO/tests/guest/envold.c"
# devtest は /dev デバイスファイル段1の検証用 (シナリオ BM)
"$CC" -march=rv64gc -mabi=lp64 -mcmodel=medany -ffreestanding -nostdlib -no-pie -Wl,--build-id=none -I"$REPO/userland" -T "$REPO/tools/build/user.ld" -o devtest.elf "$REPO/tests/guest/devtest.c"
# mmaptest は匿名 mmap / munmap の検証用 (シナリオ BC)
"$CC" -march=rv64gc -mabi=lp64 -mcmodel=medany -ffreestanding -nostdlib -no-pie -Wl,--build-id=none -I"$REPO/userland" -T "$REPO/tools/build/user.ld" -o mmaptest.elf "$REPO/tests/guest/mmaptest.c"
# uux はホストブリッジ (syscall 59) の利用者 (シナリオ BD、doc/host-bridge-design.md)
"$CC" -march=rv64gc -mabi=lp64 -mcmodel=medany -ffreestanding -nostdlib -no-pie -Wl,--build-id=none -I"$REPO/userland" -T "$REPO/tools/build/user.ld" -o uux.elf "$REPO/userland/apps/uux.c"
# man はマニュアル表示 (rootfs 段1)。本体もページも
# ディスク側 (/usr/bin/man、/usr/share/man/) に置くので、
# ここでは ELF を作るだけで埋め込みには入れない
"$CC" -march=rv64gc -mabi=lp64 -mcmodel=medany -ffreestanding -nostdlib -no-pie -Wl,--build-id=none -I"$REPO/userland" -T "$REPO/tools/build/user.ld" -o man.elf "$REPO/userland/system/man.c"
# uname はカーネルのバージョンを出す小さいコマンド
# (kernel_version syscall 35、シナリオ BH)
"$CC" -march=rv64gc -mabi=lp64 -mcmodel=medany -ffreestanding -nostdlib -no-pie -Wl,--build-id=none -I"$REPO/userland" -T "$REPO/tools/build/user.ld" -o uname.elf "$REPO/userland/system/uname.c"
# locktest は open_ex / flock / fsync / ftruncate の検証用
# (シナリオ CL)
"$CC" -march=rv64gc -mabi=lp64 -mcmodel=medany -ffreestanding -nostdlib -no-pie -Wl,--build-id=none -I"$REPO/userland" -T "$REPO/tools/build/user.ld" -o locktest.elf "$REPO/tests/guest/locktest.c"
# fattest は FAT 読み位置キャッシュの検証用 (シナリオ BF)
"$CC" -march=rv64gc -mabi=lp64 -mcmodel=medany -ffreestanding -nostdlib -no-pie -Wl,--build-id=none -I"$REPO/userland" -T "$REPO/tools/build/user.ld" -o fattest.elf "$REPO/tests/guest/fattest.c"
"$CC" -march=rv64gc -mabi=lp64 -mcmodel=medany -ffreestanding -nostdlib -no-pie -Wl,--build-id=none -I"$REPO/userland" -T "$REPO/tools/build/user.ld" -o oled.elf "$REPO/userland/apps/oled.c"
"$CC" -march=rv64gc -mabi=lp64 -mcmodel=medany -ffreestanding -nostdlib -no-pie -Wl,--build-id=none -I"$REPO/userland" -T "$REPO/tools/build/user.ld" -o vol.elf "$REPO/userland/apps/vol.c"
"$CC" -march=rv64gc -mabi=lp64 -mcmodel=medany -ffreestanding -nostdlib -no-pie -Wl,--build-id=none -I"$REPO/userland" -T "$REPO/tools/build/user.ld" -o misalign.elf "$REPO/tests/guest/misalign.c"
"$CC" -march=rv64gc -mabi=lp64 -mcmodel=medany -ffreestanding -nostdlib -no-pie -Wl,--build-id=none -I"$REPO/userland" -T "$REPO/tools/build/user.ld" -o badinsn.elf "$REPO/tests/guest/badinsn.c"
"$CC" -march=rv64gc -mabi=lp64 -mcmodel=medany -ffreestanding -nostdlib -no-pie -Wl,--build-id=none -I"$REPO/userland" -T "$REPO/tools/build/user.ld" -o atest.elf "$REPO/tests/guest/atest.c"
# fptest だけは浮動小数点の検証用に lp64d (FP レジスタ渡しの ABI)
"$CC" -march=rv64gc -mabi=lp64d -mcmodel=medany -ffreestanding -nostdlib -no-pie -Wl,--build-id=none -I"$REPO/userland" -T "$REPO/tools/build/user.ld" -o fptest.elf "$REPO/tests/guest/fptest.c"
# tone は I2S 実体 (K210) の検証用 (test-k210.py K21)。
# サイン波を double の漸化式で作るので fptest と同じ lp64d
"$CC" -march=rv64gc -mabi=lp64d -mcmodel=medany -ffreestanding -nostdlib -no-pie -Wl,--build-id=none -I"$REPO/userland" -T "$REPO/tools/build/user.ld" -o tone.elf "$REPO/tests/guest/tone.c"
# slow / crash はジョブ制御 (段3) の検証用 (test.sh シナリオ X)
"$CC" -march=rv64gc -mabi=lp64 -mcmodel=medany -ffreestanding -nostdlib -no-pie -Wl,--build-id=none -I"$REPO/userland" -T "$REPO/tools/build/user.ld" -o slow.elf "$REPO/tests/guest/slow.c"
"$CC" -march=rv64gc -mabi=lp64 -mcmodel=medany -ffreestanding -nostdlib -no-pie -Wl,--build-id=none -I"$REPO/userland" -T "$REPO/tools/build/user.ld" -o crash.elf "$REPO/tests/guest/crash.c"
# nap / keywait は top 段2 (sleep_ms と getc タイムアウト) の検証用 (シナリオ AN)
"$CC" -march=rv64gc -mabi=lp64 -mcmodel=medany -ffreestanding -nostdlib -no-pie -Wl,--build-id=none -I"$REPO/userland" -T "$REPO/tools/build/user.ld" -o nap.elf "$REPO/tests/guest/nap.c"
"$CC" -march=rv64gc -mabi=lp64 -mcmodel=medany -ffreestanding -nostdlib -no-pie -Wl,--build-id=none -I"$REPO/userland" -T "$REPO/tools/build/user.ld" -o keywait.elf "$REPO/tests/guest/keywait.c"
# top は段3 の本体 (SYS_TASKS を 1 秒ごとに描き直す)
"$CC" -march=rv64gc -mabi=lp64 -mcmodel=medany -ffreestanding -nostdlib -no-pie -Wl,--build-id=none -I"$REPO/userland" -T "$REPO/tools/build/user.ld" -o top.elf "$REPO/userland/apps/top.c"
# sl は ls と打ち間違えた人のための蒸気機関車 (ジョーク。
# CSI 最小セットの利用者でもある)
"$CC" -march=rv64gc -mabi=lp64 -mcmodel=medany -ffreestanding -nostdlib -no-pie -Wl,--build-id=none -I"$REPO/userland" -T "$REPO/tools/build/user.ld" -o sl.elf "$REPO/userland/apps/sl.c"
# xmas はクリスマスツリーに雪が降るジョークコマンド
# (sl と同じく CSI 最小セット + 任意の ANSI カラー)。
# BGM の PCM 生成とアニメーションを Wasm エミュレータ
# 上でも実時間に近づけるため、ここだけ -O2 で組む
# (doc/wasm-audio-design.md の実測参照)
"$CC" -O2 -march=rv64gc -mabi=lp64 -mcmodel=medany -ffreestanding -nostdlib -no-pie -Wl,--build-id=none -I"$REPO/userland" -T "$REPO/tools/build/user.ld" -o xmas.elf "$REPO/userland/apps/xmas.c"
# copy は SD exec の実機確認用 (ELF を /mnt/sd へ運ぶ道具)
"$CC" -march=rv64gc -mabi=lp64 -mcmodel=medany -ffreestanding -nostdlib -no-pie -Wl,--build-id=none -I"$REPO/userland" -T "$REPO/tools/build/user.ld" -o copy.elf "$REPO/userland/apps/copy.c"
# gdemo / gjob は画面表示 (描画 syscall と窓) の検証用
# (test.sh シナリオ Y / Z、doc/gfx-design.md)
"$CC" -march=rv64gc -mabi=lp64 -mcmodel=medany -ffreestanding -nostdlib -no-pie -Wl,--build-id=none -I"$REPO/userland" -T "$REPO/tools/build/user.ld" -o gdemo.elf "$REPO/tests/guest/gdemo.c"
"$CC" -march=rv64gc -mabi=lp64 -mcmodel=medany -ffreestanding -nostdlib -no-pie -Wl,--build-id=none -I"$REPO/userland" -T "$REPO/tools/build/user.ld" -o gjob.elf "$REPO/tests/guest/gjob.c"

# Ikesu 合流テスト (test.sh シナリオ U) の素材は、Ikesu 側の
# ビルド成果物を借りてくる。OS リポジトリにはバイナリを
# 持ち込まない方針なので、ビルド時にここへコピーして
# embed.S / fs.c が -DIKESU_EMBED のときだけ取り込む。
# 素材が無いときは従来と完全に同じビルドになる (写しが
# 残っていると前回の素材が紛れるので、毎回まず消す)。
# 埋め込みは virt 向けだけ (ikesu.elf は K210 のデータ
# 領域には収まらない)。場所は IKESU_DIR で差し替え可能。
IKESU_DIR=${IKESU_DIR:-$REPO/../../ikesu}
IKESU_DEFINE=""
rm -f ikesu.elf player.wasm test.mp3
if [ "$BOARD" = virt ] \
    && [ -f "$IKESU_DIR/build/ikesu.elf" ] \
    && [ -f "$IKESU_DIR/build/player.wasm" ] \
    && [ -f "$IKESU_DIR/testdata/test.mp3" ]; then
    cp "$IKESU_DIR/build/ikesu.elf" ikesu.elf
    cp "$IKESU_DIR/build/player.wasm" player.wasm
    cp "$IKESU_DIR/testdata/test.mp3" test.mp3
    IKESU_DEFINE=-DIKESU_EMBED
    echo "build: ikesu materials embedded (IKESU_DIR=$IKESU_DIR)"
fi

# nami (音声ファイル再生プレーヤー、doc/nami-design.md) の
# 素材。nami は IwaC 製で、ビルドは $REPO/userland/nami/build-nami.sh が
# 担う (iwac --kosaba --elf → nori)。Ikesu と同じ流儀で、
# 成果物 ($REPO/userland/nami/nami.elf と $REPO/userland/nami/wavgen.elf) がそろって
# いるときだけ写して取り込み、無いときは従来どおり
# (test.sh のシナリオ AC は SKIP になる)
NAMI_DEFINE=""
rm -f nami.elf wavgen.elf
if [ -f "$REPO/userland/nami/nami.elf" ] && [ -f "$REPO/userland/nami/wavgen.elf" ]; then
    cp "$REPO/userland/nami/nami.elf" nami.elf
    cp "$REPO/userland/nami/wavgen.elf" wavgen.elf
    NAMI_DEFINE=-DNAMI_EMBED
    echo "build: nami materials embedded"
fi

# nami のステレオ検証 (test.sh シナリオ AC) の素材。Ikesu
# 側のテストデータ (44.1kHz ステレオ MP3) を借りてくる。
# OS リポジトリにバイナリを持ち込まない方針は ikesu 素材と
# 同じで、あるときだけ virt の SD イメージへ ST44.MP3 と
# して入れる (無いときは AC のステレオ部が無効になる)
rm -f st44.mp3
if [ -f "$IKESU_DIR/testdata/native/st44_128j.mp3" ]; then
    cp "$IKESU_DIR/testdata/native/st44_128j.mp3" st44.mp3
    echo "build: st44 material copied (nami stereo check)"
fi

# recv (シリアル経由のファイル受信、doc/recv-design.md)
# の素材。IwaC 製で、ビルドは $REPO/userland/apps/recv/build-recv.sh が担う。
# nami と同じ流儀で、成果物 ($REPO/userland/apps/recv/recv.elf) があるとき
# だけ写して取り込む
RECV_DEFINE=""
rm -f recv.elf
if [ -f "$REPO/userland/apps/recv/recv.elf" ]; then
    cp "$REPO/userland/apps/recv/recv.elf" recv.elf
    RECV_DEFINE=-DRECV_EMBED
    echo "build: recv materials embedded"
fi

# fnv (ファイルの FNV-1a-64 を出すコマンド) の素材。
# IwaC 製で、ビルドは $REPO/userland/apps/fnv/build-fnv.sh が担う。recv と
# 同じ流儀で、成果物 ($REPO/userland/apps/fnv/fnv.elf) があるときだけ
# 写して取り込む (無いときは test.sh のシナリオ BG が
# SKIP になる)
FNV_DEFINE=""
rm -f fnv.elf
if [ -f "$REPO/userland/apps/fnv/fnv.elf" ]; then
    cp "$REPO/userland/apps/fnv/fnv.elf" fnv.elf
    FNV_DEFINE=-DFNV_EMBED
    echo "build: fnv materials embedded"
fi

# karei (シンセ音源アプリ、doc/karei-design.md) の素材。
# IwaC 製で、ビルドは $REPO/userland/karei/build-karei.sh が担う。
# nami と同じ流儀で、成果物 ($REPO/userland/karei/karei.elf) があるとき
# だけ写して取り込む
KAREI_DEFINE=""
rm -f karei.elf
if [ -f "$REPO/userland/karei/karei.elf" ]; then
    cp "$REPO/userland/karei/karei.elf" karei.elf
    KAREI_DEFINE=-DKAREI_EMBED
    echo "build: karei materials embedded"
fi

# smfplay (SMF プレーヤー、doc/karei-design.md) の素材。
# karei と同じ流儀で、成果物 ($REPO/userland/karei/smfplay.elf) があるとき
# だけ写して取り込む
SMFPLAY_DEFINE=""
rm -f smfplay.elf
if [ -f "$REPO/userland/karei/smfplay.elf" ]; then
    cp "$REPO/userland/karei/smfplay.elf" smfplay.elf
    SMFPLAY_DEFINE=-DSMFPLAY_EMBED
    echo "build: smfplay materials embedded"
fi

# スクリーンセーバー (doc/screensaver-design.md) のテスト用
# 閾値。SAVER_TEST が設定されていれば -DSAVER_TEST を渡し、
# 無入力の閾値が 4 秒に差し替わる (シナリオ AD と K23 が
# このビルドで別途ビルドし直して使う。通常ビルドの
# 閾値は変わらない)
SAVER_DEFINE=""
if [ -n "${SAVER_TEST:-}" ]; then
    SAVER_DEFINE=-DSAVER_TEST
    echo "build: screensaver TEST threshold (4s)"
fi

# ウォッチドッグ (doc/trap-recovery-design.md 段3) のテスト用
# ビルド。WDT_TEST が設定されていれば -DWDT_TEST を渡し、
# 餌やりが 15 回で止まる (K30 が自動リセットを確認する。
# 通常ビルドでは止まらない)
WDT_DEFINE=""
if [ -n "${WDT_TEST:-}" ]; then
    WDT_DEFINE=-DWDT_TEST
    echo "build: watchdog TEST (feeding stops after 15 feeds)"
fi

if [ "$BOARD" = virt ]; then
    # FAT ドライバのテスト相手 (kernel/boards/virt/ramdisk.c が埋め込む)。
    # SD exec の検証用に user.elf を UPROG.ELF として取り込む
    # (doc/sd-exec-design.md 決め事6)。TEST.WAV は nami の
    # 検証用 (doc/nami-design.md) に生成して取り込む
    python3 "$REPO/tests/host/make_test_wav.py" test.wav
    SD_FILES="UPROG.ELF=user.elf TEST.WAV=test.wav"
    if [ -f st44.mp3 ]; then
        SD_FILES="$SD_FILES ST44.MP3=st44.mp3"
    fi
    # smfplay の検証素材 ($REPO/userland/karei/make_test_mid.py の生成物が
    # あるときだけ。st44 と同じ扱い)
    if [ -f "$REPO/userland/karei/SONG0.MID" ] && [ -f "$REPO/userland/karei/SONG1.MID" ]; then
        SD_FILES="$SD_FILES SONG0.MID="$REPO/userland/karei/SONG0.MID" SONG1.MID=$REPO/userland/karei/SONG1.MID"
        echo "build: smfplay test songs embedded in sd image"
    fi
    for f in SONG2.MID SONG3L.MID SONG3R.MID SONG4.MID SONG5.MID SONG6.MID SONG6B.MID SONG7.MID SONG7Z.MID SONG7B.MID SONG7BZ.MID SONG8.MID SONG9B.MID SONG10.MID SONG11.MID; do
        if [ -f "$REPO/userland/karei/$f" ]; then
            SD_FILES="$SD_FILES $f=$REPO/userland/karei/$f"
        fi
    done
    # レパートリー ($REPO/userland/karei/music/make_repertoire.py の生成物があれば)
    for f in MOZ545.MID MOZ331.MID; do
        if [ -f "$REPO/userland/karei/music/$f" ]; then
            SD_FILES="$SD_FILES $f=$REPO/userland/karei/music/$f"
        fi
    done
    python3 "$REPO/tools/image/make_sd_image.py" sd.img $SD_FILES
fi

# カーネルのバージョン文字列 (version.h)。人の呼び名に
# なる番号はリポジトリ直下の VERSION ファイルが正本で、
# 正確な出所は git の短いハッシュで示す。表示は
# 「0.2.0+build.<N> (<ハッシュ>)」の形に組み立てる
# (version.h)。ビルド番号 N は git rev-list --count HEAD
# (コミット総数) で、コミットごとに自動で単調増加する。
# ファイルへ書き戻さないのでリポジトリは汚れない。
# ハッシュは作業ツリーが汚れていれば -dirty を
# 付ける。git describe --dirty は追跡ファイルの変更だけ
# 見るので、未追跡の新規ソースも汚れとして数えるよう
# git status --porcelain でも確かめる (ビルド成果物は
# gitignore 済みなので汚れにならない)。git が無い・
# リポジトリでない環境では
# unknown になり、ビルドは壊れない。環境変数
# KERNEL_VERSION で明示もできる (再現ビルド用)。
# 生成ヘッダにしないのは、ハッシュが変わるたびに差分や
# 再ビルド判定を乱さないため
if [ -z "${KERNEL_VERSION:-}" ]; then
    KERNEL_VERSION=$(git describe --always --dirty --abbrev=7 2>/dev/null || echo unknown)
    case "$KERNEL_VERSION" in
        unknown|*-dirty) ;;
        *)
            if [ -n "$(git status --porcelain 2>/dev/null)" ]; then
                KERNEL_VERSION="$KERNEL_VERSION-dirty"
            fi
            ;;
    esac
fi
echo "build: KERNEL_VERSION=$KERNEL_VERSION"

# ビルド番号。環境変数 KOSABA_BUILD_NUMBER で明示もできる
# (Docker のように .git を持ち込めないビルドと再現ビルド用)。
# git が無い環境では unknown になり、ビルドは壊れない
if [ -z "${KOSABA_BUILD_NUMBER:-}" ]; then
    KOSABA_BUILD_NUMBER=$(git rev-list --count HEAD 2>/dev/null || echo unknown)
fi
case "$KOSABA_BUILD_NUMBER" in
    *[!0-9]*|"") KOSABA_BUILD_NUMBER=unknown ;;
esac
echo "build: KOSABA_BUILD_NUMBER=$KOSABA_BUILD_NUMBER"

# 番号は VERSION ファイルから読む。環境変数
# KOSABAOS_VERSION で明示もできる (再現ビルド用)。
# -D の文字列にそのまま入るので、数字とドットと
# ハイフンだけの素直な形以外は unknown に落とす
# (引用符の混入でビルドが壊れるのを避けるため)。
if [ -z "${KOSABAOS_VERSION:-}" ]; then
    KOSABAOS_VERSION=$(tr -d ' \t\r\n' < "$REPO/VERSION" 2>/dev/null || echo unknown)
fi
case "$KOSABAOS_VERSION" in
    *[!0-9A-Za-z.-]*|"") KOSABAOS_VERSION=unknown ;;
esac
echo "build: KOSABAOS_VERSION=$KOSABAOS_VERSION"

# カーネル版の数値成分。kfs の互換判定 (カーネル版 x fs 版の
# 組み合わせ表、doc/kosaba-fs-design.md) が使う。数字でない
# 版 (unknown 等) は 0.0.0 として渡し、表に当たらず弾かれる
KOSABA_KERNEL_MAJOR=$(echo "$KOSABAOS_VERSION" | cut -d. -f1)
KOSABA_KERNEL_MINOR=$(echo "$KOSABAOS_VERSION" | cut -d. -f2)
KOSABA_KERNEL_PATCH=$(echo "$KOSABAOS_VERSION" | cut -d. -f3 | cut -d- -f1)
for v in KOSABA_KERNEL_MAJOR KOSABA_KERNEL_MINOR KOSABA_KERNEL_PATCH; do
    eval "case \"\$$v\" in *[!0-9]*|\"\") $v=0 ;; esac"
done

# PID の上限。既定値は BSD 系 (OpenBSD / FreeBSD の
# PID_MAX) と同じ 99999 で、環境変数 KOSABA_PID_MAX で
# ビルド時に変えられる (上限で一周して空き番号を
# 再利用する。trap.c の pid_alloc)。起動時パラメータの
# 仕組みは現行カーネルに無いので当面はビルド時のみ。
# 数字でない値と、同時に存在しうる実行単位数に
# 近すぎる小さい値は、ビルドを壊す前にここで弾く
# (下限 32 の理由は trap.c のコメント)
KOSABA_PID_MAX=${KOSABA_PID_MAX:-99999}
case "$KOSABA_PID_MAX" in
    *[!0-9]*|"")
        echo "build: KOSABA_PID_MAX must be a number: $KOSABA_PID_MAX" >&2
        exit 1
        ;;
esac
if [ "$KOSABA_PID_MAX" -lt 32 ]; then
    echo "build: KOSABA_PID_MAX must be at least 32: $KOSABA_PID_MAX" >&2
    exit 1
fi
echo "build: KOSABA_PID_MAX=$KOSABA_PID_MAX"

"$CC" -march=rv64gc -mabi=lp64 -mcmodel=medany -ffreestanding -nostdlib -no-pie -Wl,--build-id=none -DKERNEL_VERSION="\"$KERNEL_VERSION\"" -DKOSABAOS_VERSION="\"$KOSABAOS_VERSION\"" -DKOSABA_BUILD_NUMBER="\"$KOSABA_BUILD_NUMBER\"" -DKOSABA_PID_MAX=$KOSABA_PID_MAX -DKOSABA_KERNEL_MAJOR=$KOSABA_KERNEL_MAJOR -DKOSABA_KERNEL_MINOR=$KOSABA_KERNEL_MINOR -DKOSABA_KERNEL_PATCH=$KOSABA_KERNEL_PATCH $IKESU_DEFINE $NAMI_DEFINE $RECV_DEFINE $FNV_DEFINE $KAREI_DEFINE $SMFPLAY_DEFINE $SAVER_DEFINE $WDT_DEFINE -I"$KCOMMON" -I"$KARCH" -I"$KBOARDS/$BOARD" -I"$OUT" -T "$KBOARDS/$BOARD/kernel.ld" -o kernel.elf "$KBOARDS/$BOARD"/*.S "$KCOMMON/kernel.c" "$KBOARDS/$BOARD"/*.c "$KARCH/trap.S" "$KARCH/trap.c" "$KARCH/uaccess.c" "$KARCH/vm.c" "$KCOMMON/page.c" "$KCOMMON/mem.c" "$KCOMMON/klog.c" "$KCOMMON/time.c" "$KARCH/user.S" "$KARCH/embed.S" "$KCOMMON/proc.c" "$KCOMMON/uproc.c" "$KCOMMON/syscall.c" "$KARCH/switch.S" "$KCOMMON/elf.c" "$KCOMMON/fs.c" "$KCOMMON/fat.c" "$KCOMMON/vfs.c" "$KCOMMON/path.c" "$KCOMMON/fd.c" "$KCOMMON/kfs.c" "$KCOMMON/gfx.c" "$KCOMMON/audio.c" "$KCOMMON/saver.c" "$KCOMMON/ssd1315.c" "$KARCH/smp.c" "$KCOMMON/input.c" "$KCOMMON/console.c" "$KCOMMON/signal.c" "$KCOMMON/bridge.c" "$KCOMMON/display.c" "$KCOMMON/host_audio.c"
"$OBJCOPY" -O binary kernel.elf kernel.bin
# Boot check can be skipped with BUILD_NO_RUN=1 (test.sh does this:
# its scenarios cover the boot, and QEMU's raw terminal mode makes
# Ctrl-C stop working while it runs). Non-virt boards have no QEMU
# boot check here; their kernel.bin is flashed to the real board.
if [ -z "${BUILD_NO_RUN:-}" ] && [ "$BOARD" = virt ]; then
    timeout 5 "$QEMU" -machine virt -bios default -kernel kernel.bin -m 128M -nographic || true
fi

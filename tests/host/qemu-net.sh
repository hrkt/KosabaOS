#!/bin/sh
# qemu-net.sh -- KosabaOS (virt 版) を QEMU で常駐起動し、シリアル
# コンソールを TCP ポートに出すための小さい道具。実機のシリアルに
# つないでいるのと同じ状態を、ネットワーク越しに作る。
# 背景と使い方は doc/qemu-net.md。
#
#   ./qemu-net.sh start    起動 (カーネルが無ければ virt 版をビルド)
#   ./qemu-net.sh stop     停止
#   ./qemu-net.sh status   状態と接続先を表示
#   ./qemu-net.sh attach   この端末をコンソールへつなぐ (Ctrl-] で離脱)
#
# 環境変数:
#   QEMU          qemu-system-riscv64 の場所 (既定: リポジトリの
#                 tools、~/tools、PATH の順に探す)
#   KERNEL        起動する kernel.bin (既定: build/riscv64/kernel.bin)
#   KOSABA_PORT   待ち受けポート (既定 4321)
#   KOSABA_BIND   待ち受けアドレス (既定: tailscale の IPv4、
#                 無ければ 127.0.0.1。認証は無いので、公開網へは
#                 出さないこと。あえて出すときだけ 0.0.0.0)
#   KOSABA_STATE  pidfile とシリアルログの置き場 (既定 ~/.kosaba-qemu)
#   KOSABA_TELNET 1 で chardev を telnet モードにする (既定は raw、
#                 つまりシリアルのバイト列そのまま)
#   KOSABA_SD     /mnt/sd として見せるイメージファイル (virtio-blk。
#                 既定は $KOSABA_STATE/sd.img で、無ければ空の
#                 FAT イメージを作る。none で無効: その場合は
#                 カーネル内蔵の RAM イメージが /mnt/sd になる)

set -u
SCRIPT_DIR=$(cd "$(dirname "$0")" && pwd)
STATE=${KOSABA_STATE:-"$HOME/.kosaba-qemu"}
PORT=${KOSABA_PORT:-4321}
PIDFILE="$STATE/qemu.pid"
SERLOG="$STATE/serial.log"

find_qemu() {
    if [ -n "${QEMU:-}" ]; then echo "$QEMU"; return; fi
    for c in "$SCRIPT_DIR/../../tools/qemu/qemu-system-riscv64" \
             "$HOME/tools/qemu/qemu-system-riscv64"; do
        if [ -x "$c" ]; then echo "$c"; return; fi
    done
    command -v qemu-system-riscv64 2>/dev/null || true
}

find_bind() {
    if [ -n "${KOSABA_BIND:-}" ]; then echo "$KOSABA_BIND"; return; fi
    ip=$(tailscale ip -4 2>/dev/null | head -1)
    if [ -n "$ip" ]; then echo "$ip"; else echo "127.0.0.1"; fi
}

running_pid() {
    if [ -f "$PIDFILE" ]; then
        p=$(cat "$PIDFILE" 2>/dev/null || true)
        if [ -n "$p" ] && kill -0 "$p" 2>/dev/null; then
            echo "$p"; return 0
        fi
    fi
    return 1
}

SD_PATH=${KOSABA_SD:-"$STATE/sd.img"}

# /mnt/sd 用の QEMU 引数を出す (イメージが無ければ作る)。
# 引数は空白区切りの文字列で返し、呼び出し側で分割する
sd_args() {
    if [ "$SD_PATH" = "none" ]; then
        return 0
    fi
    if [ ! -f "$SD_PATH" ]; then
        mk="$SCRIPT_DIR/../../tools/image/make_sd_image.py"
        if [ -f "$mk" ]; then
            echo "sd イメージを作る: $SD_PATH" >&2
            python3 "$mk" "$SD_PATH" >&2 || return 1
        else
            echo "sd イメージが無く make_sd_image.py も無いので、/mnt/sd は RAM イメージで起動する" >&2
            return 0
        fi
    fi
    echo "-drive file=$SD_PATH,format=raw,if=none,id=vblk0 -device virtio-blk-device,drive=vblk0"
}

cmd_start() {
    if p=$(running_pid); then
        echo "already running (pid $p)"
        cmd_status
        return 0
    fi
    qemu=$(find_qemu)
    if [ -z "$qemu" ]; then
        echo "qemu-system-riscv64 が見つからない (QEMU 環境変数で指定できる)" >&2
        return 1
    fi
    kernel=${KERNEL:-"$SCRIPT_DIR/../../build/riscv64/kernel.bin"}
    if [ ! -f "$kernel" ]; then
        echo "kernel.bin が無いので BOARD=virt でビルドする"
        (cd "$SCRIPT_DIR/../.." && BOARD=virt BUILD_NO_RUN=1 ./build.sh) || return 1
    fi
    bind=$(find_bind)
    mkdir -p "$STATE"
    telnet_opt=""
    if [ "${KOSABA_TELNET:-0}" = "1" ]; then telnet_opt=",telnet=on"; fi
    drive_args=$(sd_args) || return 1
    # $drive_args は意図的に分割して QEMU へ渡す
    "$qemu" -machine virt -bios default -kernel "$kernel" -m 128M \
        -display none -monitor none \
        -chardev "socket,id=ser0,host=$bind,port=$PORT,server=on,wait=off$telnet_opt,logfile=$SERLOG" \
        -serial chardev:ser0 \
        $drive_args \
        -daemonize -pidfile "$PIDFILE"
    sleep 1
    if p=$(running_pid); then
        echo "started (pid $p)"
        echo "console: $bind:$PORT (raw serial over TCP)"
        echo "attach:  $0 attach / TeraTerm からは $bind のポート $PORT へ (raw)"
    else
        echo "起動に失敗した。QEMU の出力を確認すること" >&2
        return 1
    fi
}

cmd_stop() {
    if p=$(running_pid); then
        kill "$p" 2>/dev/null || true
        sleep 1
        kill -9 "$p" 2>/dev/null || true
        rm -f "$PIDFILE"
        echo "stopped (pid $p)"
    else
        echo "not running"
    fi
}

cmd_status() {
    bind=$(find_bind)
    if p=$(running_pid); then
        echo "running (pid $p)"
    else
        echo "not running"
    fi
    echo "console: $bind:$PORT"
    echo "serial log: $SERLOG"
    if [ "$SD_PATH" = "none" ]; then
        echo "sd: none (RAM イメージ)"
    else
        echo "sd: $SD_PATH"
    fi
}

cmd_attach() {
    if ! running_pid >/dev/null; then
        echo "動いていない。先に $0 start" >&2
        return 1
    fi
    bind=$(find_bind)
    host=$bind
    if [ "$host" = "0.0.0.0" ]; then host="127.0.0.1"; fi
    echo "attach 先: $host:$PORT (離脱は Ctrl-])" >&2
    # 端末側の入力は fd 3 で渡す (python の stdin は heredoc の
    # プログラム受け取りに使うので、そのままでは端末を読めない)
    KOSABA_ATTACH_HOST=$host KOSABA_ATTACH_PORT=$PORT python3 - 3<&0 <<'PYEOF'
import os, socket, sys, select

host = os.environ["KOSABA_ATTACH_HOST"]
port = int(os.environ["KOSABA_ATTACH_PORT"])
s = socket.create_connection((host, port), timeout=10)
s.setblocking(False)

INFD = 3  # 端末 (またはパイプ) は fd 3 から読む
tty = os.isatty(INFD)
old = None
if tty:
    import termios, tty as tt
    old = termios.tcgetattr(INFD)
    tt.setraw(INFD)

out = sys.stdout.buffer
prev = 0
try:
    while True:
        r, _, _ = select.select([s, INFD], [], [], 0.2)
        if s in r:
            try:
                data = s.recv(4096)
            except BlockingIOError:
                data = b""
            if not data:
                break
            # ゲストの改行は LF だけ。端末は raw モードで
            # ONLCR が効かないので CR を補い、表示が段々に
            # ならないようにする (CR が既にある場合は素通し)
            conv = bytearray()
            for b in data:
                if b == 10 and prev != 13:
                    conv += b"\r"
                conv.append(b)
                prev = b
            out.write(bytes(conv))
            out.flush()
        if INFD in r:
            data = os.read(INFD, 1024)
            if not data:
                break
            if b"\x1d" in data:  # Ctrl-] で離脱
                break
            s.sendall(data)
finally:
    if tty and old is not None:
        import termios
        termios.tcsetattr(INFD, termios.TCSADRAIN, old)
    s.close()
print("\n(detached)", file=sys.stderr)
PYEOF
}

case "${1:-}" in
    start)  cmd_start ;;
    stop)   cmd_stop ;;
    status) cmd_status ;;
    attach) cmd_attach ;;
    *)
        echo "usage: $0 {start|stop|status|attach}" >&2
        exit 2
        ;;
esac

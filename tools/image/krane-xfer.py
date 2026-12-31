#!/usr/bin/env python3
"""krane-xfer.py -- USB CDC-ACM 仮想シリアル (TCP コンソールブリッジ経由) で KosabaOS (krane) と
ファイル送受信 (~put / ~get) およびボード調査コマンド (~xhci 等) を行う補助ツール。

参照仕様 (doc/clean-room.md 準拠):
  - RFC 4648 §4 (Base64 符号化)
  - IEEE 802.3 CRC32 (zlib.crc32)

使い方:
  python3 tools/image/krane-xfer.py <HOST> put [-x] <LOCAL_FILE> <REMOTE_PATH>
  python3 tools/image/krane-xfer.py <HOST> get <REMOTE_PATH> <LOCAL_FILE>
  python3 tools/image/krane-xfer.py <HOST> cmd "<~xhci 等>"

例:
  python3 tools/image/krane-xfer.py 192.168.10.101 put hello.c /hello.c
  python3 tools/image/krane-xfer.py 192.168.10.101 put -x a.out /bin/hello
  python3 tools/image/krane-xfer.py 192.168.10.101 get /hello.c hello_back.c
  python3 tools/image/krane-xfer.py 192.168.10.101 cmd "~xhci"
"""

import base64
import socket
import sys
import time
import zlib


def connect(host: str, port: int = 2323) -> socket.socket:
    s = socket.create_connection((host, port), timeout=10.0)
    s.settimeout(0.4)
    # 接続直後のリプレイ (hist_replay) を読み飛ばす
    end = time.time() + 0.6
    while time.time() < end:
        try:
            data = s.recv(4096)
            if not data:
                break
        except socket.timeout:
            break
    s.settimeout(10.0)
    return s


def read_line(s: socket.socket, buf: bytearray) -> str:
    while True:
        nl = buf.find(b"\n")
        if nl >= 0:
            line = bytes(buf[:nl]).decode("utf-8", errors="replace").rstrip("\r")
            del buf[: nl + 1]
            return line
        chunk = s.recv(4096)
        if not chunk:
            raise EOFError("connection closed")
        buf.extend(chunk)


def do_put(host: str, port: int, local_path: str, remote_path: str, make_exec: bool) -> int:
    with open(local_path, "rb") as f:
        data = f.read()
    expected_crc = f"{zlib.crc32(data) & 0xFFFFFFFF:08x}"

    s = connect(host, port)
    buf = bytearray()
    flag = " x" if make_exec else ""
    s.sendall(f"~put {remote_path}{flag}\n".encode())

    while True:
        line = read_line(s, buf)
        if line == "PUT_READY":
            break
        if line.startswith("PUT_ERR"):
            print(line, file=sys.stderr)
            s.close()
            return 1

    # 45 バイト -> Base64 60 文字ずつ送信し、1 行ごとに OK を待つ (USB 64B バッファ溢れ防止)
    chunk_sz = 45
    sent = 0
    for off in range(0, len(data), chunk_sz):
        b64 = base64.b64encode(data[off : off + chunk_sz]).decode("ascii")
        s.sendall((b64 + "\n").encode("ascii"))
        while True:
            ack = read_line(s, buf)
            if ack == "OK":
                break
            if ack.startswith("PUT_ERR"):
                print(ack, file=sys.stderr)
                s.close()
                return 1
        sent = min(len(data), off + chunk_sz)
        if sent == len(data) or (off // chunk_sz) % 20 == 0:
            print(f"\rput: {sent}/{len(data)} bytes", end="", flush=True)

    s.sendall(b".\n")
    print()
    while True:
        line = read_line(s, buf)
        if line.startswith("PUT_DONE"):
            print(line)
            s.close()
            if f"crc={expected_crc}" not in line:
                print(f"CRC mismatch! local={expected_crc}", file=sys.stderr)
                return 1
            return 0
        if line.startswith("PUT_ERR"):
            print(line, file=sys.stderr)
            s.close()
            return 1


def do_get(host: str, port: int, remote_path: str, local_path: str) -> int:
    s = connect(host, port)
    buf = bytearray()
    s.sendall(f"~get {remote_path}\n".encode())

    while True:
        line = read_line(s, buf)
        if line.startswith("GET_BEGIN"):
            print(line)
            break
        if line.startswith("GET_ERR"):
            print(line, file=sys.stderr)
            s.close()
            return 1

    out = bytearray()
    remote_crc = ""
    while True:
        line = read_line(s, buf)
        if line.startswith("GET_END"):
            print(line)
            if "crc=" in line:
                remote_crc = line.split("crc=", 1)[1].strip()[:8]
            break
        if line:
            out.extend(base64.b64decode(line))

    s.close()
    local_crc = f"{zlib.crc32(out) & 0xFFFFFFFF:08x}"
    if remote_crc and local_crc != remote_crc:
        print(f"CRC mismatch! local={local_crc} remote={remote_crc}", file=sys.stderr)
        return 1
    with open(local_path, "wb") as f:
        f.write(out)
    print(f"saved {len(out)} bytes to {local_path} (crc={local_crc} OK)")
    return 0


def do_cmd(host: str, port: int, cmd_str: str) -> int:
    s = connect(host, port)
    s.sendall((cmd_str.rstrip("\r\n") + "\n").encode())
    s.settimeout(0.8)
    out = bytearray()
    end = time.time() + 6.0
    while time.time() < end:
        try:
            chunk = s.recv(4096)
            if not chunk:
                break
            out.extend(chunk)
            if b"nish> " in out:
                break
        except socket.timeout:
            if out:
                break
    s.close()
    sys.stdout.write(out.decode("utf-8", errors="replace"))
    return 0


def main() -> int:
    args = sys.argv[1:]
    if len(args) < 3:
        print(__doc__, file=sys.stderr)
        return 2
    host = args[0]
    port = 2323
    if ":" in host:
        host, p = host.rsplit(":", 1)
        port = int(p)
    sub = args[1]
    if sub == "put":
        make_exec = False
        rest = args[2:]
        if rest and rest[0] == "-x":
            make_exec = True
            rest = rest[1:]
        if len(rest) != 2:
            print("usage: krane-xfer.py <HOST> put [-x] <LOCAL> <REMOTE>", file=sys.stderr)
            return 2
        return do_put(host, port, rest[0], rest[1], make_exec)
    if sub == "get":
        if len(args) != 4:
            print("usage: krane-xfer.py <HOST> get <REMOTE> <LOCAL>", file=sys.stderr)
            return 2
        return do_get(host, port, args[2], args[3])
    if sub == "cmd":
        return do_cmd(host, port, " ".join(args[2:]))
    print(__doc__, file=sys.stderr)
    return 2


if __name__ == "__main__":
    sys.exit(main())

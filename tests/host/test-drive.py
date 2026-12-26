#!/usr/bin/env python3
# test-drive.py -- test.sh のシナリオ駆動ドライバ
#
# QEMU を 1 シナリオ分起動し、標準入力から読んだステップ列
# (wait / send / sleep / quiet / sendfile) で対話的に駆動する。
# かつて test.sh は「sleep で間を取って入力を流し、timeout
# まで QEMU を回す」形で、待ち時間が全体の大半を占めていた。
# ここでは出力にマーカーが現れたら次を送るイベント駆動にし、
# 最後のステップが済んだら出力の静止を少し待って QEMU を
# 止める (早期終了)。判定 (check_order 等) は test.sh 側の
# 従来どおりで、このドライバはログを残すだけ。
#
# ステップの書式 (1 行 1 ステップ、# はコメント):
#   wait <文字列>     出力に文字列が現れるまで待つ。探索は
#                     前回の wait が消費した位置の続きから
#                     (check_order と同じ順序の意味)
#   sync <文字列>     出力のどこかに文字列が現れるまで待つ
#                     (消費位置は動かさない)。プロンプトより
#                     前後どちらにも出うる印を待つのに使う。
#                     起動完了はプロンプト自体が印になる
#                     (getty が常駐の初期化を待ってから Nish
#                     を起こすため) ので、冒頭は wait nish>
#   send <文字列>     文字列を送る。\n \033 \177 \200 の
#                     ようなエスケープが使える
#   sendfile <パス>   ファイルの中身をそのまま送る
#   sleep <秒>        実時間で待つ (時刻の前進そのものが
#                     意味を持つシナリオ用)
#   quiet <秒>        出力がその秒数止まるまで待つ
#
# マーカーが来ない場合は --timeout で打ち切り、QEMU を
# 止めて非 0 で終わる (test.sh 側の判定が FAIL になる)。

import argparse
import codecs
import os
import select
import subprocess
import sys
import time


def parse_steps(text):
    steps = []
    for line in text.splitlines():
        line = line.rstrip("\n")
        if not line.strip() or line.lstrip().startswith("#"):
            continue
        cmd, _, arg = line.partition(" ")
        steps.append((cmd, arg))
    return steps


class Driver:
    def __init__(self, qemu_cmd, log_path, timeout):
        self.log = open(log_path, "wb")
        self.proc = subprocess.Popen(
            qemu_cmd, stdin=subprocess.PIPE, stdout=subprocess.PIPE,
            stderr=subprocess.STDOUT)
        self.buf = bytearray()   # これまでの全出力
        self.cursor = 0          # wait が消費した位置
        self.deadline = time.monotonic() + timeout
        self.last_output = time.monotonic()

    def pump(self, wait_s):
        """wait_s 秒まで出力を読み、ログとバッファへ足す。
        出力が来たら True。"""
        fd = self.proc.stdout.fileno()
        r, _, _ = select.select([fd], [], [], wait_s)
        if not r:
            return False
        chunk = os.read(fd, 65536)
        if not chunk:
            return False
        self.log.write(chunk)
        self.log.flush()
        self.buf += chunk
        self.last_output = time.monotonic()
        return True

    def remaining(self):
        return self.deadline - time.monotonic()

    def wait_for(self, marker, sync=False):
        needle = marker.encode()
        while True:
            at = self.buf.find(needle, 0 if sync else self.cursor)
            if at >= 0:
                if sync:
                    # 起動完了の印はプロンプトの前後どちらにも
                    # 出うる。ここまでの出力は消費済みにして、
                    # 次の wait が古いプロンプトに当たらない
                    # ようにする
                    self.cursor = max(self.cursor, len(self.buf))
                else:
                    self.cursor = at + len(needle)
                return True
            if self.remaining() <= 0 or self.proc.poll() is not None:
                return False
            self.pump(min(0.05, max(0.0, self.remaining())))

    def sleep(self, seconds):
        end = min(time.monotonic() + seconds, self.deadline)
        while time.monotonic() < end:
            self.pump(min(0.05, end - time.monotonic()))

    def quiet(self, seconds):
        # 出力が seconds 秒止まるまで待つ (上限は全体の期限)
        while self.remaining() > 0:
            idle = time.monotonic() - self.last_output
            if idle >= seconds:
                return
            self.pump(min(0.05, seconds - idle))

    def send(self, data):
        try:
            self.proc.stdin.write(data)
            self.proc.stdin.flush()
        except (BrokenPipeError, ValueError):
            pass

    def finish(self):
        # 最後のステップの後、出力が静止するのを少し待って
        # から止める。出現回数・不在の判定が、遅れて来る
        # 出力で甘くならないための間
        self.quiet(0.3)
        try:
            self.proc.terminate()
            self.proc.wait(timeout=2)
        except subprocess.TimeoutExpired:
            self.proc.kill()
            self.proc.wait()
        # 止めた後にパイプへ残った分もログへ回収する
        fd = self.proc.stdout.fileno()
        while True:
            r, _, _ = select.select([fd], [], [], 0.1)
            if not r:
                break
            chunk = os.read(fd, 65536)
            if not chunk:
                break
            self.log.write(chunk)
        self.log.close()


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--log", required=True)
    ap.add_argument("--timeout", type=float, required=True)
    ap.add_argument("--qemu", required=True)
    ap.add_argument("--arch", default="riscv64",
                    choices=("riscv64", "arm64"))
    ap.add_argument("extra", nargs="*",
                    help="QEMU への追加引数 (-smp 2 等)")
    args = ap.parse_args()

    steps = parse_steps(sys.stdin.read())

    if args.arch == "arm64":
        cmd = [args.qemu, "-machine", "virt,gic-version=3",
               "-cpu", "cortex-a53"]
        if "-serial" not in args.extra:
            cmd += ["-nographic"]
        cmd += args.extra
        cmd += ["-kernel", "kernel.elf", "-m", "256M"]
    else:
        cmd = [args.qemu, "-machine", "virt"]
        # -serial を明示するシナリオ (AL) 以外は -nographic の
        # stdio mux を使う (従来どおり)。Ctrl-A (0x01) を mux が
        # 食う注意も従来どおりで、送るバイト列側で避ける
        if "-serial" not in args.extra:
            cmd += ["-nographic"]
        cmd += args.extra
        cmd += ["-bios", "default", "-kernel", "kernel.bin",
                "-m", "128M"]

    drv = Driver(cmd, args.log, args.timeout)
    ok = True
    for cmd_name, arg in steps:
        if drv.remaining() <= 0:
            print(f"drive: timeout before step: {cmd_name} {arg}",
                  file=sys.stderr)
            ok = False
            break
        if cmd_name in ("wait", "sync"):
            if not drv.wait_for(arg, sync=(cmd_name == "sync")):
                print(f"drive: timeout waiting for: {arg!r} "
                      f"(log: {args.log})", file=sys.stderr)
                ok = False
                break
        elif cmd_name == "send":
            data = codecs.escape_decode(arg.encode())[0]
            drv.send(data)
        elif cmd_name == "sendfile":
            with open(arg, "rb") as f:
                drv.send(f.read())
        elif cmd_name == "sleep":
            drv.sleep(float(arg))
        elif cmd_name == "quiet":
            drv.quiet(float(arg))
        else:
            print(f"drive: unknown step: {cmd_name}", file=sys.stderr)
            ok = False
            break
    drv.finish()
    return 0 if ok else 1


if __name__ == "__main__":
    sys.exit(main())

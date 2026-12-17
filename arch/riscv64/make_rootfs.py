#!/usr/bin/env python3
"""rootfs ツリーと rootfs.img を作る (doc/rootfs-design.md 段0)。

配置の正本は rootfs-manifest.txt。ビルド済みの成果物
(arch/riscv64/ 直下の *.elf 等) を読み、次を作る:

  rootfs/KOSABA/...   配置済みツリー (論理名のまま。
                      実機カードへのファイル同期の元になる)
  rootfs.img          FAT32 イメージ (virtio-blk・デモ・
                      空カードへの初期投入用)。論理名は
                      LFN、8.3 別名は決定的に割り当て、
                      実行可能なものは別名が .ELF になる

ツリーとイメージの両方に KOSABA/VERSION.TXT と
KOSABA/MANIFEST.TXT が入る。MANIFEST は論理配置・別名・
大きさ・SHA-256・FNV-1a-64 の一覧で、自分自身は含めない
(自分のハッシュは書けないため)。

生成は決定的: 同じ成果物からは同じバイト列のイメージに
なる。生成直後に check_sd_image.py 相当の独立検証を
回し、全ファイルのバイト一致まで見る (--no-check で省略)。

使い方:
  ./build.sh で成果物を作ってから
  python3 make_rootfs.py [--board virt|k210]
                         [--kernel-version HASH]
                         [--size-mib N] [--out-dir DIR]
"""

import argparse
import hashlib
import os
import shutil
import subprocess
import sys

import make_sd_image

HERE = os.path.dirname(os.path.abspath(__file__))
MANIFEST = os.path.join(HERE, "rootfs-manifest.txt")
FORMAT_VERSION = 1
# fs.c の hello.txt と同じ本文 (段0では複製の姿をそろえる)
HELLO = (b"Hello from the KosabaOS RAM filesystem.\n"
         b"This file lives only in memory (for now).\n")


def fnv1a64(data):
    """fnv コマンドと同じ FNV-1a-64 (ゲスト側照合用)。"""
    h = 0xCBF29CE484222325
    for b in data:
        h ^= b
        h = (h * 0x100000001B3) & 0xFFFFFFFFFFFFFFFF
    return "%016x" % h


def read_manifest(board):
    """マニフェストを読み、対象ボードの行だけを返す。"""
    rows = []
    with open(MANIFEST, encoding="utf-8") as f:
        for lineno, line in enumerate(f, 1):
            line = line.split("#", 1)[0].strip()
            if not line:
                continue
            cols = line.split()
            if len(cols) != 5:
                raise SystemExit(
                    "rootfs-manifest.txt:%d: 列は 5 つ要る: %s"
                    % (lineno, line))
            logical, artifact, kind, req, boards = cols
            if kind not in ("exec", "file"):
                raise SystemExit(
                    "rootfs-manifest.txt:%d: 種別が不正: %s"
                    % (lineno, kind))
            if boards not in ("all", "virt", "k210"):
                raise SystemExit(
                    "rootfs-manifest.txt:%d: 対象ボードが不正: %s"
                    % (lineno, boards))
            if boards != "all" and boards != board:
                continue
            rows.append((logical, artifact, kind, req))
    seen = set()
    for logical, _, _, _ in rows:
        if logical in seen:
            raise SystemExit("論理配置が重なっている: " + logical)
        seen.add(logical)
    return rows


def collect(rows):
    """成果物の中身を集める。素材の組は全部そろうか全部無いか。"""
    groups = {}
    for logical, artifact, kind, req in rows:
        if req.startswith("optional:"):
            groups.setdefault(req.split(":", 1)[1], []).append(
                (logical, artifact))
    skip = set()
    for group, members in sorted(groups.items()):
        present = [a for _, a in members
                   if os.path.exists(os.path.join(HERE, a))]
        if not present:
            skip.update(logical for logical, _ in members)
            print("rootfs: 素材 %s が無いので %d 件を入れない"
                  % (group, len(members)))
        elif len(present) != len(members):
            raise SystemExit(
                "素材 %s が一部だけある (%s)。古い素材の紛れ込み"
                "を避けるため止める" % (group, ", ".join(present)))
    files = []          # (論理配置, 中身, 実行可能か)
    for logical, artifact, kind, req in rows:
        if logical in skip:
            continue
        if artifact == "@hello":
            data = HELLO
        else:
            path = os.path.join(HERE, artifact)
            if not os.path.exists(path):
                raise SystemExit(
                    "成果物が無い: %s (%s)。先に ./build.sh を回す"
                    % (artifact, logical))
            with open(path, "rb") as f:
                data = f.read()
        files.append((logical, data, kind == "exec"))
    return files


def alias_paths(files):
    """論理配置から物理配置 (KOSABA/ 配下の別名) を決める。

    イメージ生成側 (make_sd_image) と同じ割り当て規則・
    同じ順序 (ディレクトリごとに名前順) で別名を引く。
    MANIFEST.TXT に書く別名とイメージ内の別名がずれない
    ことが大事。VERSION.TXT / MANIFEST.TXT も同じ土俵で
    割り当てる。
    """
    # 木を作る: 節は [実行可能か, 子の辞書]
    tree = [False, {}]

    def add(path, executable):
        node = tree
        for part in path.split("/"):
            node = node[1].setdefault(part, [False, {}])
        node[0] = executable

    for logical, _, executable in files:
        add("KOSABA/" + logical, executable)
    add("KOSABA/VERSION.TXT", False)
    add("KOSABA/MANIFEST.TXT", False)
    # 空でも作るディレクトリ (man ページの置き場)
    add("KOSABA/share/man", False)

    alias_of = {}

    def walk(node, logical_dir, alias_dir):
        taken = set()
        for name in sorted(node[1]):
            child = node[1][name]
            alias = make_sd_image.alias_display(
                make_sd_image.make_alias(name, child[0], taken))
            child_logical = (logical_dir + "/" + name).strip("/")
            child_alias = (alias_dir + "/" + alias).strip("/")
            alias_of[child_logical] = child_alias
            walk(child, child_logical, child_alias)

    walk(tree, "", "")
    return alias_of


def main():
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--board", default="virt",
                    choices=("virt", "k210"))
    ap.add_argument("--kernel-version", default="unknown",
                    help="VERSION.TXT に書くカーネルの版")
    ap.add_argument("--build-number", default=None,
                    help="VERSION.TXT に書くビルド番号 "
                         "(省略時は git rev-list --count HEAD)")
    ap.add_argument("--size-mib", type=int, default=8)
    ap.add_argument("--out-dir", default=HERE,
                    help="rootfs/ と rootfs.img の置き場所")
    ap.add_argument("--no-check", action="store_true",
                    help="生成直後の独立検証を省略する")
    args = ap.parse_args()

    files = collect(read_manifest(args.board))
    alias_of = alias_paths(files)

    # 番号はリポジトリ直下の VERSION が正本。カーネルと
    # rootfs が同じ番号を名乗ることで、対応が目で分かる。
    # 読めなければ unknown (生成は壊れない)
    try:
        with open(os.path.join(HERE, "..", "..", "VERSION"),
                  encoding="utf-8") as f:
            number = f.read().strip()
    except OSError:
        number = "unknown"
    if not number or any(c in number for c in " \t\r\n"):
        number = "unknown"
    # ビルド番号はカーネル側 (build.sh) と同じ数え方。
    # .git が無い環境 (Docker) では引数で受け、無ければ unknown
    build_number = args.build_number
    if build_number is None:
        try:
            import subprocess
            build_number = subprocess.check_output(
                ["git", "rev-list", "--count", "HEAD"],
                cwd=HERE, text=True,
                stderr=subprocess.DEVNULL).strip()
        except Exception:
            build_number = "unknown"
    if not build_number.isdigit():
        build_number = "unknown"
    version = ("rootfs-format: %d\n"
               "version: %s\n"
               "build: %s\n"
               "kernel: %s\n"
               "board: %s\n"
               % (FORMAT_VERSION, number, build_number,
                  args.kernel_version, args.board)
               ).encode()
    listed = files + [("VERSION.TXT", version, False)]
    lines = ["# KosabaOS rootfs MANIFEST (format %d)" % FORMAT_VERSION,
             "# logical alias size sha256 fnv1a64"]
    for logical, data, _ in sorted(listed):
        lines.append("%s %s %d %s %s" % (
            logical, alias_of["KOSABA/" + logical], len(data),
            hashlib.sha256(data).hexdigest(), fnv1a64(data)))
    manifest = ("\n".join(lines) + "\n").encode()
    all_files = listed + [("MANIFEST.TXT", manifest, False)]

    # ツリー (論理名のまま。実機カードへの同期の元)
    tree_dir = os.path.join(args.out_dir, "rootfs")
    if os.path.isdir(tree_dir):
        shutil.rmtree(tree_dir)
    for logical, data, _ in all_files:
        path = os.path.join(tree_dir, "KOSABA", logical)
        os.makedirs(os.path.dirname(path), exist_ok=True)
        with open(path, "wb") as f:
            f.write(data)
    os.makedirs(os.path.join(tree_dir, "KOSABA", "share", "man"),
                exist_ok=True)
    # 設定の置き場 ETC/ (/etc の基点、doc/namespace-design.md)。
    # 設定は配布物ではないので MANIFEST の対象外で、空の
    # ディレクトリだけ用意する (無いと目印ファイルの書き込みが
    # 親不在で失敗するため)
    os.makedirs(os.path.join(tree_dir, "ETC"), exist_ok=True)

    # イメージ (LFN = 論理名、別名は alias_of と同じ割り当て)
    entries = [("KOSABA/share/man", None, False),
               ("ETC", None, False)]
    entries += [("KOSABA/" + logical, data, executable)
                for logical, data, executable in all_files]
    total = args.size_mib * 1024 * 1024 // make_sd_image.SECTOR
    img = make_sd_image.build_tree(entries, total)
    img_path = os.path.join(args.out_dir, "rootfs.img")
    with open(img_path, "wb") as f:
        f.write(img)
    total_bytes = sum(len(d) for _, d, _ in all_files)
    print("rootfs: %d ファイル、合計 %d バイト" % (len(all_files),
                                                  total_bytes))
    print("wrote", tree_dir)
    print("wrote", img_path, "(%d バイト)" % len(img))

    if not args.no_check:
        # 独立検証: イメージを読み直して全ファイルの
        # バイト一致と LFN/別名の対を見る
        cmd = [sys.executable,
               os.path.join(HERE, "check_sd_image.py"), img_path]
        for logical, _, _ in all_files:
            host = os.path.join(tree_dir, "KOSABA", logical)
            cmd += ["--file", "KOSABA/" + logical + "=" + host]
        r = subprocess.run(cmd, capture_output=True, text=True)
        sys.stdout.write(r.stdout)
        sys.stderr.write(r.stderr)
        if r.returncode != 0:
            raise SystemExit("check_sd_image.py が失敗した")
        print("rootfs: 独立検証 OK")


if __name__ == "__main__":
    main()

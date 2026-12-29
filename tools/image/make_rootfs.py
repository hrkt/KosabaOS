#!/usr/bin/env python3
"""rootfs イメージを作る (doc/rootfs-design.md、kfs 段0)。

配置の正本は rootfs-manifest.txt。ビルド済みの成果物
(build/riscv64/ 直下の *.elf 等) を読み、次を作る:

  rootfs/KOSABA.IMG   kfs イメージ (中身が /usr になる。
                      形式バージョンは make_kfs.py の
                      KFS_VERSION_MAJOR / MINOR)
  rootfs/ETC/         設定の置き場 (/etc の基点)
  rootfs.img          FAT32 イメージ (virtio-blk・デモ・
                      空カードへの初期投入用)。中身は
                      KOSABA.IMG と ETC/ だけ

kfs の中には VERSION.TXT と MANIFEST.TXT が入る。
MANIFEST は論理配置・モード・大きさ・SHA-256・
FNV-1a-64 の一覧で、自分自身は含めない。

生成は決定的: 同じ成果物からは同じバイト列のイメージに
なる。生成直後に内側 (make_kfs の検証) と外側
(check_sd_image.py) の独立検証を回し、全ファイルの
バイト一致まで見る (--no-check で省略)。

使い方:
  ./build.sh で成果物を作ってから
  python3 tools/image/make_rootfs.py [--board virt|k210]
                         [--kernel-version HASH]
                         [--size-mib N] [--out-dir DIR]
"""

import argparse
import gzip
import hashlib
import os
import shutil
import subprocess
import sys

import make_kfs
import make_sd_image

HERE = os.path.dirname(os.path.abspath(__file__))
REPO = os.path.dirname(os.path.dirname(HERE))
BUILD = os.path.join(REPO, "build", "riscv64")
MANIFEST = os.path.join(HERE, "rootfs-manifest.txt")
FORMAT_VERSION = 2  # 1 = FAT KOSABA/、2 = kfs KOSABA.IMG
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


def collect(rows, build_dir):
    """成果物の中身を集める。素材の組は全部そろうか全部無いか。"""
    groups = {}
    for logical, artifact, kind, req in rows:
        if req.startswith("optional:"):
            groups.setdefault(req.split(":", 1)[1], []).append(
                (logical, artifact))
    skip = set()
    for group, members in sorted(groups.items()):
        present = [a for _, a in members
                   if os.path.exists(os.path.join(build_dir, a))]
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
        elif artifact == "@hello-gz":
            # gunzip / zcat の試し用。ホストの gzip で
            # 作った形 (mtime=0 で決定的) を置く
            data = gzip.compress(HELLO, compresslevel=9,
                                 mtime=0)
        else:
            path = os.path.join(build_dir, artifact)
            if not os.path.exists(path):
                raise SystemExit(
                    "成果物が無い: %s (%s)。先に ./build.sh を回す"
                    % (artifact, logical))
            with open(path, "rb") as f:
                data = f.read()
        files.append((logical, data, kind == "exec"))
    return files


def main():
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--arch", default="riscv64",
                    choices=("riscv64", "arm64"),
                    help="対象アーキテクチャ (既定: riscv64)")
    ap.add_argument("--board", default="virt",
                    choices=("virt", "k210"))
    ap.add_argument("--kernel-version", default="unknown",
                    help="VERSION.TXT に書くカーネルの版")
    ap.add_argument("--build-number", default=None,
                    help="VERSION.TXT に書くビルド番号 "
                         "(省略時は git rev-list --count HEAD)")
    ap.add_argument("--size-mib", type=int, default=8)
    ap.add_argument("--out-dir", default=None,
                    help="rootfs/ と rootfs.img の置き場所 "
                         "(省略時は build/<arch>)")
    ap.add_argument("--vtfront", action="store_true",
                    help="ETC/VTFRONT マーカーを入れて起動時から液晶端末を前面にする")
    ap.add_argument("--no-check", action="store_true",
                    help="生成直後の独立検証を省略する")
    args = ap.parse_args()

    build_dir = os.path.join(REPO, "build", args.arch)
    out_dir = args.out_dir or build_dir

    files = collect(read_manifest(args.board), build_dir)

    # 番号はリポジトリ直下の VERSION が正本。カーネルと
    # rootfs が同じ番号を名乗ることで、対応が目で分かる。
    # 読めなければ unknown (生成は壊れない)
    try:
        with open(os.path.join(REPO, "VERSION"),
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
                cwd=REPO, text=True,
                stderr=subprocess.DEVNULL).strip()
        except Exception:
            build_number = "unknown"
    if not build_number.isdigit():
        build_number = "unknown"
    version = ("rootfs-format: %d\n"
               "kfs-version: %d.%d\n"
               "version: %s\n"
               "build: %s\n"
               "kernel: %s\n"
               "board: %s\n"
               % (FORMAT_VERSION, make_kfs.KFS_VERSION_MAJOR,
                  make_kfs.KFS_VERSION_MINOR, number, build_number,
                  args.kernel_version, args.board)
               ).encode()
    listed = files + [("VERSION.TXT", version, False)]
    lines = ["# KosabaOS rootfs MANIFEST (format %d, kfs %d.%d)"
             % (FORMAT_VERSION, make_kfs.KFS_VERSION_MAJOR,
                make_kfs.KFS_VERSION_MINOR),
             "# logical mode size sha256 fnv1a64"]
    for logical, data, executable in sorted(listed):
        lines.append("%s %04o %d %s %s" % (
            logical, 0o755 if executable else 0o644, len(data),
            hashlib.sha256(data).hexdigest(), fnv1a64(data)))
    manifest = ("\n".join(lines) + "\n").encode()
    all_files = listed + [("MANIFEST.TXT", manifest, False)]

    # 内側: kfs イメージ。実行可能なものは 0755、それ以外は
    # 0644、所有者は root (0)。share/man は空でも作る
    kfs_files = [(logical, data, 0o755 if executable else 0o644)
                 for logical, data, executable in all_files]
    kfs_files.append(("share/man", None, 0o755))
    kfs_img = make_kfs.build_image(kfs_files)

    # 同期用ツリー: 実機カードへは KOSABA.IMG と ETC/ を置く
    tree_dir = os.path.join(out_dir, "rootfs")
    if os.path.isdir(tree_dir):
        shutil.rmtree(tree_dir)
    os.makedirs(os.path.join(tree_dir, "ETC"), exist_ok=True)
    if args.vtfront:
        with open(os.path.join(tree_dir, "ETC", "VTFRONT"), "wb") as f:
            f.write(b"1\n")
    kfs_path = os.path.join(tree_dir, "KOSABA.IMG")
    with open(kfs_path, "wb") as f:
        f.write(kfs_img)

    # 外側: FAT32。KOSABA.IMG が入りきらない指定サイズなら
    # 広げる (デモや Docker の生成経路が中身の増減で
    # 壊れないように)
    size_mib = args.size_mib
    need_mib = (len(kfs_img) + 2 * 1024 * 1024) // (1024 * 1024) + 1
    if size_mib < need_mib:
        size_mib = need_mib
    entries = [("ETC", None, False),
               ("KOSABA.IMG", kfs_img, False)]
    if args.vtfront:
        entries.append(("ETC/VTFRONT", b"1\n", False))
    total = size_mib * 1024 * 1024 // make_sd_image.SECTOR
    img = make_sd_image.build_tree(entries, total)
    img_path = os.path.join(out_dir, "rootfs.img")
    with open(img_path, "wb") as f:
        f.write(img)
    total_bytes = sum(len(d) for _, d, _ in all_files)
    print("rootfs: %d ファイル、合計 %d バイト" % (len(all_files),
                                                  total_bytes))
    print("wrote", tree_dir)
    print("wrote", kfs_path, "(kfs %d.%d、%d バイト)"
          % (make_kfs.KFS_VERSION_MAJOR, make_kfs.KFS_VERSION_MINOR,
             len(kfs_img)))
    print("wrote", img_path, "(%d バイト)" % len(img))

    if not args.no_check:
        # 内側の独立検証: 全ファイルのバイト一致まで
        make_kfs.verify_image(kfs_img, kfs_files)
        # 外側の独立検証: KOSABA.IMG のバイト一致
        cmd = [sys.executable,
               os.path.join(HERE, "check_sd_image.py"), img_path,
               "--file", "KOSABA.IMG=" + kfs_path]
        r = subprocess.run(cmd, capture_output=True, text=True)
        sys.stdout.write(r.stdout)
        sys.stderr.write(r.stderr)
        if r.returncode != 0:
            raise SystemExit("check_sd_image.py が失敗した")
        print("rootfs: 独立検証 OK (kfs + FAT)")

if __name__ == "__main__":
    main()

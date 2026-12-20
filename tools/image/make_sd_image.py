#!/usr/bin/env python3
"""テスト用の FAT32 イメージ (sd.img) を作る。

virt の RAM ブロックデバイス (kernel/boards/virt/ramdisk.c) が
埋め込む相手。MBR + パーティション + FAT32 の実物の形で
作り、FAT ドライバ (fat.c) の MBR 読み・BPB 読み・
クラスタ鎖・サブディレクトリを test.sh で確認できる
ようにする。道具 (mkfs.vfat / mtools) に頼らないため、
中身は全部ここで組み立てる。

中身:
  HELLO.TXT      複数クラスタにまたがるテキスト。
                 末尾に SD-END-MARKER の行がある
  SUB/           サブディレクトリ
  SUB/INNER.TXT  中に SD-INNER-MARKER の行がある
  ETC/           設定の置き場 (/etc の基点、空)

追加の引数 `名前=ホストパス` を渡すと、そのホストファイル
をルートにその名前 (8.3) で置く。SD からの exec の検証で
user.elf を UPROG.ELF として取り込むために使う
(doc/sd-exec-design.md 決め事6)。

rootfs 化の段0 (doc/rootfs-design.md) で、ツリー入力と
VFAT LFN の書き出しを足した。build_tree() は
(パス, 中身, 実行可能か) の並びから、サブディレクトリと
複数クラスタのディレクトリを持つイメージを作る。
論理名は LFN として書き、8.3 別名は決定的に割り当てる
(実行可能なものは別名の拡張子を .ELF にし、ゲスト側の
実行判定の代用がそのまま効く形にする)。生成は決定的で、
同じ入力からは同じバイト列になる (並び順を固定し、
日時は書かない)。コマンド行では --tree DIR で
ホストのディレクトリツリーをそのまま取り込む
(この形では実行可能の印は付かない)。
"""

import os
import struct
import sys

SECTOR = 512
TOTAL_SECTORS = 16384          # 8 MiB
PART_START = 2048              # パーティション開始 LBA (1 MiB)
PART_SECTORS = TOTAL_SECTORS - PART_START
SPC = 2                        # セクタ / クラスタ (1 KiB)
RESERVED = 32
NFATS = 2


def to_83(name):
    """'UPROG.ELF' のような表示名を 8.3 の 11 バイトにする。"""
    if "." in name:
        base, ext = name.split(".", 1)
    else:
        base, ext = name, ""
    return (base.upper().ljust(8) + ext.upper().ljust(3)).encode()


def build(extras=()):
    # FAT の大きさ: クラスタ数から逆算して 2 回ほど回す
    fatsz = 16
    for _ in range(4):
        data_sectors = PART_SECTORS - RESERVED - NFATS * fatsz
        clusters = data_sectors // SPC
        need = ((clusters + 2) * 4 + SECTOR - 1) // SECTOR
        if need == fatsz:
            break
        fatsz = need
    data_start = PART_START + RESERVED + NFATS * fatsz
    n_clusters = (PART_SECTORS - RESERVED - NFATS * fatsz) // SPC

    img = bytearray(TOTAL_SECTORS * SECTOR)
    fat = [0] * (n_clusters + 2)
    fat[0] = 0x0FFFFFF8
    fat[1] = 0x0FFFFFFF
    fat[2] = 0x0FFFFFFF   # クラスタ 2 はルートディレクトリ (1 クラスタ)
    next_free = [3]

    def alloc_chain(nbytes):
        n = max(1, (nbytes + SPC * SECTOR - 1) // (SPC * SECTOR))
        first = next_free[0]
        for i in range(n):
            c = next_free[0]
            next_free[0] += 1
            fat[c] = 0x0FFFFFFF if i == n - 1 else c + 1
        return first

    def cluster_off(cluster):
        return (data_start + (cluster - 2) * SPC) * SECTOR

    def write_chain(first, data):
        c = first
        pos = 0
        while True:
            off = cluster_off(c)
            chunk = data[pos:pos + SPC * SECTOR]
            img[off:off + len(chunk)] = chunk
            pos += len(chunk)
            if fat[c] == 0x0FFFFFFF:
                break
            c = fat[c]

    def dir_entry(name83, attr, cluster, size):
        e = bytearray(32)
        e[0:11] = name83
        e[11] = attr
        struct.pack_into("<H", e, 20, (cluster >> 16) & 0xFFFF)
        struct.pack_into("<H", e, 26, cluster & 0xFFFF)
        struct.pack_into("<I", e, 28, size)
        return bytes(e)

    # HELLO.TXT: 行を積んで複数クラスタにまたがらせる
    lines = []
    for i in range(200):
        lines.append("SD line %04d: KosabaOS reads the SD card.\n" % i)
    lines.append("SD-END-MARKER\n")
    hello = "".join(lines).encode()
    hello_cluster = alloc_chain(len(hello))
    write_chain(hello_cluster, hello)

    # SUB/INNER.TXT
    inner = b"inner file of the SUB directory.\nSD-INNER-MARKER\n"
    inner_cluster = alloc_chain(len(inner))
    write_chain(inner_cluster, inner)
    sub_cluster = alloc_chain(64)
    sub_entries = b"".join([
        dir_entry(b".          ", 0x10, sub_cluster, 0),
        dir_entry(b"..         ", 0x10, 0, 0),
        dir_entry(b"INNER   TXT", 0x20, inner_cluster, len(inner)),
    ])
    write_chain(sub_cluster, sub_entries)

    # ETC/ (設定の置き場、/etc の基点。目印ファイルの
    # 書き込み先として空のディレクトリを用意する)
    etc_cluster = alloc_chain(64)
    etc_entries = b"".join([
        dir_entry(b".          ", 0x10, etc_cluster, 0),
        dir_entry(b"..         ", 0x10, 0, 0),
    ])
    write_chain(etc_cluster, etc_entries)

    # 追加ファイル (名前=ホストパス) をルートへ
    root_list = [
        dir_entry(b"HELLO   TXT", 0x20, hello_cluster, len(hello)),
        dir_entry(b"SUB        ", 0x10, sub_cluster, 0),
        dir_entry(b"ETC        ", 0x10, etc_cluster, 0),
    ]
    for name, data in extras:
        c = alloc_chain(len(data))
        write_chain(c, data)
        root_list.append(dir_entry(to_83(name), 0x20, c, len(data)))

    # ルートディレクトリ (クラスタ 2)
    write_chain(2, b"".join(root_list))

    # FAT 領域へ書く (2 個とも同じ内容)
    fat_bytes = b"".join(struct.pack("<I", v & 0x0FFFFFFF) for v in fat)
    fat_bytes = fat_bytes[:fatsz * SECTOR].ljust(fatsz * SECTOR, b"\x00")
    for i in range(NFATS):
        off = (PART_START + RESERVED + i * fatsz) * SECTOR
        img[off:off + len(fat_bytes)] = fat_bytes

    # FSInfo (パーティション先頭 + 1 セクタ。BPB の指定どおり)。
    # 空き数と探索ヒントを実態に合わせて書く。KosabaOS の
    # 書き込み側はこの値を起点に保守し、ホスト側の検証
    # (check_sd_image.py) はここが実態と合うかを見る
    free_count = sum(1 for v in fat[2:] if v == 0)
    fi = (PART_START + 1) * SECTOR
    struct.pack_into("<I", img, fi + 0, 0x41615252)    # 先行署名
    struct.pack_into("<I", img, fi + 484, 0x61417272)  # 構造署名
    struct.pack_into("<I", img, fi + 488, free_count)  # 空きクラスタ数
    struct.pack_into("<I", img, fi + 492, next_free[0])  # 次の空き候補
    struct.pack_into("<I", img, fi + 508, 0xAA550000)  # 末尾署名

    # BPB (パーティション先頭セクタ)
    b = PART_START * SECTOR
    img[b:b + 3] = b"\xEB\x58\x90"
    img[b + 3:b + 11] = b"KOSABA  "
    struct.pack_into("<H", img, b + 11, SECTOR)     # セクタ長
    img[b + 13] = SPC
    struct.pack_into("<H", img, b + 14, RESERVED)
    img[b + 16] = NFATS
    struct.pack_into("<H", img, b + 17, 0)           # ルート数 (FAT32 は 0)
    struct.pack_into("<H", img, b + 19, 0)           # 総セクタ16
    img[b + 21] = 0xF8                               # メディア
    struct.pack_into("<H", img, b + 22, 0)           # FAT16 サイズ
    struct.pack_into("<H", img, b + 24, 63)          # ジオメトリ (ダミー)
    struct.pack_into("<H", img, b + 26, 255)
    struct.pack_into("<I", img, b + 28, PART_START)  # 隠しセクタ
    struct.pack_into("<I", img, b + 32, PART_SECTORS)
    struct.pack_into("<I", img, b + 36, fatsz)       # FAT32 サイズ
    struct.pack_into("<I", img, b + 44, 2)           # ルートクラスタ
    struct.pack_into("<H", img, b + 48, 1)           # FSInfo
    struct.pack_into("<H", img, b + 50, 6)           # バックアップ
    img[b + 64] = 0x80
    img[b + 66] = 0x29
    img[b + 71:b + 82] = b"KOSABA-SD  "
    img[b + 82:b + 90] = b"FAT32   "
    img[b + 510] = 0x55
    img[b + 511] = 0xAA

    # MBR
    struct.pack_into("<I", img, 446 + 8, PART_START)
    struct.pack_into("<I", img, 446 + 12, PART_SECTORS)
    img[446 + 4] = 0x0C                              # FAT32 (LBA)
    img[510] = 0x55
    img[511] = 0xAA
    return bytes(img)


# --- ツリー入力と LFN (rootfs 段0) -----------------------------------
#
# 論理名 (wm、redirtest、player.wasm) は LFN エントリとして
# 書き、8.3 別名 (WM.ELF、REDIRT~1.ELF、PLAYER.WAS) を
# 対にする。ゲスト側の LFN 読みが入るまでは別名で辿れ、
# 入った後は論理名で辿れる。実行判定は別名の .ELF で行う
# (doc/rootfs-design.md 4 節)。

def alias_display(name83):
    """8.3 の 11 バイトを表示名 (WM.ELF) に戻す。"""
    base = name83[0:8].decode("ascii").rstrip()
    ext = name83[8:11].decode("ascii").rstrip()
    return base + ("." + ext if ext else "")


def _alias_chars(s):
    """8.3 に使える文字だけを大文字で残す。"""
    return "".join(c for c in s.upper()
                   if c.isascii() and (c.isalnum() or c in "_-"))


def make_alias(logical, executable, taken):
    """論理名から 8.3 別名 (11 バイト) を決定的に作る。

    taken は同じディレクトリで使用済みの別名の集合で、
    衝突したら ~1、~2 と番号を付けて避ける。黙って
    切り捨てて同名に潰すことはしない。
    """
    if executable:
        # 実行判定の代用 (.ELF 拡張子) を効かせるため、
        # 論理名の拡張子によらず別名は .ELF にする
        base_src, ext = logical, "ELF"
    elif "." in logical:
        base_src, ext_src = logical.rsplit(".", 1)
        ext = _alias_chars(ext_src)[:3]
    else:
        base_src, ext = logical, ""
    base = _alias_chars(base_src)
    if not base:
        raise ValueError("8.3 別名を作れない名前: " + logical)
    cand = base[:8]
    n = 0
    while True:
        name83 = (cand.ljust(8) + ext.ljust(3)).encode()
        if name83 not in taken:
            taken.add(name83)
            return name83
        n += 1
        suffix = "~%d" % n
        cand = base[:8 - len(suffix)] + suffix


def lfn_checksum(name83):
    """LFN エントリが持つ、対応する 8.3 名のチェックサム。"""
    s = 0
    for b in name83:
        s = (((s & 1) << 7) | (s >> 1)) + b
        s &= 0xFF
    return s


def lfn_entries(logical, name83):
    """論理名の LFN エントリ列を作る。

    別名の表示と論理名が同じ (VERSION.TXT 等) なら
    LFN は要らないので空を返す。エントリは末尾の断片から
    先に並び、最後の断片に 0x40 の印が付く (VFAT の流儀)。
    """
    if logical == alias_display(name83):
        return b""
    units = [ord(c) for c in logical]
    if any(u > 0xFFFF for u in units):
        raise ValueError("LFN に書けない文字を含む名前: " + logical)
    units.append(0)                     # 終端
    while len(units) % 13:
        units.append(0xFFFF)            # 残りは 0xFFFF で埋める
    chunks = [units[i:i + 13] for i in range(0, len(units), 13)]
    csum = lfn_checksum(name83)
    out = []
    for i in range(len(chunks) - 1, -1, -1):
        e = bytearray(32)
        e[0] = (i + 1) | (0x40 if i == len(chunks) - 1 else 0)
        e[11] = 0x0F                    # LFN の属性
        e[12] = 0                       # 種別
        e[13] = csum
        # 断片の置き場所は 1..10、14..25、28..31 の 13 文字分
        pos = list(range(1, 11, 2)) + list(range(14, 26, 2)) \
            + list(range(28, 32, 2))
        for p, u in zip(pos, chunks[i]):
            struct.pack_into("<H", e, p, u)
        out.append(bytes(e))
    return b"".join(out)


class _Node:
    """ツリーの節。data が None ならディレクトリ。"""

    def __init__(self, name):
        self.name = name
        self.data = None
        self.executable = False
        self.children = {}              # 論理名 -> _Node
        self.alias = None               # 8.3 別名 11 バイト
        self.cluster = 0


def _tree_root(entries):
    """(パス, 中身, 実行可能か) の並びから節の木を作る。

    中身が None の項はディレクトリの明示 (空でも作る)。
    途中のディレクトリは暗黙に作る。同じパスへの二重の
    登録は、配置の取り違えとして止める。
    """
    root = _Node("")
    for path, data, executable in entries:
        parts = [p for p in path.split("/") if p not in ("", ".")]
        if not parts or ".." in parts:
            raise ValueError("不正なパス: " + path)
        node = root
        for part in parts[:-1]:
            child = node.children.get(part)
            if child is None:
                child = _Node(part)
                node.children[part] = child
            if child.data is not None:
                raise ValueError("ファイルの下に置けない: " + path)
            node = child
        leaf = node.children.get(parts[-1])
        if leaf is not None and (leaf.data is not None
                                 or data is not None):
            raise ValueError("同じパスが重なっている: " + path)
        if leaf is None:
            leaf = _Node(parts[-1])
            node.children[parts[-1]] = leaf
        leaf.data = data
        leaf.executable = executable
    return root


def _assign_aliases(node):
    """各ディレクトリの中で別名を割り当てる (名前順で決定的)。"""
    taken = set()
    for name in sorted(node.children):
        child = node.children[name]
        child.alias = make_alias(name, child.executable, taken)
    for child in node.children.values():
        if child.data is None:
            _assign_aliases(child)

def build_tree(entries, total_sectors=TOTAL_SECTORS):
    """ツリーから FAT32 イメージを作る (決定的生成)。

    entries は (パス, 中身, 実行可能か) の並び。中身 None は
    ディレクトリ。並び順によらず、ディレクトリの中は
    論理名の順に並べるので、同じ中身からは同じバイト列に
    なる。容量に収まらないときは例外で止める。
    """
    if total_sectors <= PART_START + RESERVED:
        raise ValueError("イメージが小さすぎる: %d セクタ" % total_sectors)
    part_sectors = total_sectors - PART_START
    root = _tree_root(entries)
    _assign_aliases(root)

    fatsz = 16
    for _ in range(4):
        data_sectors = part_sectors - RESERVED - NFATS * fatsz
        clusters = data_sectors // SPC
        need = ((clusters + 2) * 4 + SECTOR - 1) // SECTOR
        if need == fatsz:
            break
        fatsz = need
    data_start = PART_START + RESERVED + NFATS * fatsz
    n_clusters = (part_sectors - RESERVED - NFATS * fatsz) // SPC

    img = bytearray(total_sectors * SECTOR)
    fat = [0] * (n_clusters + 2)
    fat[0] = 0x0FFFFFF8
    fat[1] = 0x0FFFFFFF
    next_free = [2]

    def alloc_chain(nbytes):
        n = max(1, (nbytes + SPC * SECTOR - 1) // (SPC * SECTOR))
        first = next_free[0]
        if first + n > n_clusters + 2:
            raise ValueError(
                "イメージ容量不足: %d バイトのイメージに収まらない"
                % (total_sectors * SECTOR))
        for i in range(n):
            c = next_free[0]
            next_free[0] += 1
            fat[c] = 0x0FFFFFFF if i == n - 1 else c + 1
        return first

    def cluster_off(cluster):
        return (data_start + (cluster - 2) * SPC) * SECTOR

    def write_chain(first, data):
        c = first
        pos = 0
        while True:
            off = cluster_off(c)
            chunk = data[pos:pos + SPC * SECTOR]
            img[off:off + len(chunk)] = chunk
            pos += len(chunk)
            if fat[c] == 0x0FFFFFFF:
                break
            c = fat[c]

    def dir_entry(name83, attr, cluster, size):
        e = bytearray(32)
        e[0:11] = name83
        e[11] = attr
        # 日時は固定値 (2026-01-01) を刻む。決定的生成を保ち
        # つつ、stat (65) の更新時刻が不明にならないようにする
        date = ((2026 - 1980) << 9) | (1 << 5) | 1
        struct.pack_into("<H", e, 14, 0)     # 作成時刻
        struct.pack_into("<H", e, 16, date)  # 作成日
        struct.pack_into("<H", e, 18, date)  # アクセス日
        struct.pack_into("<H", e, 20, (cluster >> 16) & 0xFFFF)
        struct.pack_into("<H", e, 22, 0)     # 更新時刻
        struct.pack_into("<H", e, 24, date)  # 更新日
        struct.pack_into("<H", e, 26, cluster & 0xFFFF)
        struct.pack_into("<I", e, 28, size)
        return bytes(e)

    def entry_bytes(node):
        """子 1 件分の LFN 列 + 8.3 エントリの大きさ"""
        return len(lfn_entries(node.name, node.alias)) + 32

    def place(node, parent_cluster):
        """節の中身を置き、開始クラスタを決める (深さ優先)。"""
        if node.data is not None:
            node.cluster = alloc_chain(len(node.data)) \
                if node.data else 0
            if node.data:
                write_chain(node.cluster, node.data)
            return
        # ディレクトリ: 先に自分の鎖を取り、子を置いてから
        # エントリ列を書く (子のクラスタ番号が要るため)
        size = sum(entry_bytes(c) for c in node.children.values())
        if parent_cluster is not None:
            size += 64                  # "." と ".."
        node.cluster = alloc_chain(size)
        for name in sorted(node.children):
            place(node.children[name], node.cluster)
        parts = []
        if parent_cluster is not None:
            # ".." は親がルートなら 0 と書くのが FAT の流儀
            up = 0 if parent_cluster == root.cluster else parent_cluster
            parts.append(dir_entry(b".          ", 0x10,
                                   node.cluster, 0))
            parts.append(dir_entry(b"..         ", 0x10, up, 0))
        for name in sorted(node.children):
            child = node.children[name]
            parts.append(lfn_entries(child.name, child.alias))
            if child.data is None:
                parts.append(dir_entry(child.alias, 0x10,
                                       child.cluster, 0))
            else:
                parts.append(dir_entry(child.alias, 0x20,
                                       child.cluster, len(child.data)))
        write_chain(node.cluster, b"".join(parts))

    place(root, None)
    # ルートはクラスタ 2 から始まる約束 (BPB に書く)。
    # 最初に確保するのがルートなので、ここで確かめる
    assert root.cluster == 2

    fat_bytes = b"".join(struct.pack("<I", v & 0x0FFFFFFF) for v in fat)
    fat_bytes = fat_bytes[:fatsz * SECTOR].ljust(fatsz * SECTOR, b"\x00")
    for i in range(NFATS):
        off = (PART_START + RESERVED + i * fatsz) * SECTOR
        img[off:off + len(fat_bytes)] = fat_bytes

    free_count = sum(1 for v in fat[2:] if v == 0)
    fi = (PART_START + 1) * SECTOR
    struct.pack_into("<I", img, fi + 0, 0x41615252)
    struct.pack_into("<I", img, fi + 484, 0x61417272)
    struct.pack_into("<I", img, fi + 488, free_count)
    struct.pack_into("<I", img, fi + 492, next_free[0])
    struct.pack_into("<I", img, fi + 508, 0xAA550000)

    b = PART_START * SECTOR
    img[b:b + 3] = b"\xEB\x58\x90"
    img[b + 3:b + 11] = b"KOSABA  "
    struct.pack_into("<H", img, b + 11, SECTOR)
    img[b + 13] = SPC
    struct.pack_into("<H", img, b + 14, RESERVED)
    img[b + 16] = NFATS
    struct.pack_into("<H", img, b + 17, 0)
    struct.pack_into("<H", img, b + 19, 0)
    img[b + 21] = 0xF8
    struct.pack_into("<H", img, b + 22, 0)
    struct.pack_into("<H", img, b + 24, 63)
    struct.pack_into("<H", img, b + 26, 255)
    struct.pack_into("<I", img, b + 28, PART_START)
    struct.pack_into("<I", img, b + 32, part_sectors)
    struct.pack_into("<I", img, b + 36, fatsz)
    struct.pack_into("<I", img, b + 44, 2)
    struct.pack_into("<H", img, b + 48, 1)
    struct.pack_into("<H", img, b + 50, 6)
    img[b + 64] = 0x80
    img[b + 66] = 0x29
    img[b + 71:b + 82] = b"KOSABA-SD  "
    img[b + 82:b + 90] = b"FAT32   "
    img[b + 510] = 0x55
    img[b + 511] = 0xAA

    struct.pack_into("<I", img, 446 + 8, PART_START)
    struct.pack_into("<I", img, 446 + 12, part_sectors)
    img[446 + 4] = 0x0C
    img[510] = 0x55
    img[511] = 0xAA
    return bytes(img)


def entries_from_dir(tree_dir):
    """ホストのディレクトリツリーを entries の並びにする。

    --tree 用の素直な取り込みで、実行可能の印は付けない
    (rootfs の生成は make_rootfs.py がマニフェストから
    実行可能の印付きで組み立てる)。
    """
    entries = []
    for dirpath, dirnames, filenames in os.walk(tree_dir):
        dirnames.sort()
        for name in sorted(dirnames):
            rel = os.path.relpath(os.path.join(dirpath, name), tree_dir)
            entries.append((rel.replace(os.sep, "/"), None, False))
        for name in sorted(filenames):
            full = os.path.join(dirpath, name)
            rel = os.path.relpath(full, tree_dir)
            with open(full, "rb") as f:
                entries.append((rel.replace(os.sep, "/"),
                                f.read(), False))
    return entries

def main():
    args = sys.argv[1:]
    if args[:1] == ["--tree"]:
        # --tree DIR [--size-mib N] OUT
        tree_dir = args[1]
        rest = args[2:]
        total = TOTAL_SECTORS
        if rest[:1] == ["--size-mib"]:
            total = int(rest[1]) * 1024 * 1024 // SECTOR
            rest = rest[2:]
        out = rest[0] if rest else "sd.img"
        img = build_tree(entries_from_dir(tree_dir), total)
        with open(out, "wb") as f:
            f.write(img)
        print("wrote", out)
        return
    out = args[0] if args else "sd.img"
    extras = []
    for arg in args[1:]:
        name, sep, path = arg.partition("=")
        if not sep:
            raise SystemExit("extra file must be NAME=HOSTPATH: " + arg)
        with open(path, "rb") as f:
            extras.append((name, f.read()))
    with open(out, "wb") as f:
        f.write(build(extras))
    print("wrote", out)


if __name__ == "__main__":
    main()

#!/usr/bin/env python3
"""kfs 段0 のホスト側生成・検証道具 (doc/kosaba-fs-design.md)。

形式はカーネル側と一致させるため次で固定する。数値は
すべてリトルエンディアン、詰め物なしの固定レイアウト。

  ブロック 4096。0 予約、1 スーパーブロック (SB)、
  2 SB の写し、ブロックビットマップ、inode ビットマップ、
  inode 表、ログ領域、データ、最後のブロックに SB の写し。
  SB 先頭 256 バイトの欄配置は _render_sb / _parse_sb 参照。
  inode 128 バイト、直接 8 + 一段間接 + 二段間接。
  ディレクトリ項は可変長で 8 バイト境界、各ブロックの
  最後の項の rec_len はブロック末尾まで伸びる (ext2 式)。
  ビットマップは 1 = 使用中。ブロックはビット = ブロック
  番号、inode はビット = inode 番号 (0 は予約で使用済み)。
  範囲外のビット (総数以上) も使用中として立てる。
  mode の種類ビットは Unix の通常値 (通常 0o100000、
  ディレクトリ 0o040000、リンク 0o120000) + 07777。
  atime 欄は無い (noatime)。fast symlink は size <= 40
  かつ blocks = 0 で、行き先を inode の 72..111 に置く。
  長い行き先は通常ファイルと同じくデータブロックに置く。

バージョンの約束: major 不一致は弾く。1.x の minor 違いは
未知の incompat フラグが無ければ読める。未知 compat は
無視、未知 ro_compat は読み専用として付け、未知 incompat
は弾く。今のところ定義済みフラグは無い (全部 0)。

生成の口:
  build_image(files, size_bytes=None, log_blocks=256,
              inode_count=None, created_sec=0,
              label="KosabaOS rootfs") -> bytes
  files の要素は次の形。mode は権限ビット (0o755 等) で
  よく、種類ビット付きでもよい。
    (path, data_bytes, mode)          通常ファイル
    (path, None, mode)                ディレクトリ (空でも可)
    (path, None, mode, link_target)   シンボリックリンク
  link_target は str か bytes。symlink_entry() でも作れる。
  path は "bin/wm" 形 (先頭 / はあってもよい)。親
  ディレクトリは自動生成され、mode は 0o755。path が
  "" か "." のディレクトリ項はルートの mode 指定になる。
  生成は決定的: 同じ入力からは同じバイト列になる。時刻は
  created_sec 引数 (既定 0) を全 inode に書き、volume_id
  は内容と生成条件の SHA-256 先頭 16 バイトで決める。

検証と読みの口:
  verify_image(data, files=None) -> dict (失敗は KfsError)
  read_file(data, path) / listdir(data, path) /
  readlink(data, path) / stat(data, path)
  KfsImage(data) クラスでも同じことができる。

CLI:
  python3 make_kfs.py check IMAGE
  python3 make_kfs.py ls [-l] [-R] IMAGE [PATH]
  python3 make_kfs.py cat IMAGE PATH
  python3 make_kfs.py stat IMAGE PATH
  python3 make_kfs.py readlink IMAGE PATH
  python3 make_kfs.py mkfs SRC_DIR IMAGE [--size-mib N]
      [--log-blocks N] [--inode-count N] [--label S]
      [--created-sec N]
"""

import argparse
import binascii
import hashlib
import os
import struct
import sys

BLOCK = 4096
MAGIC = b"KFS1\0\0\0\0"
# この道具が書き込む形式バージョン (ソース内の正本。
# カーネル側 kfs.h の KFS_VERSION_MAJOR / KFS_VERSION_MINOR と一致させる。
# 互換の約束とカーネル版との組み合わせ表は
# doc/kosaba-fs-design.md)
KFS_VERSION_MAJOR = 1
KFS_VERSION_MINOR = 0
HEADER_BYTES = 256
INODE_BYTES = 128
ROOT_INODE = 1
DIRECT = 8
PTRS_PER_BLOCK = BLOCK // 4          # 間接ブロックの項数 1024
FAST_LINK_MAX = 40                   # inode 72..111 の 40 バイト
MAX_NAME = 255
MAX_FILE_BLOCKS = DIRECT + PTRS_PER_BLOCK + PTRS_PER_BLOCK ** 2

# mode の種類ビット (Unix の通常値)
S_IFMT = 0o170000
S_IFREG = 0o100000
S_IFDIR = 0o040000
S_IFLNK = 0o120000
PERM_MASK = 0o7777

# ディレクトリ項の種類
DT_REG = 1
DT_DIR = 2
DT_LNK = 3

# 定義済み機能フラグ。今は無いので全部 0。
KNOWN_COMPAT = 0
KNOWN_RO_COMPAT = 0
KNOWN_INCOMPAT = 0

KIND_OF_MODE = {S_IFREG: "file", S_IFDIR: "dir", S_IFLNK: "symlink"}
MODE_OF_KIND = {v: k for k, v in KIND_OF_MODE.items()}
DT_OF_KIND = {"file": DT_REG, "dir": DT_DIR, "symlink": DT_LNK}
KIND_OF_DT = {v: k for k, v in DT_OF_KIND.items()}


class KfsError(ValueError):
    """形式の不一致・生成条件の不足を表す。"""


def _ceil_div(a, b):
    return -(-a // b)


def _align8(n):
    return (n + 7) & ~7


def symlink_entry(path, target, mode=0o777):
    """files に入れるシンボリックリンクの要素を作る。"""
    return (path, None, mode, target)


def _check_mode(mode, kind, path):
    """mode を種類ビット付きの完全な値にそろえて返す。"""
    if mode is None:
        mode = 0o755 if kind == "dir" else 0o777 if kind == "symlink" \
            else 0o644
    if not isinstance(mode, int) or isinstance(mode, bool):
        raise KfsError("%s: mode が整数でない: %r" % (path, mode))
    type_bits = mode & S_IFMT
    if type_bits and type_bits != MODE_OF_KIND[kind]:
        raise KfsError("%s: mode の種類ビット %o が %s と合わない"
                       % (path, type_bits, kind))
    if mode & ~S_IFMT & ~PERM_MASK:
        raise KfsError("%s: mode に未知のビットがある: %o" % (path, mode))
    return MODE_OF_KIND[kind] | (mode & PERM_MASK)


def _split_path(path):
    """論理パスを要素の列にする。ルートは空列。"""
    if isinstance(path, bytes):
        path = path.decode("utf-8")
    if not isinstance(path, str):
        raise KfsError("パスが文字列でない: %r" % (path,))
    parts = []
    for part in path.split("/"):
        if part in ("", "."):
            continue
        if part == "..":
            raise KfsError("生成用のパスに .. は使えない: %s" % path)
        raw = part.encode("utf-8")
        if len(raw) > MAX_NAME or b"\0" in raw:
            raise KfsError("名前が長すぎるか NUL を含む: %s" % path)
        parts.append(part)
    return parts


def _normalize_files(files, root_mode=0o755):
    """files を節の辞書にそろえる。親ディレクトリは自動生成。

    返り値は (nodes, root_explicit)。nodes はパス文字列
    (ルートは "") から節への辞書で、節は kind / mode /
    data / target / children (名前 -> パス) / explicit を持つ。
    """
    nodes = {"": {"kind": "dir", "mode": _check_mode(root_mode, "dir", "/"),
                  "data": None, "target": None, "children": {},
                  "explicit": False}}
    root_explicit = False

    def ensure_parents(parts):
        cur = ""
        for i, part in enumerate(parts[:-1]):
            nxt = part if not cur else cur + "/" + part
            node = nodes.get(nxt)
            if node is None:
                node = {"kind": "dir",
                        "mode": _check_mode(0o755, "dir", nxt),
                        "data": None, "target": None, "children": {},
                        "explicit": False}
                nodes[nxt] = node
                nodes[cur]["children"][part] = nxt
            elif node["kind"] != "dir":
                raise KfsError("%s はディレクトリでないので %s を置けない"
                               % (nxt, "/".join(parts)))
            cur = nxt
        return cur

    for entry in files:
        if not isinstance(entry, (tuple, list)) or not 2 <= len(entry) <= 4:
            raise KfsError("files の要素の形が不正: %r" % (entry,))
        path = entry[0]
        data = entry[1]
        mode = entry[2] if len(entry) >= 3 else None
        target = entry[3] if len(entry) == 4 else None
        parts = _split_path(path)
        joined = "/".join(parts)
        if target is not None:
            kind = "symlink"
            if data is not None:
                raise KfsError("%s: リンクの data は None にすること"
                               % joined)
            if isinstance(target, str):
                target = target.encode("utf-8")
            elif isinstance(target, (bytearray, memoryview)):
                target = bytes(target)
            if not isinstance(target, bytes) or not target \
                    or b"\0" in target:
                raise KfsError("%s: リンクの行き先が不正" % joined)
        elif data is None:
            kind = "dir"
        else:
            kind = "file"
            if isinstance(data, (bytearray, memoryview)):
                data = bytes(data)
            if not isinstance(data, bytes):
                raise KfsError("%s: data は bytes か None (ディレクトリ)"
                               % joined)
        full_mode = _check_mode(mode, kind, joined or "/")
        if not parts:
            if kind != "dir":
                raise KfsError("ルートにはディレクトリしか指定できない")
            nodes[""]["mode"] = full_mode
            nodes[""]["explicit"] = True
            root_explicit = True
            continue
        parent = ensure_parents(parts)
        old = nodes.get(joined)
        if old is not None:
            # 自動生成された親ディレクトリへの明示指定だけ許す
            if old["explicit"] or old["kind"] != "dir" or kind != "dir":
                raise KfsError("パスが重なっている: %s" % joined)
            old["mode"] = full_mode
            old["explicit"] = True
            continue
        nodes[joined] = {"kind": kind, "mode": full_mode, "data": data,
                         "target": target, "children": {},
                         "explicit": True}
        nodes[parent]["children"][parts[-1]] = joined
    return nodes, root_explicit


def _data_blocks_for(size):
    return _ceil_div(size, BLOCK) if size else 0


def _indirect_blocks_for(ndata):
    """データブロック数に対する間接ブロック数。"""
    n = 0
    if ndata > DIRECT:
        n += 1                                # 一段間接
    if ndata > DIRECT + PTRS_PER_BLOCK:
        rest = ndata - DIRECT - PTRS_PER_BLOCK
        n += 1 + _ceil_div(rest, PTRS_PER_BLOCK)   # 二段の根 + 子
    return n


def _layout(total_blocks, inode_count, log_blocks):
    """領域の開始位置と大きさを決める (固定順序)。"""
    bb_start = 3
    bb_blocks = _ceil_div(total_blocks, BLOCK * 8)
    ib_start = bb_start + bb_blocks
    ib_blocks = _ceil_div(inode_count, BLOCK * 8)
    it_start = ib_start + ib_blocks
    it_blocks = _ceil_div(inode_count * INODE_BYTES, BLOCK)
    log_start = it_start + it_blocks
    data_start = log_start + log_blocks
    return {
        "block_bitmap_start": bb_start,
        "block_bitmap_blocks": bb_blocks,
        "inode_bitmap_start": ib_start,
        "inode_bitmap_blocks": ib_blocks,
        "inode_table_start": it_start,
        "inode_table_blocks": it_blocks,
        "log_start": log_start,
        "log_blocks": log_blocks,
        "data_start": data_start,
    }


def _dir_payload(node, nodes, inode_of, parent_inode, self_inode):
    """ディレクトリの中身 (項の並び) を作る。

    "." ".." の後に子を名前のバイト順で並べる。項は
    ブロックをまたがず、各ブロックの最後の項の rec_len が
    ブロック末尾まで伸びる。
    """
    entries = [(b".", self_inode, DT_DIR), (b"..", parent_inode, DT_DIR)]
    for name in sorted(node["children"],
                       key=lambda s: s.encode("utf-8")):
        child_path = node["children"][name]
        entries.append((name.encode("utf-8"), inode_of[child_path],
                        DT_OF_KIND[nodes[child_path]["kind"]]))
    out = bytearray()
    block = bytearray()
    pending = []        # (名前, inode, 種類, 最小 rec_len)

    def flush_block():
        nonlocal block, pending
        if not pending:
            return
        used = sum(p[3] for p in pending)
        for i, (name, ino, dt, rec_len) in enumerate(pending):
            if i == len(pending) - 1:
                rec_len += BLOCK - used
            block += struct.pack("<IHBB", ino, rec_len, len(name), dt)
            block += name
            block += b"\0" * (rec_len - 8 - len(name))
        assert len(block) == BLOCK
        out.extend(block)
        block = bytearray()
        pending = []

    for name, ino, dt in entries:
        rec_len = _align8(8 + len(name))
        if sum(p[3] for p in pending) + rec_len > BLOCK:
            flush_block()
        pending.append((name, ino, dt, rec_len))
    flush_block()
    return bytes(out)


# SB 先頭 256 バイトのうち、チェックサム欄 (144) より前の欄。
# 0 magic8, 8 major u16, 10 minor u16, 12 header_bytes u16,
# 14 reserved u16, 16 compat u32, 20 ro_compat u32,
# 24 incompat u32, 28 block_size u32, 32 total_blocks u32,
# 36 inode_count u32, 40 root_inode u32,
# 44 block_bitmap_start, 48 block_bitmap_blocks,
# 52 inode_bitmap_start, 56 inode_bitmap_blocks,
# 60 inode_table_start, 64 inode_table_blocks,
# 68 log_start, 72 log_blocks, 76 data_start,
# 80 free_blocks, 84 free_inodes (以上 u32),
# 88 created_sec i64, 96 volume_id 16, 112 label 32,
# 144 checksum u32, 148 以降 0。
_SB_HEAD = struct.Struct("<8s4H18Iq16s32s")
assert _SB_HEAD.size == 144


def _sb_checksum(head256):
    """checksum 欄を 0 とした先頭 256 バイトの CRC32 (IEEE)。"""
    buf = bytearray(head256[:HEADER_BYTES])
    buf[144:148] = b"\0\0\0\0"
    return binascii.crc32(bytes(buf)) & 0xFFFFFFFF


def _render_sb(sb):
    """SB の 256 バイト見出しを作る。"""
    label = sb["label"]
    if isinstance(label, str):
        label = label.encode("utf-8")
    if len(label) > 32 or b"\0" in label:
        raise KfsError("label は NUL 無しの 32 バイトまで: %r" % (label,))
    head = _SB_HEAD.pack(
        MAGIC, sb["major"], sb["minor"], HEADER_BYTES, 0,
        sb["compat"], sb["ro_compat"], sb["incompat"],
        BLOCK, sb["total_blocks"], sb["inode_count"], ROOT_INODE,
        sb["block_bitmap_start"], sb["block_bitmap_blocks"],
        sb["inode_bitmap_start"], sb["inode_bitmap_blocks"],
        sb["inode_table_start"], sb["inode_table_blocks"],
        sb["log_start"], sb["log_blocks"], sb["data_start"],
        sb["free_blocks"], sb["free_inodes"], sb["created_sec"],
        sb["volume_id"], label.ljust(32, b"\0"))
    head = head + b"\0" * (HEADER_BYTES - len(head))
    crc = _sb_checksum(head)
    return head[:144] + struct.pack("<I", crc) + head[148:]


def _parse_sb(head, where="スーパーブロック"):
    """SB 見出しを読み、バージョンの約束まで確かめる。"""
    if len(head) < HEADER_BYTES:
        raise KfsError("%s: 短すぎる" % where)
    head = bytes(head[:HEADER_BYTES])
    (magic, major, minor, header_bytes, reserved, compat, ro_compat,
     incompat, block_size, total_blocks, inode_count, root_inode,
     bb_start, bb_blocks, ib_start, ib_blocks, it_start, it_blocks,
     log_start, log_blocks, data_start, free_blocks, free_inodes,
     created_sec, volume_id, label_raw) = _SB_HEAD.unpack(head[:144])
    if magic != MAGIC:
        raise KfsError("%s: magic が合わない: %r" % (where, magic))
    if major != KFS_VERSION_MAJOR:
        raise KfsError("%s: major %d は読めない (対応は %d)"
                       % (where, major, KFS_VERSION_MAJOR))
    if incompat & ~KNOWN_INCOMPAT:
        raise KfsError("%s: 未知の incompat フラグ %#x"
                       % (where, incompat & ~KNOWN_INCOMPAT))
    if header_bytes != HEADER_BYTES:
        raise KfsError("%s: header_bytes %d は未対応" % (where, header_bytes))
    if reserved != 0 or any(head[148:]):
        raise KfsError("%s: 予約領域が 0 でない" % where)
    stored_crc, = struct.unpack_from("<I", head, 144)
    if stored_crc != _sb_checksum(head):
        raise KfsError("%s: checksum が合わない" % where)
    if block_size != BLOCK:
        raise KfsError("%s: block_size %d は未対応" % (where, block_size))
    if root_inode != ROOT_INODE:
        raise KfsError("%s: root_inode %d は未対応" % (where, root_inode))
    label = label_raw.split(b"\0", 1)[0]
    if b"\0" in label_raw and any(label_raw[len(label) + 1:]):
        raise KfsError("%s: label の NUL 詰めが壊れている" % where)
    return {
        "major": major, "minor": minor, "compat": compat,
        "ro_compat": ro_compat, "incompat": incompat,
        "read_only": bool(ro_compat & ~KNOWN_RO_COMPAT),
        "total_blocks": total_blocks, "inode_count": inode_count,
        "root_inode": root_inode,
        "block_bitmap_start": bb_start, "block_bitmap_blocks": bb_blocks,
        "inode_bitmap_start": ib_start, "inode_bitmap_blocks": ib_blocks,
        "inode_table_start": it_start, "inode_table_blocks": it_blocks,
        "log_start": log_start, "log_blocks": log_blocks,
        "data_start": data_start, "free_blocks": free_blocks,
        "free_inodes": free_inodes, "created_sec": created_sec,
        "volume_id": volume_id,
        "label": label.decode("utf-8", "replace"),
    }


def _volume_id(nodes, total_blocks, inode_count, log_blocks,
               created_sec, label):
    """内容と生成条件から決定的に volume_id を作る。"""
    h = hashlib.sha256()
    h.update(b"kfs1-volume\0")
    h.update(struct.pack("<IIIq", total_blocks, inode_count,
                         log_blocks, created_sec))
    lab = label.encode("utf-8") if isinstance(label, str) else bytes(label)
    h.update(struct.pack("<I", len(lab)))
    h.update(lab)
    for path in sorted(nodes):
        node = nodes[path]
        h.update(path.encode("utf-8"))
        h.update(b"\0")
        h.update(struct.pack("<H", node["mode"]))
        body = node["data"] if node["kind"] == "file" else \
            node["target"] if node["kind"] == "symlink" else b""
        h.update(struct.pack("<Q", len(body)))
        h.update(hashlib.sha256(body).digest())
    return h.digest()[:16]


def build_image(files, size_bytes=None, log_blocks=256, inode_count=None,
                created_sec=0, label="KosabaOS rootfs",
                uid=0, gid=0, root_mode=0o755):
    """files から kfs イメージ (bytes) を決定的に作る。

    size_bytes 省略時は中身 + メタデータ + ログ + 余り
    (データの 1/8 か 64 ブロックの大きい方) を MiB 単位に
    丸める。指定時は 4096 の倍数で、不足なら KfsError。
    inode_count 省略時は必要数の 2 倍を 1024 単位に丸めた
    もの (最低 1024)。uid / gid は全 inode に書く。
    時刻は created_sec を mtime / ctime / birthtime に書く。
    """
    if not isinstance(log_blocks, int) or log_blocks < 0:
        raise KfsError("log_blocks が不正: %r" % (log_blocks,))
    if not -(1 << 63) <= created_sec < (1 << 63):
        raise KfsError("created_sec が i64 に収まらない")
    if not (0 <= uid < (1 << 32) and 0 <= gid < (1 << 32)):
        raise KfsError("uid / gid が u32 に収まらない")
    nodes, _ = _normalize_files(files, root_mode=root_mode)

    # inode 番号はパス順に決める (入力順に依らない)
    ordered = sorted(nodes, key=lambda p: tuple(p.split("/")) if p else ())
    inode_of = {path: i + 1 for i, path in enumerate(ordered)}
    parent_of = {"": ""}
    for path in ordered:
        if path:
            parent_of[path] = path.rpartition("/")[0]

    # 各節の中身 (データブロックに置くバイト列) を決める
    payload = {}
    for path in ordered:
        node = nodes[path]
        if node["kind"] == "dir":
            payload[path] = _dir_payload(
                node, nodes, inode_of,
                inode_of[parent_of[path]], inode_of[path])
        elif node["kind"] == "file":
            payload[path] = node["data"]
        elif len(node["target"]) > FAST_LINK_MAX:
            payload[path] = node["target"]
        else:
            payload[path] = b""        # fast symlink はブロック無し
        if _data_blocks_for(len(payload[path])) > MAX_FILE_BLOCKS:
            raise KfsError("%s: ファイルが大きすぎる" % (path or "/"))

    needed_inodes = len(ordered) + 1     # inode 0 の予約を含む
    if inode_count is None:
        inode_count = max(1024, _ceil_div(needed_inodes * 2, 1024) * 1024)
    if inode_count < needed_inodes or inode_count < 2:
        raise KfsError("inode_count %d が必要数 %d に足りない"
                       % (inode_count, needed_inodes))

    data_needed = sum(_data_blocks_for(len(payload[p]))
                      + _indirect_blocks_for(_data_blocks_for(len(payload[p])))
                      for p in ordered)
    if size_bytes is not None:
        if size_bytes % BLOCK or size_bytes <= 0:
            raise KfsError("size_bytes は 4096 の倍数にすること: %r"
                           % (size_bytes,))
        total_blocks = size_bytes // BLOCK
    else:
        slack = max(64, data_needed // 8)
        total_blocks = 256
        while True:
            lay = _layout(total_blocks, inode_count, log_blocks)
            want = lay["data_start"] + data_needed + 1 + slack
            want = _ceil_div(want, 256) * 256      # MiB 単位
            if want == total_blocks:
                break
            total_blocks = want
    lay = _layout(total_blocks, inode_count, log_blocks)
    capacity = total_blocks - 1 - lay["data_start"]   # 末尾 SB を除く
    if capacity < data_needed:
        raise KfsError(
            "イメージが小さすぎる: データ %d ブロック要るが"
            "置けるのは %d ブロック (全体 %d、ログ %d、inode %d)"
            % (data_needed, max(capacity, 0), total_blocks, log_blocks,
               inode_count))


    img = bytearray(total_blocks * BLOCK)
    used_blocks = set(range(lay["data_start"])) | {total_blocks - 1}
    next_block = [lay["data_start"]]

    def alloc(content=b""):
        """次の空きブロックを確保し、中身を書いて番号を返す。"""
        blk = next_block[0]
        next_block[0] += 1
        used_blocks.add(blk)
        img[blk * BLOCK:blk * BLOCK + len(content)] = content
        return blk

    def alloc_payload(body):
        """中身を直接 + 一段間接 + 二段間接に割り付ける。

        返り値は (direct[8], indirect, double_indirect,
        割り当てブロック数)。割り付けはデータブロックを
        論理順に置き、間接ブロックはその先のデータの
        直後に置く (近くに寄る)。
        """
        ndata = _data_blocks_for(len(body))
        chunks = [body[i * BLOCK:(i + 1) * BLOCK] for i in range(ndata)]
        direct = [0] * DIRECT
        count = 0
        for i in range(min(ndata, DIRECT)):
            direct[i] = alloc(chunks[i])
            count += 1
        indirect = 0
        double = 0
        if ndata > DIRECT:
            rest = chunks[DIRECT:DIRECT + PTRS_PER_BLOCK]
            ptrs = [alloc(c) for c in rest]
            count += len(ptrs)
            indirect = alloc(struct.pack("<%dI" % len(ptrs), *ptrs))
            count += 1
        if ndata > DIRECT + PTRS_PER_BLOCK:
            rest = chunks[DIRECT + PTRS_PER_BLOCK:]
            sub_ptrs = []
            for i in range(0, len(rest), PTRS_PER_BLOCK):
                group = rest[i:i + PTRS_PER_BLOCK]
                ptrs = [alloc(c) for c in group]
                count += len(ptrs)
                sub_ptrs.append(
                    alloc(struct.pack("<%dI" % len(ptrs), *ptrs)))
                count += 1
            double = alloc(struct.pack("<%dI" % len(sub_ptrs), *sub_ptrs))
            count += 1
        return direct, indirect, double, count

    # inode 表。割り付けは inode 番号順に行う
    for path in ordered:
        node = nodes[path]
        ino = inode_of[path]
        body = payload[path]
        if node["kind"] == "symlink" and len(node["target"]) <= FAST_LINK_MAX:
            size = len(node["target"])
            direct, indirect, double, nblocks = [0] * DIRECT, 0, 0, 0
            ptr_area = node["target"].ljust(40, b"\0")
        else:
            size = len(body)
            direct, indirect, double, nblocks = alloc_payload(body)
            ptr_area = struct.pack("<8III", *(direct + [indirect, double]))
        if node["kind"] == "dir":
            subdirs = sum(1 for c in node["children"].values()
                          if nodes[c]["kind"] == "dir")
            nlink = 2 + subdirs
        else:
            nlink = 1
        # 0 mode u16, 2 flags u16, 4 uid, 8 gid, 12 nlink (u32),
        # 16 size u64, 24 blocks u64, 32/40/48 時刻 i64 秒,
        # 56/60/64 ナノ秒 u32, 68 generation u32,
        # 72 直接 8 + 間接 2 (u32 x10、fast link は行き先),
        # 112 予約 16。atime 欄は無い。
        raw = struct.pack(
            "<HHIIIQQqqqIIII", node["mode"], 0, uid, gid, nlink,
            size, nblocks, created_sec, created_sec, created_sec,
            0, 0, 0, 1)
        raw += ptr_area + b"\0" * 16
        assert len(raw) == INODE_BYTES
        off = lay["inode_table_start"] * BLOCK + ino * INODE_BYTES
        img[off:off + INODE_BYTES] = raw

    def write_bitmap(start_block, nblocks, used, total):
        bits = bytearray(nblocks * BLOCK)
        for i in range(nblocks * BLOCK * 8):
            if i in used or i >= total:
                bits[i // 8] |= 1 << (i % 8)
        img[start_block * BLOCK:(start_block + nblocks) * BLOCK] = bits

    write_bitmap(lay["block_bitmap_start"], lay["block_bitmap_blocks"],
                 used_blocks, total_blocks)
    used_inodes = set(range(len(ordered) + 1))   # 0 予約 + 1..N
    write_bitmap(lay["inode_bitmap_start"], lay["inode_bitmap_blocks"],
                 used_inodes, inode_count)

    sb = dict(lay)
    sb.update({
        "major": KFS_VERSION_MAJOR, "minor": KFS_VERSION_MINOR, "compat": 0, "ro_compat": 0,
        "incompat": 0, "total_blocks": total_blocks,
        "inode_count": inode_count,
        "free_blocks": total_blocks - len(used_blocks),
        "free_inodes": inode_count - len(used_inodes),
        "created_sec": created_sec,
        "volume_id": _volume_id(nodes, total_blocks, inode_count,
                                log_blocks, created_sec, label),
        "label": label,
    })
    head = _render_sb(sb)
    for blk in (1, 2, total_blocks - 1):
        img[blk * BLOCK:blk * BLOCK + HEADER_BYTES] = head
    return bytes(img)


class KfsImage:
    """kfs イメージの読み口。生成側とは独立に形式を読む。"""

    def __init__(self, data):
        if isinstance(data, (bytearray, memoryview)):
            data = bytes(data)
        if not isinstance(data, bytes):
            raise KfsError("イメージは bytes で渡すこと")
        if len(data) % BLOCK or len(data) < 4 * BLOCK:
            raise KfsError("イメージの大きさが 4096 の倍数でないか"
                           "小さすぎる: %d" % len(data))
        self.data = data
        self.sb = _parse_sb(data[BLOCK:BLOCK + HEADER_BYTES])
        if self.sb["total_blocks"] != len(data) // BLOCK:
            raise KfsError("total_blocks %d と実際の大きさ %d ブロックが"
                           "合わない" % (self.sb["total_blocks"],
                                          len(data) // BLOCK))

    def block(self, blk):
        if not 0 <= blk < self.sb["total_blocks"]:
            raise KfsError("ブロック番号が範囲外: %d" % blk)
        return self.data[blk * BLOCK:(blk + 1) * BLOCK]

    def inode(self, ino):
        """inode を辞書で返す。"""
        if not 0 <= ino < self.sb["inode_count"]:
            raise KfsError("inode 番号が範囲外: %d" % ino)
        off = self.sb["inode_table_start"] * BLOCK + ino * INODE_BYTES
        raw = self.data[off:off + INODE_BYTES]
        (mode, flags, uid, gid, nlink, size, nblocks,
         mtime, ctime, birth, mtime_ns, ctime_ns, birth_ns,
         generation) = struct.unpack_from("<HHIIIQQqqqIIII", raw, 0)
        ptrs = struct.unpack_from("<10I", raw, 72)
        return {
            "inode": ino, "mode": mode, "flags": flags, "uid": uid,
            "gid": gid, "nlink": nlink, "size": size, "blocks": nblocks,
            "mtime_sec": mtime, "ctime_sec": ctime, "birth_sec": birth,
            "mtime_nsec": mtime_ns, "ctime_nsec": ctime_ns,
            "birth_nsec": birth_ns, "generation": generation,
            "direct": list(ptrs[:DIRECT]), "indirect": ptrs[8],
            "double_indirect": ptrs[9], "raw": raw,
            "kind": KIND_OF_MODE.get(mode & S_IFMT),
        }

    def _ptrs(self, blk):
        if blk == 0:
            return [0] * PTRS_PER_BLOCK
        return list(struct.unpack("<%dI" % PTRS_PER_BLOCK, self.block(blk)))

    def data_block_numbers(self, inode):
        """論理順のデータブロック番号列 (穴は 0)。"""
        ndata = _data_blocks_for(inode["size"])
        if inode["kind"] == "symlink" and inode["blocks"] == 0:
            return []
        nums = list(inode["direct"])
        if ndata > DIRECT:
            nums += self._ptrs(inode["indirect"])
        if ndata > DIRECT + PTRS_PER_BLOCK:
            for sub in self._ptrs(inode["double_indirect"]):
                if len(nums) >= ndata:
                    break
                nums += self._ptrs(sub)
        return nums[:ndata]

    def read_inode_data(self, inode):
        """通常ファイル / ディレクトリ / 長いリンクの中身。"""
        if inode["kind"] == "symlink" and inode["blocks"] == 0:
            return inode["raw"][72:72 + inode["size"]]
        out = bytearray()
        for blk in self.data_block_numbers(inode):
            out += b"\0" * BLOCK if blk == 0 else self.block(blk)
        return bytes(out[:inode["size"]])

    def dir_entries(self, ino):
        """ディレクトリ項の列 [(名前 bytes, inode, 種類, rec_len)]。

        "." ".." も含む、格納順のまま返す。
        """
        inode = self.inode(ino)
        if inode["kind"] != "dir":
            raise KfsError("inode %d はディレクトリでない" % ino)
        body = self.read_inode_data(inode)
        entries = []
        for base in range(0, len(body), BLOCK):
            off = base
            while off < base + BLOCK:
                child, rec_len, name_len, dt = struct.unpack_from(
                    "<IHBB", body, off)
                if rec_len < 8 or rec_len % 8 \
                        or off + rec_len > base + BLOCK:
                    raise KfsError("inode %d: rec_len %d が不正"
                                   % (ino, rec_len))
                if name_len == 0 or 8 + name_len > rec_len:
                    raise KfsError("inode %d: name_len %d が不正"
                                   % (ino, name_len))
                name = body[off + 8:off + 8 + name_len]
                entries.append((name, child, dt, rec_len))
                off += rec_len
        return entries


    def _lookup(self, dir_ino, name):
        """ディレクトリ 1 段で名前を引く。無ければ KfsError。"""
        for entry_name, child, _dt, _rec in self.dir_entries(dir_ino):
            if entry_name == name:
                return child
        raise KfsError("無い: %s" % name.decode("utf-8", "replace"))

    def resolve(self, path, follow_final=True):
        """パスを inode 番号に解決する。リンクは辿る。

        follow_final=False なら最後の要素のリンクは辿らない
        (lstat / readlink 用)。途中のリンクは常に辿る。
        """
        if isinstance(path, bytes):
            path = path.decode("utf-8")
        parts = [p for p in path.split("/") if p not in ("", ".")]
        cur = ROOT_INODE
        hops = 0
        i = 0
        while i < len(parts):
            part = parts[i]
            inode = self.inode(cur)
            if inode["kind"] != "dir":
                raise KfsError("%s: 途中がディレクトリでない" % path)
            if part == "..":
                cur = self._lookup(cur, b"..")
                i += 1
                continue
            child = self._lookup(cur, part.encode("utf-8"))
            child_inode = self.inode(child)
            is_final = i == len(parts) - 1
            if child_inode["kind"] == "symlink" \
                    and (follow_final or not is_final):
                hops += 1
                if hops > 40:
                    raise KfsError("%s: リンクを辿りすぎ (循環か)" % path)
                target = self.read_inode_data(child_inode).decode(
                    "utf-8", "surrogateescape")
                rest = parts[i + 1:]
                if target.startswith("/"):
                    cur = ROOT_INODE
                # 相対リンクはリンクのあるディレクトリ (cur) から
                parts = [p for p in target.split("/")
                         if p not in ("", ".")] + rest
                i = 0
                continue
            cur = child
            i += 1
        return cur

    def stat(self, path, follow=True):
        """stat 相当の辞書。リンクなら link_target も入る。"""
        ino = self.resolve(path, follow_final=follow)
        inode = self.inode(ino)
        out = {k: v for k, v in inode.items() if k != "raw"}
        out["perm"] = inode["mode"] & PERM_MASK
        if inode["kind"] == "symlink":
            out["link_target"] = self.read_inode_data(inode).decode(
                "utf-8", "surrogateescape")
        return out

    def listdir(self, path="/"):
        """ディレクトリの中身を辞書の列で返す (. と .. は除く)。"""
        ino = self.resolve(path)
        if self.inode(ino)["kind"] != "dir":
            raise KfsError("%s はディレクトリでない" % path)
        out = []
        for name, child, dt, _rec in self.dir_entries(ino):
            if name in (b".", b".."):
                continue
            inode = self.inode(child)
            out.append({
                "name": name.decode("utf-8", "surrogateescape"),
                "inode": child, "type": KIND_OF_DT.get(dt),
                "mode": inode["mode"], "size": inode["size"],
                "nlink": inode["nlink"], "uid": inode["uid"],
                "gid": inode["gid"],
            })
        return out

    def read_file(self, path):
        """通常ファイルの中身。リンクは辿る。"""
        ino = self.resolve(path)
        inode = self.inode(ino)
        if inode["kind"] != "file":
            raise KfsError("%s は通常ファイルでない" % path)
        return self.read_inode_data(inode)

    def readlink(self, path):
        ino = self.resolve(path, follow_final=False)
        inode = self.inode(ino)
        if inode["kind"] != "symlink":
            raise KfsError("%s はシンボリックリンクでない" % path)
        return self.read_inode_data(inode).decode(
            "utf-8", "surrogateescape")

    def walk(self, path="/"):
        """(パス, stat 辞書) を木の順に全部出す。リンクは辿らない。"""
        base = "/" + "/".join(
            p for p in path.split("/") if p not in ("", "."))
        stack = [(base.rstrip("/") or "/", self.resolve(path))]
        seen_dirs = set()
        while stack:
            cur_path, ino = stack.pop(0)
            inode = self.inode(ino)
            info = {k: v for k, v in inode.items() if k != "raw"}
            info["perm"] = inode["mode"] & PERM_MASK
            if inode["kind"] == "symlink":
                info["link_target"] = self.read_inode_data(inode).decode(
                    "utf-8", "surrogateescape")
            yield cur_path, info
            if inode["kind"] == "dir" and ino not in seen_dirs:
                seen_dirs.add(ino)
                children = []
                for entry in self.listdir(cur_path):
                    child_path = (cur_path.rstrip("/") + "/"
                                  + entry["name"])
                    children.append((child_path, entry["inode"]))
                stack = children + stack


def read_file(data, path):
    return KfsImage(data).read_file(path)


def listdir(data, path="/"):
    return KfsImage(data).listdir(path)


def readlink(data, path):
    return KfsImage(data).readlink(path)


def stat(data, path, follow=True):
    return KfsImage(data).stat(path, follow=follow)


def _bitmap(img, start, nblocks):
    raw = img.data[start * BLOCK:(start + nblocks) * BLOCK]
    return raw


def _bit(raw, i):
    return (raw[i // 8] >> (i % 8)) & 1


def verify_image(data, files=None):
    """イメージを独立に検証し、要約の辞書を返す。

    SB の写しと checksum、バージョンと機能フラグ、領域配置、
    ビットマップと実体 (inode から辿れるブロック) の照合、
    ディレクトリ項、nlink、空き数を見る。files を渡すと
    build_image と同じ形の期待値として、全パスの種類・mode・
    中身 (リンクは行き先) の一致まで見る。失敗は KfsError。
    未知 ro_compat フラグは失敗でなく要約の read_only=True
    になる。未知 compat は無視する。
    """
    img = KfsImage(data)
    sb = img.sb
    warnings = []
    total = sb["total_blocks"]
    inode_count = sb["inode_count"]
    if inode_count < 2:
        raise KfsError("inode_count が小さすぎる: %d" % inode_count)
    if any(img.block(0)):
        raise KfsError("予約ブロック 0 が 0 埋めでない")
    primary = img.block(1)
    if any(primary[HEADER_BYTES:]):
        raise KfsError("スーパーブロックの見出し以降が 0 でない")
    for blk, where in ((2, "SB の写し (ブロック 2)"),
                       (total - 1, "SB の写し (最後のブロック)")):
        _parse_sb(img.block(blk), where)      # magic / 版 / checksum
        if img.block(blk) != primary:
            raise KfsError("%s が主 SB と一致しない" % where)
    lay = _layout(total, inode_count, sb["log_blocks"])
    for key, want in lay.items():
        if sb[key] != want:
            raise KfsError("領域配置が合わない: %s は %d のはずが %d"
                           % (key, want, sb[key]))
    if sb["data_start"] >= total - 1:
        raise KfsError("データ領域が無い (data_start=%d, 全体=%d)"
                       % (sb["data_start"], total))
    if any(img.data[sb["log_start"] * BLOCK:
                    (sb["log_start"] + sb["log_blocks"]) * BLOCK]):
        warnings.append("ログ領域が 0 でない (段0では未使用のはず)")

    block_bits = _bitmap(img, sb["block_bitmap_start"],
                         sb["block_bitmap_blocks"])
    inode_bits = _bitmap(img, sb["inode_bitmap_start"],
                         sb["inode_bitmap_blocks"])
    for i in range(total, sb["block_bitmap_blocks"] * BLOCK * 8):
        if not _bit(block_bits, i):
            raise KfsError("ブロックビットマップの範囲外ビット %d が"
                           "立っていない" % i)
    for i in range(inode_count, sb["inode_bitmap_blocks"] * BLOCK * 8):
        if not _bit(inode_bits, i):
            raise KfsError("inode ビットマップの範囲外ビット %d が"
                           "立っていない" % i)
    for blk in list(range(sb["data_start"])) + [total - 1]:
        if not _bit(block_bits, blk):
            raise KfsError("メタデータ / ログ / 末尾ブロック %d が"
                           "空きになっている" % blk)
    if not _bit(inode_bits, 0):
        raise KfsError("予約 inode 0 が空きになっている")


    referenced = {}          # ブロック番号 -> 所有者の説明
    checked = {}             # inode 番号 -> inode 辞書
    payload_of = {}          # inode 番号 -> 中身 bytes
    subdirs_of = {}          # ディレクトリ inode -> 子ディレクトリ数
    refs = {}                # inode 番号 -> 目録項からの参照数

    def claim(blk, owner):
        if not sb["data_start"] <= blk < total - 1:
            raise KfsError("%s: ブロック %d がデータ領域の外"
                           % (owner, blk))
        if blk in referenced:
            raise KfsError("ブロック %d が二重に使われている (%s と %s)"
                           % (blk, referenced[blk], owner))
        referenced[blk] = owner

    def check_inode(ino, path):
        """inode 1 個の欄とブロック割り当てを確かめる。"""
        if ino in checked:
            return checked[ino]
        inode = img.inode(ino)
        owner = path or "/"
        if inode["kind"] is None:
            raise KfsError("%s: mode の種類ビットが不正: %o"
                           % (owner, inode["mode"]))
        if inode["mode"] & ~S_IFMT & ~PERM_MASK:
            raise KfsError("%s: mode に未知のビットがある" % owner)
        if inode["flags"]:
            warnings.append("%s: 未知の inode flags %#x"
                            % (owner, inode["flags"]))
        if any(inode[k] >= 1000000000 for k in
               ("mtime_nsec", "ctime_nsec", "birth_nsec")):
            raise KfsError("%s: ナノ秒欄が範囲外" % owner)
        if any(inode["raw"][112:]):
            raise KfsError("%s: inode の予約領域が 0 でない" % owner)
        if inode["generation"] == 0:
            warnings.append("%s: generation が 0" % owner)
        size = inode["size"]
        if inode["kind"] == "dir" and (size == 0 or size % BLOCK):
            raise KfsError("%s: ディレクトリの size %d が不正"
                           % (owner, size))
        if inode["kind"] == "symlink" and size == 0:
            raise KfsError("%s: リンクの行き先が空" % owner)
        if size > MAX_FILE_BLOCKS * BLOCK:
            raise KfsError("%s: size が形式の上限を超える" % owner)
        if inode["kind"] == "symlink" and inode["blocks"] == 0:
            if size > FAST_LINK_MAX:
                raise KfsError("%s: fast symlink なのに size %d > %d"
                               % (owner, size, FAST_LINK_MAX))
            if any(inode["raw"][72 + size:112]):
                raise KfsError("%s: fast symlink の余りが 0 でない" % owner)
            payload_of[ino] = inode["raw"][72:72 + size]
            checked[ino] = inode
            return inode
        ndata = _data_blocks_for(size)
        nums = []
        allocated = 0
        for i, blk in enumerate(inode["direct"]):
            if i >= ndata and blk:
                raise KfsError("%s: size の先の直接ブロックが立っている"
                               % owner)
            nums.append(blk)
        if ndata <= DIRECT and (inode["indirect"]
                                or inode["double_indirect"]):
            raise KfsError("%s: 不要な間接ブロックが立っている" % owner)
        if ndata > DIRECT:
            want = min(ndata - DIRECT, PTRS_PER_BLOCK)
            if inode["indirect"]:
                claim(inode["indirect"], owner + " の一段間接")
                allocated += 1
                ptrs = img._ptrs(inode["indirect"])
                if any(ptrs[want:]):
                    raise KfsError("%s: 一段間接の余りが 0 でない" % owner)
                nums += ptrs[:want]
            else:
                nums += [0] * want
        if ndata <= DIRECT + PTRS_PER_BLOCK and inode["double_indirect"]:
            raise KfsError("%s: 不要な二段間接が立っている" % owner)
        if ndata > DIRECT + PTRS_PER_BLOCK:
            want = ndata - DIRECT - PTRS_PER_BLOCK
            groups = _ceil_div(want, PTRS_PER_BLOCK)
            if inode["double_indirect"]:
                claim(inode["double_indirect"], owner + " の二段間接")
                allocated += 1
                subs = img._ptrs(inode["double_indirect"])
                if any(subs[groups:]):
                    raise KfsError("%s: 二段間接の余りが 0 でない" % owner)
                for g in range(groups):
                    gwant = min(want - g * PTRS_PER_BLOCK, PTRS_PER_BLOCK)
                    if subs[g]:
                        claim(subs[g], owner + " の二段間接の子")
                        allocated += 1
                        ptrs = img._ptrs(subs[g])
                        if any(ptrs[gwant:]):
                            raise KfsError("%s: 二段間接の子の余りが"
                                           "0 でない" % owner)
                        nums += ptrs[:gwant]
                    else:
                        nums += [0] * gwant
            else:
                nums += [0] * want
        for blk in nums[:ndata]:
            if blk:
                claim(blk, owner)
                allocated += 1
        if inode["kind"] == "dir" and any(b == 0 for b in nums[:ndata]):
            raise KfsError("%s: ディレクトリに穴がある" % owner)
        if allocated != inode["blocks"]:
            raise KfsError("%s: blocks 欄 %d と実際の割り当て %d が"
                           "合わない" % (owner, inode["blocks"], allocated))
        out = bytearray()
        for blk in nums[:ndata]:
            out += b"\0" * BLOCK if blk == 0 else img.block(blk)
        payload_of[ino] = bytes(out[:size])
        if inode["kind"] == "symlink" and b"\0" in payload_of[ino]:
            raise KfsError("%s: リンクの行き先に NUL がある" % owner)
        checked[ino] = inode
        return inode


    # ルートから木を辿る。ディレクトリは 1 回だけ訪れる
    actual = {}              # パス -> inode 番号 (ルート除く)
    dir_parent = {ROOT_INODE: ROOT_INODE}
    queue = [(ROOT_INODE, "")]
    root = check_inode(ROOT_INODE, "")
    if root["kind"] != "dir":
        raise KfsError("ルート inode がディレクトリでない")
    while queue:
        ino, path = queue.pop(0)
        entries = img.dir_entries(ino)
        if len(entries) < 2 or entries[0][0] != b"." \
                or entries[1][0] != b"..":
            raise KfsError("%s: . と .. が先頭に無い" % (path or "/"))
        seen_names = set()
        subdirs = 0
        for idx, (name, child, dt, _rec) in enumerate(entries):
            if name in seen_names:
                raise KfsError("%s: 名前が重なっている: %r"
                               % (path or "/", name))
            seen_names.add(name)
            if b"/" in name or b"\0" in name or len(name) > MAX_NAME:
                raise KfsError("%s: 名前が不正: %r" % (path or "/", name))
            if child == 0 or child >= inode_count:
                raise KfsError("%s: 項 %r の inode %d が範囲外"
                               % (path or "/", name, child))
            if dt not in KIND_OF_DT:
                raise KfsError("%s: 項 %r の種類 %d が不正"
                               % (path or "/", name, dt))
            if idx == 0:
                if child != ino or dt != DT_DIR:
                    raise KfsError("%s: . が自分を指していない"
                                   % (path or "/"))
                continue
            if idx == 1:
                if child != dir_parent[ino] or dt != DT_DIR:
                    raise KfsError("%s: .. が親を指していない"
                                   % (path or "/"))
                continue
            if name in (b".", b".."):
                raise KfsError("%s: . / .. が先頭以外にある"
                               % (path or "/"))
            name_str = name.decode("utf-8", "surrogateescape")
            child_path = name_str if not path else path + "/" + name_str
            child_inode = check_inode(child, child_path)
            if KIND_OF_DT[dt] != child_inode["kind"]:
                raise KfsError("%s: 項の種類と inode の種類が合わない"
                               % child_path)
            refs[child] = refs.get(child, 0) + 1
            actual[child_path] = child
            if child_inode["kind"] == "dir":
                subdirs += 1
                if child in dir_parent:
                    raise KfsError("%s: ディレクトリが二重に指されている"
                                   " (循環かハードリンク)" % child_path)
                dir_parent[child] = ino
                queue.append((child, child_path))
        subdirs_of[ino] = subdirs

    # nlink の照合
    for ino, inode in checked.items():
        if inode["kind"] == "dir":
            want = 2 + subdirs_of.get(ino, 0)
        else:
            want = refs.get(ino, 0)
        if inode["nlink"] != want:
            raise KfsError("inode %d: nlink %d のはずが %d"
                           % (ino, want, inode["nlink"]))

    # ビットマップと実体の照合
    used_inodes = {i for i in range(inode_count) if _bit(inode_bits, i)}
    if used_inodes != set(checked) | {0}:
        orphan = sorted(used_inodes - set(checked) - {0})
        missing = sorted(set(checked) - used_inodes)
        raise KfsError("inode ビットマップと実体が合わない"
                       " (孤児 %s、空き扱いの実体 %s)"
                       % (orphan[:8], missing[:8]))
    table = sb["inode_table_start"] * BLOCK
    for ino in range(inode_count):
        if ino not in used_inodes and any(
                img.data[table + ino * INODE_BYTES:
                         table + (ino + 1) * INODE_BYTES]):
            raise KfsError("未使用 inode %d の欄が 0 でない" % ino)
    used_data = {b for b in range(sb["data_start"], total - 1)
                 if _bit(block_bits, b)}
    if used_data != set(referenced):
        raise KfsError("ブロックビットマップと実体が合わない"
                       " (誰も指さない使用中 %s、空き扱いの実体 %s)"
                       % (sorted(used_data - set(referenced))[:8],
                          sorted(set(referenced) - used_data)[:8]))
    free_blocks = total - sum(1 for b in range(total)
                              if _bit(block_bits, b))
    free_inodes = inode_count - len(used_inodes)
    if sb["free_blocks"] != free_blocks:
        raise KfsError("SB の free_blocks %d と数え直し %d が合わない"
                       % (sb["free_blocks"], free_blocks))
    if sb["free_inodes"] != free_inodes:
        raise KfsError("SB の free_inodes %d と数え直し %d が合わない"
                       % (sb["free_inodes"], free_inodes))


    # files 指定時は期待値と全件照合する
    if files is not None:
        nodes, root_explicit = _normalize_files(files)
        if root_explicit and checked[ROOT_INODE]["mode"] != nodes[""]["mode"]:
            raise KfsError("ルートの mode が合わない: %o のはずが %o"
                           % (nodes[""]["mode"],
                              checked[ROOT_INODE]["mode"]))
        expected = set(nodes) - {""}
        if set(actual) != expected:
            raise KfsError("パスの集合が合わない (不足 %s、余分 %s)"
                           % (sorted(expected - set(actual))[:8],
                              sorted(set(actual) - expected)[:8]))
        for path in sorted(expected):
            node = nodes[path]
            inode = checked[actual[path]]
            if inode["kind"] != node["kind"] \
                    or inode["mode"] != node["mode"]:
                raise KfsError("%s: 種類 / mode が合わない (%s %o のはずが"
                               " %s %o)" % (path, node["kind"], node["mode"],
                                            inode["kind"], inode["mode"]))
            if node["kind"] == "file" \
                    and payload_of[actual[path]] != node["data"]:
                raise KfsError("%s: 中身が合わない" % path)
            if node["kind"] == "symlink" \
                    and payload_of[actual[path]] != node["target"]:
                raise KfsError("%s: リンクの行き先が合わない" % path)

    counts = {"file": 0, "dir": 0, "symlink": 0}
    for ino in actual.values():
        counts[checked[ino]["kind"]] += 1
    return {
        "ok": True,
        "version": "%d.%d" % (sb["major"], sb["minor"]),
        "read_only": sb["read_only"],
        "label": sb["label"],
        "volume_id": sb["volume_id"].hex(),
        "created_sec": sb["created_sec"],
        "size_bytes": total * BLOCK,
        "total_blocks": total,
        "inode_count": inode_count,
        "used_inodes": len(checked),
        "free_blocks": free_blocks,
        "free_inodes": free_inodes,
        "data_start": sb["data_start"],
        "log_blocks": sb["log_blocks"],
        "files": counts["file"],
        "dirs": counts["dir"] + 1,       # ルートを含む
        "symlinks": counts["symlink"],
        "warnings": warnings,
    }


def collect_dir(src):
    """ディレクトリ木を files の形に集める (mkfs CLI 用)。

    名前順に辿る決定的な集め方。リンクは辿らず行き先を
    そのまま入れる。通常ファイル / ディレクトリ / リンク
    以外があれば KfsError。mode は実ファイルの権限ビット。
    """
    if not os.path.isdir(src):
        raise KfsError("ディレクトリでない: %s" % src)
    files = []

    def walk(host_dir, logical):
        for name in sorted(os.listdir(host_dir)):
            host = os.path.join(host_dir, name)
            path = name if not logical else logical + "/" + name
            st = os.lstat(host)
            mode = st.st_mode & PERM_MASK
            if os.path.islink(host):
                files.append((path, None, mode, os.readlink(host)))
            elif os.path.isdir(host):
                files.append((path, None, mode))
                walk(host, path)
            elif os.path.isfile(host):
                with open(host, "rb") as f:
                    files.append((path, f.read(), mode))
            else:
                raise KfsError("対応しない種類のファイル: %s" % host)

    walk(src, "")
    root_mode = os.lstat(src).st_mode & PERM_MASK
    return files, root_mode


def _mode_str(mode):
    kind = KIND_OF_MODE.get(mode & S_IFMT, "?")
    head = {"file": "-", "dir": "d", "symlink": "l"}.get(kind, "?")
    out = [head]
    for shift, chars in ((6, "rwx"), (3, "rwx"), (0, "rwx")):
        bits = (mode >> shift) & 7
        out.append(chars[0] if bits & 4 else "-")
        out.append(chars[1] if bits & 2 else "-")
        out.append(chars[2] if bits & 1 else "-")
    if mode & 0o4000:
        out[3] = "s" if out[3] == "x" else "S"
    if mode & 0o2000:
        out[6] = "s" if out[6] == "x" else "S"
    if mode & 0o1000:
        out[9] = "t" if out[9] == "x" else "T"
    return "".join(out)


def _load(path):
    with open(path, "rb") as f:
        return f.read()


def main(argv=None):
    ap = argparse.ArgumentParser(
        description="kfs 段0 の生成・検証道具")
    sub = ap.add_subparsers(dest="cmd", required=True)
    p = sub.add_parser("check", help="イメージを検証する")
    p.add_argument("image")
    p = sub.add_parser("ls", help="ディレクトリを一覧する")
    p.add_argument("-l", action="store_true", help="詳しく出す")
    p.add_argument("-R", action="store_true", help="再帰的に出す")
    p.add_argument("image")
    p.add_argument("path", nargs="?", default="/")
    p = sub.add_parser("cat", help="ファイルの中身を出す")
    p.add_argument("image")
    p.add_argument("path")
    p = sub.add_parser("stat", help="stat 相当を出す")
    p.add_argument("image")
    p.add_argument("path")
    p = sub.add_parser("readlink", help="リンクの行き先を出す")
    p.add_argument("image")
    p.add_argument("path")
    p = sub.add_parser("mkfs", help="ディレクトリからイメージを作る")
    p.add_argument("src")
    p.add_argument("image")
    p.add_argument("--size-mib", type=int, default=None)
    p.add_argument("--log-blocks", type=int, default=256)
    p.add_argument("--inode-count", type=int, default=None)
    p.add_argument("--label", default="KosabaOS rootfs")
    p.add_argument("--created-sec", type=int, default=0)
    args = ap.parse_args(argv)
    try:
        if args.cmd == "check":
            info = verify_image(_load(args.image))
            for key in ("version", "label", "volume_id", "created_sec",
                        "size_bytes", "total_blocks", "inode_count",
                        "used_inodes", "free_blocks", "free_inodes",
                        "data_start", "log_blocks", "files", "dirs",
                        "symlinks", "read_only"):
                print("%s: %s" % (key, info[key]))
            for warning in info["warnings"]:
                print("warning: %s" % warning)
            print("check OK")
        elif args.cmd == "ls":
            img = KfsImage(_load(args.image))
            if args.R:
                for path, info in img.walk(args.path):
                    if args.l:
                        print("%s %8d %s" % (_mode_str(info["mode"]),
                                             info["size"], path))
                    else:
                        print(path)
            else:
                for entry in img.listdir(args.path):
                    if args.l:
                        print("%s %8d %s" % (_mode_str(entry["mode"]),
                                             entry["size"],
                                             entry["name"]))
                    else:
                        print(entry["name"])
        elif args.cmd == "cat":
            sys.stdout.buffer.write(
                KfsImage(_load(args.image)).read_file(args.path))
        elif args.cmd == "stat":
            info = KfsImage(_load(args.image)).stat(
                args.path, follow=False)
            for key in ("inode", "kind", "mode", "uid", "gid", "nlink",
                        "size", "blocks", "mtime_sec", "ctime_sec",
                        "birth_sec", "generation", "link_target"):
                if key in info:
                    value = info[key]
                    if key == "mode":
                        value = "%s (%o)" % (_mode_str(value), value)
                    print("%s: %s" % (key, value))
        elif args.cmd == "readlink":
            print(KfsImage(_load(args.image)).readlink(args.path))
        elif args.cmd == "mkfs":
            files, root_mode = collect_dir(args.src)
            img = build_image(
                files,
                size_bytes=(args.size_mib * 1024 * 1024
                            if args.size_mib else None),
                log_blocks=args.log_blocks,
                inode_count=args.inode_count,
                created_sec=args.created_sec, label=args.label,
                root_mode=root_mode)
            info = verify_image(img, files)
            with open(args.image, "wb") as f:
                f.write(img)
            print("wrote %s (%d バイト、ファイル %d、ディレクトリ %d、"
                  "リンク %d、検証 OK)"
                  % (args.image, len(img), info["files"], info["dirs"],
                     info["symlinks"]))
    except KfsError as e:
        print("make_kfs: %s" % e, file=sys.stderr)
        return 1
    except OSError as e:
        print("make_kfs: %s" % e, file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())

#!/usr/bin/env python3
# test-select.py -- test.sh の部分実行 (シナリオの選択)。
# 設計は doc/test-selection.md。IwaC の test-select.py
# (~/workspace/iwac/iwac) と同じ考え方を KosabaOS の
# シナリオ形式に合わせたもの。
#
#   ./test.sh --list            シナリオの見出し一覧
#   ./test.sh --only AY         コードが AY のシナリオだけ
#   ./test.sh --only oled       見出しに oled を含むシナリオ
#   ./test.sh --only AY oled    複数指定は和集合
#
# test.sh の先頭から委譲される。直接
# `python3 test-select.py --only AY` でもよい。
# 仕組み: test.sh をシナリオ見出し
# (echo "== scenario XX: ... ==") で割り、前文
# (ビルド、ヘルパー関数、カウンタ) は常に含め、
# 選ばれたシナリオと、ホスト側ファイルの依存で
# 必要になるシナリオを集めて実行する。

import os
import re
import subprocess
import sys

HDR = re.compile(r'^echo "== scenario ([A-Z]+): (.*) =="$')
SUMMARY = 'echo "== summary =="'
FUNC = re.compile(r"^([A-Za-z_][A-Za-z0-9_]*)\(\) \{$")
# ホスト側ファイルの読み書き (リダイレクトと cp)。
# ゲスト側の名前 (printf で送る hello.txt 等) は
# リダイレクトの後には来ないので、ここには拾われない
WRITE = re.compile(r">>?\s*([A-Za-z0-9_.-]+\.[A-Za-z0-9]+)")
READ = re.compile(r"<\s*([A-Za-z0-9_.-]+\.[A-Za-z0-9]+)")
CP = re.compile(r"(?:^|\s)cp\s+(.+)$")


def split_scenarios(lines):
    """前文とシナリオの並び [(コード, 見出し, 開始行, [行])]。
    末尾の summary ブロックはどのシナリオにも入れない"""
    prelude = []
    sections = []
    cur = None
    for i, ln in enumerate(lines, 1):
        m = HDR.match(ln)
        if m:
            cur = (m.group(1), m.group(2), i, [ln])
            sections.append(cur)
        elif ln == SUMMARY:
            cur = None
        elif cur is None:
            if not sections:
                prelude.append(ln)
        else:
            cur[3].append(ln)
    return prelude, sections


def extract_functions(body):
    """本文から関数定義を取り出す [(名前, [行])]。
    定義は行頭の `名前() {` から、行頭の `}` まで"""
    funcs = []
    i = 0
    while i < len(body):
        m = FUNC.match(body[i])
        if m:
            j = i + 1
            while j < len(body) and body[j] != "}":
                j += 1
            if j < len(body):
                funcs.append((m.group(1), body[i:j + 1]))
                i = j + 1
                continue
        i += 1
    return funcs


def file_refs(body):
    """本文のホスト側ファイル参照 (作る集合, 読む集合)。
    cp は最初の語が読み、残りが書き"""
    made, read = set(), set()
    for ln in body:
        made.update(WRITE.findall(ln))
        read.update(READ.findall(ln))
        m = CP.search(ln)
        if m:
            args = [a for a in m.group(1).split()
                    if not a.startswith("-")]
            if len(args) >= 2:
                read.add(args[0])
                made.update(args[1:])
    return made, read


def main():
    here = os.path.dirname(os.path.abspath(__file__))
    src_path = os.path.join(here, "test.sh")
    with open(src_path, encoding="utf-8") as f:
        lines = f.read().split("\n")
    prelude, sections = split_scenarios(lines)
    total = len(sections)

    args = sys.argv[1:]
    if args and args[0] == "--list":
        for code, title, start, _body in sections:
            print(f"{code:>3s} (line {start:4d}): {title}")
        print(f"全 {total} シナリオ")
        return 0
    if not args or args[0] != "--only" or len(args) < 2:
        print("usage: test-select.py --list | --only <語>...",
              file=sys.stderr)
        return 2
    patterns = args[1:]

    # 選択: コードに完全一致すればそのシナリオだけ。
    # そうでなければ見出しへの部分一致 (和集合)
    codes = {code for code, _t, _s, _b in sections}
    selected = set()
    for pat in patterns:
        if pat in codes:
            hits = [k for k, (c, _t, _s, _b) in enumerate(sections)
                    if c == pat]
        else:
            hits = [k for k, (_c, t, _s, _b) in enumerate(sections)
                    if pat in t]
        if not hits:
            print(f"test-select: コードにも見出しにも '{pat}' に"
                  f"一致するシナリオが無い "
                  f"(--list で一覧が見られる)", file=sys.stderr)
            return 2
        selected.update(hits)

    # 関数の巻き上げ: 全シナリオの定義を集める
    # (現行の test.sh ではヘルパーは全部前文にあるので
    #  実際には空。IwaC 版との parity のために残す)
    funcs = {}
    for _c, _t, _s, body in sections:
        for name, flines in extract_functions(body):
            funcs.setdefault(name, flines)

    # ホスト側ファイルの作り手 (1 シナリオだけが作る
    # ものだけを依存対象にする。前文が作るものは除く)
    pre_made, _pre_read = file_refs(prelude)
    creators = {}
    multi = set()
    refs = {}
    for k, (_c, _t, _s, body) in enumerate(sections):
        made, read = file_refs(body)
        refs[k] = read
        for fname in made:
            if fname in creators and creators[fname] != k:
                multi.add(fname)
            creators.setdefault(fname, k)
    for fname in multi:
        del creators[fname]
    for fname in pre_made:
        creators.pop(fname, None)

    # シナリオ -> 依存するシナリオ
    deps = {}
    for k in range(total):
        d = set()
        for fname in refs[k]:
            c = creators.get(fname)
            if c is not None and c != k:
                d.add(c)
        deps[k] = d

    # 推移的に閉じる
    chosen = set(selected)
    stack = list(selected)
    while stack:
        k = stack.pop()
        for d in deps.get(k, ()):
            if d not in chosen:
                chosen.add(d)
                stack.append(d)
    order = sorted(chosen)

    print("test-select: 実行するシナリオ:")
    for k in order:
        mark = "" if k in selected else " (依存で追加)"
        print(f"  - {sections[k][0]}: {sections[k][1]}{mark}")

    # 組み立て: 前文 + 巻き上げた関数 + 選ばれたシナリオ
    # + 部分実行用の summary (全体実行の ALL PASS とは
    # 区別する)
    out = list(prelude)
    if funcs:
        out.append("")
        out.append("# --- test-select が巻き上げた関数定義 ---")
        for name, flines in funcs.items():
            out.extend(flines)
            out.append("")
    for k in order:
        out.extend(sections[k][3])
    out.append('echo "== summary (partial) =="')
    out.append('if [ "$fails" -eq 0 ]; then')
    out.append(f'    echo "PARTIAL PASS ({len(order)}/{total} scenarios)"')
    out.append('else')
    out.append(f'    echo "PARTIAL FAIL: $fails scenario(s) failed '
               f'({len(order)}/{total} scenarios)"')
    out.append('fi')
    out.append('exit "$fails"')
    out.append("")

    run_path = os.path.join(here, ".test-select-run.sh")
    with open(run_path, "w", encoding="utf-8") as f:
        f.write("\n".join(out))
    rc = subprocess.call(["sh", run_path])
    if rc == 0:
        os.unlink(run_path)
    else:
        print(f"test-select: 失敗。組み立てたスクリプトは "
              f"{run_path} に残した", file=sys.stderr)
    return rc


if __name__ == "__main__":
    sys.exit(main())

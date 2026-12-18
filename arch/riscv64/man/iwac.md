# iwac - C コンパイラ

## Synopsis

    iwac [options] file.c ... [--out output.elf]

## Description

IwaC は自作 C コンパイラのサブセットで、KosabaOS 用 ELF を
既定で出力する。出力先は `--out` で指定し、無指定では
`hello.elf` になる。

    iwac --out hello.elf hello.c
    chmod +x hello.elf
    hello.elf

printf 等の libc を使う場合は、ヘッダの場所と必要な
libc ソースを一緒に渡す。libc 一式は
`/usr/include/`、例は
`/usr/share/examples/hello-libc.c` にある。

    iwac --out hello.elf -I /usr/include hello.c \
      /usr/lib/stdio.c /usr/lib/fmt_float.c \
      /usr/lib/string.c /usr/lib/malloc.c \
      /usr/lib/kosaba_io.c

入っている版と出所は `/usr/share/doc/iwac/NOTICE.md` を参照。
wc、cat、head、tail は OpenBSD ユーティリティの移植で、
元ソースは `/usr/share/userland/` (移植は `ports/`、自前実装は `own/`)、ライセンス表示は `/usr/share/licenses/` にある。

このコマンドは virt 向けの素材として入る場合だけ存在する。

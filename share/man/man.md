# man - manual pages

## Synopsis

    man <name>

## Description

`/usr/share/man/<name>.md` をそのまま表示する。
旧形式の `<name>.txt` しか無いときは、そちらを表示する
(`.md` が優先)。
ページも man 自体もディスク側 rootfs に置くので、
ディスクが無いときは使えない (Nish の help が残る)。
名前は大文字でもよい。ページが無ければ
`man: no manual entry for <name>` と出して終わる。

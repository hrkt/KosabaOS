# fnv - FNV-1a-64 hash of files

## Synopsis

    fnv <path>...

## Description

ファイルごとに FNV-1a-64 ハッシュと大きさを 1 行で出す。

    fnv=<16 hex> size=<bytes> <path>

読めないファイルはエラー行を出して次へ進む。
終了ステータスは、全部読めたら 0、どれか失敗したら 1、
引数が無ければ 2。
rootfs の MANIFEST.TXT の fnv1a64 列と照合できる。

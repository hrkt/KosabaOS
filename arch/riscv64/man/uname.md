# uname - kernel version

## Synopsis

    uname

## Description

`KosabaOS <番号> (<ハッシュ>)` と 1 行出す。番号は
リポジトリ直下の `VERSION` ファイルが正本 (例: `0.1.0`)、
ハッシュはビルド時の git の短いハッシュで、作業ツリーが
汚れていれば `-dirty` が付く。ブートログの `version:` 行と同じ文字列なので、
起動後にいまのカーネルがどの版か確かめるための口。
引数は取らない。

# uname - kernel version

## Synopsis

    uname

## Description

`KosabaOS <バージョン>` と 1 行出す。バージョンはビルド時の
git の短いハッシュで、作業ツリーが汚れていれば `-dirty` が
付く。ブートログの `version:` 行と同じ文字列なので、
起動後にいまのカーネルがどの版か確かめるための口。
引数は取らない。

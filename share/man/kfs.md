# kfs - KosabaOS file system

## Synopsis

    /usr (FAT 上の KOSABA.IMG、読み専用)

## Description

kfs は KosabaOS の独自ファイルシステムである。
`/usr` は SD カードの FAT 上に置いたイメージ
ファイル `KOSABA.IMG` の中身で、現在の形式
バージョンは 1.0 である。起動ログに
`[kfs] /usr mounted (kfs 1.0, readonly, kernel 0.3.0)`
の形で、形式バージョンとカーネルバージョンの
組み合わせが出る。組み合わせ表に無い版では
付けず、`/usr` の点だけが見える。

イメージが無いカードでは、従来の FAT 上の
`KOSABA/` を `/usr` として使う (旧カード互換)。
イメージがあるが壊れている・版が合わない場合は
そちらへ落とさない。

## Notes

- 読み専用である。`/usr` への書き込み・作成・
  削除・モード変更は失敗する。更新はイメージの
  入れ替えで行う
- 名前は大文字小文字を区別する。FAT の 8.3 別名
  (`.ELF` 等) は無い
- モード・所有者 (uid/gid)・inode は実物である。
  実行可否はモードの実行ビットで決まる
- マウント中の `KOSABA.IMG` 自身は、ゲストから
  削除・切り捨てできない
- atime は持たない (noatime)
- シンボリックリンクは形式にあるが、追跡は
  まだ実装していない

設計の詳細はリポジトリの doc/kosaba-fs-design.md。

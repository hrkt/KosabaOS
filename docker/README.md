# KosabaOS を Docker で動かす (試作)

QEMU virt の上で KosabaOS を起動し、シリアルコンソールで
Nish のプロンプトに直行するコンテナ。ブラウザで動く
web-demo と並ぶ、もう一つの「どこでも動く」形。

web-demo との違い:

- こちらは QEMU なので実時間で動く。音と画面は当面なし
  (シリアル保守路のみ。仮想ディスプレイは範囲外)
- `/mnt/sd` の FAT イメージをボリュームに置けば、
  書き込んだファイルが次回起動にも残る

## ビルドと実行

リポジトリ直下で:

```sh
docker build -f docker/Dockerfile \
  --build-arg KERNEL_VERSION=$(git rev-parse --short=7 HEAD) \
  --build-arg KOSABA_BUILD_NUMBER=$(git rev-list --count HEAD) \
  -t kosabaos .
docker run --rm -it kosabaos
```

起動すると OpenSBI のバナーと KosabaOS のロゴのあと、
`nish>` プロンプトが出る。`help`、`ls /`、`ls /usr/bin`、
`man wm` などが使える。

終了は **Ctrl-A x** (QEMU のエスケープ)。Ctrl-C は
ゲストへ文字として届くので、コンテナの終了には使わない。
Ctrl-A c で QEMU モニタへ切り替わる。

## ディスク (/mnt/sd) と永続化

`/mnt/sd` は virtio-blk の FAT イメージで、同梱の
rootfs.img が SD 役を兼ねる (`/usr` は FAT 上の
KOSABA.IMG、kfs 読み専用。man ページは
この中にある)。初回起動時に `/data/sd.img` へ複製され、
以後はそちらが使われる。

書き込みを残すにはボリュームを付ける:

```sh
docker run --rm -it -v kosabaos-data:/data kosabaos
```

付けなければ、書き込みはコンテナと一緒に消える。
自分の FAT イメージを使いたい場合は、`sd.img` という
名前で `/data` に置く (ホストのディレクトリを
`-v "$PWD/data:/data"` のように付ける)。

ディスク無しで起動する場合は `KOSABA_SD=none` を渡す。
埋め込み ramdisk のみで動き、`/usr` と man は使えない:

```sh
docker run --rm -it -e KOSABA_SD=none kosabaos
```

追加の引数は QEMU へそのまま渡る。例えばメモリ量の
変更は `docker run --rm -it kosabaos -m 256M` の形
(既定の `-m 128M` の後ろに付くので、後勝ちになる)。

## イメージの中身

マルチステージ構成で、builder がソースからカーネル
(virt) と rootfs.img を生成し、runtime には
qemu-system-riscv64、OpenSBI、成果物だけが入る。

ikesu、nami、karei 等の素材依存プログラムは入らない。
web-demo の Actions 版と同じ割り切りで、`ls /usr/bin`
の顔ぶれは素材のある手元ビルドより小さい。

## 同梱ツールと謝辞

目的の区分ごとに挙げる。起動時の Nish の挨拶にも
同梱ツールの案内が短く出る。

### 実行の土台として使っているもの

- QEMU (qemu-system-riscv64) — virt マシンの実行
- [OpenSBI](https://github.com/riscv-software-src/opensbi)
  (BSD-2-Clause) — ブートファームウェア

### ユーザーランドとして入っているもの

- [IwaC](https://github.com/hrkt/IwaC) — 自作 C コンパイラ。
  ゲスト上で `iwac` として動き、libc (ヘッダは
  `/usr/include/`、ソースは `/usr/lib/`) と合わせて
  KosabaOS 上でコンパイルできる。ビルド時に公開
  リポジトリから固定コミットを取得する
  (`tools/build/build-iwac-materials.sh`)。出所と版は
  ゲスト内の `/usr/share/doc/iwac/NOTICE.md` にある
- OpenBSD ユーティリティの移植 `wc` / `cat` / `head` / `tail` / `ls` / `echo` / `tee` /
  `tr` / `cut` / `uniq` / `true` / `false` / `od` / `kill` /
  `cp` / `mv` / `rm` / `mkdir` / `rmdir`
  — 元ソースはゲスト内の `/usr/share/userland/ports/`、
  ライセンス文の写しは `/usr/share/licenses/` 配下に
  置いてある (`true` / `false` は public domain)
- `fgrep` — 固定文字列検索 (grep -F 相当) の自前実装。
  元ソースはゲスト内の `/usr/share/userland/own/fgrep/`、
  表記は `/usr/share/licenses/fgrep.txt`
- `kod` — バイト列ダンプの自前実装 (`od` の自作版)。
  元ソースはゲスト内の `/usr/share/userland/own/kod/`、
  表記は `/usr/share/licenses/kod.txt`
- `ktime` — コマンドの実時間を測る自前実装。`time` は
  同じ実体を生成時に複製した別名。元ソースはゲスト内の
  `/usr/share/userland/own/ktime/`、表記は
  `/usr/share/licenses/ktime.txt`
- `gzip` / `gunzip` / `zcat` — gzip 形式の圧縮・伸長の自前実装。
  主成果物は libc の核 (`/usr/lib/deflate.c`) で、
  コマンドは副産物として薄い。元ソースはゲスト内の
  `/usr/share/userland/own/gunzip/`、表記は
  `/usr/share/licenses/gunzip.txt`
- `diff` — 2ファイルの差分表示の自前実装。主成果物は
  libc の核 (`/usr/lib/diffseq.c`、Myers の線形空間版) で、
  コマンドは副産物として薄い。元ソースはゲスト内の
  `/usr/share/userland/own/diff/`、表記は
  `/usr/share/licenses/diff.txt`
- `patch` — パッチ適用の自前実装。主成果物は
  libc の核 (`/usr/lib/patchcore.c`、解析と適用の2段) で、
  コマンドは副産物として薄い。元ソースはゲスト内の
  `/usr/share/userland/own/patch/`、表記は
  `/usr/share/licenses/patch.txt`
- `tar` — tar アーカイブの作成・一覧・展開の自前実装。
  主成果物は libc の核 (`/usr/lib/tarcore.c`、tar 形式の
  読み書き) で、コマンドは副産物として薄い。gzip 連携は
  外部プロセスではなく tar 核と gzip 核を直接つなぐ
  BSD 系の形。元ソースはゲスト内の
  `/usr/share/userland/own/tar/`、表記は
  `/usr/share/licenses/tar.txt`
- `dc` — 逆ポーランド式の多倍長電卓の自前実装。
  主成果物は libc の核 (`/usr/lib/bignum.c` の
  多倍長整数と `/usr/lib/decnum.c` の10進小数層) で、
  コマンドは副産物として薄い。数は任意精度の
  10進小数で scale を保持し、演算の scale 規則は
  POSIX bc の Operations に従う。元ソースは
  ゲスト内の `/usr/share/userland/own/dc/`、表記は
  `/usr/share/licenses/dc.txt`
- `bc` — 多倍長電卓の言語の自前実装。dc と同じ
  libc の核 (`/usr/lib/bignum.c` と
  `/usr/lib/decnum.c`) の利用者で、コマンドは
  副産物として薄い。C 風の文法 (関数定義・再帰・
  配列・制御文) と任意精度の10進小数を持ち、
  scale 規則は POSIX bc の Operations に従う。
  `-l` 数学ライブラリ (s/c/a/l/e) は bc 言語で
  書いた `bc.library` が正本で、コマンドは同じ
  本文を埋め込んで読むためファイル無しでも使える。
  正本はゲスト内の `/usr/share/bc.library` にも
  置いてある。元ソースは
  `/usr/share/userland/own/bc/`、表記は
  `/usr/share/licenses/bc.txt`
- `env` / `printenv` — 環境の表示と、環境を変えた
  コマンド起動の自前実装。主成果物は libc の
  environ 一族 (`/usr/lib/env.c`) で、コマンドは
  副産物として薄い。元ソースはゲスト内の
  `/usr/share/userland/own/env/`、表記は
  `/usr/share/licenses/env.txt`
- 名前の約束: 素の名前 (`od` 等) は本物の移植、k で
  始まる名前 (`kod` / `ktime`) は自作の別実装、ni で
  始まる名前 (`nils` / `nicat` / `niecho` / `nikill` /
  `nirm` / `nimkdir` / `nirmdir`) は
  Nish 組み込み。`time` は例外で ktime の別名。
  `gzip` / `gunzip` / `zcat` と `diff` と `patch` と `tar` と `dc` と `bc` と
  `env` / `printenv` も例外で、形式・言語・インターフェース互換で
  相互運用できる自作として素の名前を使う
- [tako](https://github.com/hrkt/tako) と Microsoft BASIC
  — tako は自作 6502 エミュレータ (IwaC でビルド)、
  BASIC は mist64/msbasic に KosabaOS 用ターゲットを足して
  cc65 で組み立てたもの。起動は
  `tako /usr/share/tako/basic.bin`。MEMORY SIZE? と
  TERMINAL WIDTH? はそのまま Enter、キーワードと変数名は
  大文字、INPUT の区切りはセミコロン、終了は ESC で
  Nish へ戻る。ビルド時に公開リポジトリから固定コミットを
  取得する (`tools/build/build-tako-materials.sh`)。
  出所と版はゲスト内の `/usr/share/doc/tako/NOTICE.md`、
  ライセンス表記の全文は `/usr/share/licenses/tako.txt`
  に置いてある

ありがとうございます。

バージョン番号はリポジトリ直下の VERSION が正本。
git ハッシュとビルド番号は `.git` をビルドコンテキストに
入れないため `--build-arg KERNEL_VERSION=...` と
`--build-arg KOSABA_BUILD_NUMBER=...` で渡す
(省略すると `unknown` 表示になる)。

## 未実施・今後の判断

- GHCR への公開はまだしていない。公開すれば
  `docker run --rm -it ghcr.io/hrkt/kosabaos` の一行で
  動く形になる
- 画面 (仮想ディスプレイを QEMU の表示へ寄せるか、
  VNC を付けるか) と音は範囲外
- ボリュームの形は `/data/sd.img` 一本。ホストの
  ディレクトリを直接 `/mnt/sd` に見せる形 (virtio-9p 等)
  は、ゲスト側ドライバが無いので今はできない

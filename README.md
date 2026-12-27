# KosabaOS

<img src="assets/logo.svg" alt="KosabaOS ロゴ" width="160">

ロゴは直線の K の開いた所に縞模様の抽象サバが入る形で、
正本は [`assets/logo.svg`](assets/logo.svg)、単色版は
[`assets/logo-mono.svg`](assets/logo-mono.svg)。

特定のチップに縛られない自作 OS。最初のターゲットは riscv64 で、
arm64 も対応中 (QEMU virt とブラウザデモで動作し、
実機 Chromebook krane は準備中)。将来 x86_64 にも
広げられるよう、アーキテクチャ依存のコードは
`arch/<arch>/` に閉じ込め、共通コードはその外に置く。

関連リポジトリ: この OS の上で動かす自作コンパイラ IwaC
(https://github.com/hrkt/IwaC) と対で開発している。
clone は KosabaOS と IwaC をセットで実施するのが前提で、
「OS のシェルからコンパイラで Hello World」のデモは
両方を組み合わせて確認している。OS 側の ABI を定義して
ABI 向けバイナリをツールとして OS 側に置く話は別途検討中。

## バージョン

番号の正本はリポジトリ直下の `VERSION` ファイル (現在
`0.4.0`)。起動表示と `uname` は
`KosabaOS 0.4.0+build.<N> (<git の短いハッシュ>)` の形で、
番号が人の呼び名、ビルド番号 N (`git rev-list --count
HEAD`、コミット総数) が自動で上がる通し番号、ハッシュが
正確な出所になる。rootfs の `VERSION.TXT` にも同じ番号と
ビルド番号が入る。マイナーバージョンは大きな機能が
付いたら上げ (0.4.0 のように)、小さい追加や修正では
末尾 (0.4.1 のように) を上げるかビルド番号に任せる。
変更の記録は [`CHANGELOG.md`](CHANGELOG.md) に残す。
OS (カーネル＋自作ユーザーランド)、単独で進化するもの
(karei / nami)、kfs 形式、外部由来の分類と上げる基準は
[`doc/versioning.md`](doc/versioning.md) に置く。

自作の設計・実装は公開仕様を基準にし、既存実装の
ソースは参照しないクリーンルームで進める。参照先と
節、仕様から導いたテストケースの書き方、意図的な
移植 (OpenBSD ユーティリティ等) と外部由来の例外は
[`doc/clean-room.md`](doc/clean-room.md) に置く。

二つのエージェント (Muse と Gemini) がこの
リポジトリを触るための引き継ぎ連絡は
[`doc/handoff/README.md`](doc/handoff/README.md)
の手順で置く。作業開始前に未完了の引き継ぎを
確認すること。

## ブラウザで試す

KosabaOS virt 版を Wasm 化したエミュレータの上で
無改造で動かすデモを公開している。入口ページから
RISC-V 版と Arm64 版へ辿れる:

- 入口: https://hrkt.github.io/KosabaOS/
- RISC-V 版: https://hrkt.github.io/KosabaOS/riscv64/
- Arm64 版: https://hrkt.github.io/KosabaOS/arm64/

シェル (Nish) がブラウザの中で動き、ターミナルの横に
LCD の絵も出る。`ls`、`man wm`、`paint`、`uux wiki 富士山`、
打ち間違えて `sl` (大文字 `LS` でも)
などがそのまま試せる。手元で生成して試す手順と仕組みは
[`web-demo/README.md`](web-demo/README.md) にある。

## Docker で試す

QEMU virt の上で KosabaOS を起動し、シリアルコンソールで
Nish のプロンプトに直行する Docker 版もある。Web デモと
違い QEMU なので実時間で動き、`/mnt/sd` の FAT イメージを
ボリュームに置けば書き込んだファイルが次回起動にも残る
(音と画面は当面なし)。リポジトリ直下で:

```sh
docker build -f docker/Dockerfile \
  --build-arg KERNEL_VERSION=$(git rev-parse --short=7 HEAD) \
  --build-arg KOSABA_BUILD_NUMBER=$(git rev-list --count HEAD) \
  -t kosabaos .
docker run --rm -it kosabaos
```

終了は Ctrl-A x。永続化やディスク無し起動などの詳しい
手順は [`docker/README.md`](docker/README.md) にある。

## 現状: RISC-V64 の最小カーネル

- 起動: QEMU virt + デフォルト BIOS (OpenSBI) の下で S-mode に入る
- 構成: `kernel/boards/virt/start.S` がスタックと .bss の準備をして
  C の `kmain` (`kernel.c`) を呼ぶ。UART ドライバ (`uart.c`) 越しに
  1 行出した後は echo を続け、トラップ処理 (`trap.S` / `trap.c`) が
  タイマ割り込みで 1 秒ごとに `tick N` を割り込ませる。
  ページング (`vm.c`) は Sv39 の恒等マッピングで有効になっており、
  echo 中に `x` キーを押すとページフォルトのデモが動く。
  `u` キーを押すとユーザープログラム (`uprog.c`) をユーザーモードで
  実行する: 挨拶と echo はシステムコール経由 (仕様は
  `doc/syscalls.md`)、`q` でカーネルに帰る。
  `m` キーを押すとマルチタスクのデモ (`proc.c`): 2 つのタスクが
  協調的 (ABAB…) → プリエンプティブ (塊で交互) に文字を出す。
  `l` キーで RAM ファイルシステム (`fs.c`) のファイル一覧が出る。
  ユーザープログラムは `uprog.elf` というファイルとして
  ファイルシステムから名前で引かれて実行される。
  `s` キーでユーザー空間のシェル (`shell.c`) が起動する:
  `ls` / `cat <名前>` / `write <名前> <本文>` / `run <名前>` /
  `exit` が使え、
  `run uprog.elf` のようにシェルからプログラムを実行して
  シェルに戻ってこられる (システムコール v1、`doc/syscalls.md`)
- 実行: `./build.sh` または `./build.sh riscv64`
  （ビルドして QEMU で5秒だけ起動）
- 確認済み出力: `hello from KosabaOS (S-mode)` の後に echo が続く
- 置き場所: カーネルは `kernel/common/` (共通コード)、
  `kernel/arch/riscv64/` (trap、vm、switch、embed 等)、
  `kernel/boards/` (virt / k210 のボード層)。OS ユーザーランドは
  `userland/system/` (Nish、getty、man 等)、アプリは
  `userland/apps/` と `userland/karei/`・`userland/nami/`、
  テスト用プログラムは `tests/guest/`、テスト駆動は `tests/host/`、
  ビルドとイメージ生成の道具は `tools/`、man ページは `share/man/`。
  成果物は `build/riscv64/` に出る。整理の経緯は
  `doc/directory-layout-design.md`
- ドキュメント: `doc/roadmap-multitasking.md` (計画と決定事項)、
  `doc/steps-1-3.html` (初心者向けまとめ)、`doc/syscalls.md`
  (システムコール仕様)
- 先の計画: `doc/roadmap-multitasking.md`（メモリ保護付き
  マルチタスクへの計画案）

はまった点（再現するときの注意）:
- `la` はデフォルトで GOT 経由になり、裸のバイナリでは動かない。PC相対の
  `auipc + addi (%pcrel_hi/lo)` で書いてある
- `.note.gnu.build-id` が先頭に入ると `_start` が 0x80200000 からずれ、
  OpenSBI のジャンプ先がコードにならない。`--build-id=none` で回避
- ELF を `-kernel` で渡すと OpenSBI の Next Address がずれる場合があったため、
  `objcopy -O binary` した `kernel.bin` を渡している
- C のコードは `-mcmodel=medany` でビルドする。デフォルトのコードモデル
  では 0x80200000 のような住所を扱えない

## 必要なツール（自分でインストールする）

自動セットアップはしない。ビルドと実行には以下が要るので、
使う人が自分で入れる（Ubuntu 24.04、確認済み: QEMU 8.2.2 /
gcc 13.3.0）。

```sh
sudo apt-get update
sudo apt-get install -y qemu-system-misc gcc-riscv64-linux-gnu
qemu-system-riscv64 --version
riscv64-linux-gnu-gcc --version
```

詳しい揃え方は、ひとつ上のトップ README (`../README.md`) に書いてある。

## 置き場所のルール

- このディレクトリ (`os/`) が自作物の Git リポジトリ。入れるのは
  自分で書いたソースだけ。ビルド生成物 (`*.elf`, `*.bin`, `run.log`) は
  `.gitignore` で除外済み。
- QEMU やクロスコンパイラなどのツールはリポジトリの外の `../tools/` に
  置く。コミットはしないが、ダウンロードしたものがローカルに
  溜まっていってよい。
- xv6 など他の人のコードは `../reference/` に置き、参照だけする。
  ここへ丸ごと取り込まない。コミットはしないが、こちらも
  ローカルに溜まっていってよい。

## 同梱ツールと謝辞

使わせていただいているものと、同梱しているものを、
何の目的で使っているかの区分ごとに挙げる。起動時の
Nish の挨拶にも同梱ツールの案内が短く出る。

### デモの土台として使っているもの

- [riscv-rust](https://github.com/takahirox/riscv-rust) (MIT)
  — Web デモの RISC-V エミュレータ
- [waarm64](https://github.com/gbl08ma/waarm64) (MIT)
  — Web デモ Arm64 版のエミュレータ
- [OpenSBI](https://github.com/riscv-software-src/opensbi)
  (BSD-2-Clause) — ブートファームウェア
- [xterm.js](https://github.com/xtermjs/xterm.js) (MIT)
  — Web デモのターミナル表示

ライセンス文は `web-demo/LICENSES/` と
`web-demo/arm64/LICENSES/` にある。

### ユーザーランドとして入っているもの

Web デモと Docker 版の rootfs には、KosabaOS 本体のほかに
次のツールが同梱される。

- [IwaC](https://github.com/hrkt/IwaC) — 自作 C コンパイラ。
  ゲスト上で `iwac` として動き、libc (ヘッダは
  `/usr/include/`、ソースは `/usr/lib/`) と合わせて
  KosabaOS 上でコンパイルできる。取得と版の固定は
  `tools/build/build-iwac-materials.sh`、出所と版は
  ゲスト内の `/usr/share/doc/iwac/NOTICE.md` に記録される
- OpenBSD ユーティリティの移植 `wc` / `cat` / `head` / `tail` / `ls` / `echo` / `tee` /
  `tr` / `cut` / `uniq` / `true` / `false` / `od` / `kill` /
  `cp` / `mv` / `rm` / `mkdir` / `rmdir`
  — IwaC + libc へ移植したもの。元ソースはゲスト内の
  `/usr/share/userland/ports/`、ライセンス文の写しは
  `/usr/share/licenses/` 配下に置いてある
  (`true` / `false` は public domain)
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
  Nish へ戻る。取得と版の固定は
  `tools/build/build-tako-materials.sh`、出所と版は
  ゲスト内の `/usr/share/doc/tako/NOTICE.md`、ライセンス
  表記の全文 (mist64/msbasic の 2-clause BSD と
  Microsoft BASIC-M6502 の MIT) は
  `/usr/share/licenses/tako.txt` に置いてある

ありがとうございます。

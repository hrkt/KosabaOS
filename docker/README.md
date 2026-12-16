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
rootfs.img が SD 役を兼ねる (`/usr` と man ページは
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

素材依存プログラム (fnv、ikesu、nami、karei 等、
リポジトリ外の成果物が要るもの) は入らない。
web-demo の Actions 版と同じ割り切りで、`ls /usr/bin`
の顔ぶれは素材のある手元ビルドより小さい。

バージョン番号はリポジトリ直下の VERSION が正本。
git ハッシュは `.git` をビルドコンテキストに入れない
ため `--build-arg KERNEL_VERSION=...` で渡す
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

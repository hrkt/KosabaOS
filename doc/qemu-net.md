# QEMU をネットワーク越しに使う (qemu-net)

virt 版の KosabaOS を QEMU で常駐起動し、シリアル
コンソールを TCP ポートに出すためのメモ。実機のシ
リアルにつないでいるのと同じ状態を、クラウド上の
マシンや手元の環境で作る。道具は
`arch/riscv64/qemu-net.sh`。

```
  ssh / TeraTerm / スマホ
        │  TCP (raw のバイト列)
        ▼
  QEMU のシリアルポート ── KosabaOS (virt) の UART
                             getty → Nish
```

つないだ先では普通の Nish が返ってくる。切っても
OS は動き続けていて、つなぎ直せば続きから触れる
(実機のシリアルケーブルを抜き差しするのと同じ)。

## 前提

- qemu-system-riscv64 (8.2 系で確認)
- attach に python3 (socat は不要)
- 外のマシンからつなぐ場合は、そのマシンへ届く
  ネットワーク (このプロジェクトでは Tailscale)

## 使い方

リポジトリの `arch/riscv64` で:

```
./qemu-net.sh start    # 起動。kernel.bin が無ければ
                       # BOARD=virt でビルドしてから
./qemu-net.sh status   # 状態と接続先
./qemu-net.sh attach   # この端末をコンソールへ
                       # (離脱は Ctrl-])
./qemu-net.sh stop     # 停止
```

環境変数で調整できる:

| 変数 | 既定 | 意味 |
|---|---|---|
| QEMU | tools、~/tools、PATH の順に探す | QEMU の場所 |
| KERNEL | スクリプトと同じ場所の kernel.bin | 起動するカーネル |
| KOSABA_PORT | 4321 | 待ち受けポート |
| KOSABA_BIND | tailscale の IPv4、無ければ 127.0.0.1 | 待ち受けアドレス |
| KOSABA_STATE | ~/.kosaba-qemu | pidfile とシリアルログの置き場 |
| KOSABA_TELNET | 0 | 1 で telnet モード (既定は raw) |
| KOSABA_SD | $KOSABA_STATE/sd.img | /sd として見せるイメージファイル (virtio-blk)。none で無効 |

シリアルの流れは `$KOSABA_STATE/serial.log` にも
残る (接続していない間の出力も含む)。

## つなぎ方

- **同じマシンに入って**: ssh で入って
  `./qemu-net.sh attach`。これが一番簡単。
- **ThinkPad の TeraTerm から**: 接続先ホストに
  マシンの Tailscale 名 (または 100.x のアドレス)、
  ポートに KOSABA_PORT を指定し、サービスは
  Telnet ではなく「その他 (raw)」を選ぶ。シリアル
  のバイト列がそのまま流れる。
- **iPhone から**: Tailscale で tailnet に入り、
  SSH アプリから attach するか、TCP ターミナル
  系アプリでポートへ直結する。Nish はテキストだけ
  なので小さい画面でも触れる。

## 注意

- **virt の制限**: 音・LCD / OLED は無いので、
  実機でしか確かめられないことは実機の仕事の
  まま。/sd は virtio-blk 経由でホスト側のイメー
  ジファイルがそのまま見える (既定は
  $KOSABA_STATE/sd.img、無ければ空の FAT イメー
  ジを作る)。ファイルの出し入れはホスト側で
  でき、書いた内容は再起動しても残る。/sd を
  使わないとき (KOSABA_SD=none) は、カーネル
  内蔵の RAM イメージが /sd になる。
- **認証は無い**: つながれば Nish が触れる。既定
  では Tailscale のアドレスか localhost にだけ
  bind するので、その外へは出ない。0.0.0.0 を
  指定するときは、その意味を分かっている場合
  だけにすること。
- **状態は揮発する**: QEMU を止めればゲストも
  終わり、RAM FS の中身も消える (元々揮発性)。
- **接続は 1 つずつ**: シリアルが 1 本しかないの
  と同じで、attach は同時に 1 接続だけ。
- コンソールへの tick 表示は 2026-12-05 に引退
  したので、放置しても行が流れることはない。

## 仕組みのメモ

QEMU の `-chardev socket` を `server=on, wait=off`
で使い、`-serial chardev:` でゲストの UART に接
ぐ。wait=off なので、誰もつないでいなくてもゲス
トは起動し、出力は捨てられる (logfile には残る)。
`-daemonize` と `-pidfile` で常駐化し、スクリプ
トはその pidfile だけを見て start / stop / status
を回す。

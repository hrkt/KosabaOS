# ディレクトリ整理 設計メモ

状態: 実施済み (2026-12-20)。段1〜5を実装し、
段6 (別リポジトリ化) は行っていない。棚卸しの前提は
origin/main `fbc2a94`
(圧縮・伸長段1、gzip 同梱) で、追跡ファイルは
268 件である。

発端は、IwaC 側で `userland/own`・`userland/ports`・
`examples` の分離を行ったのと同様に、KosabaOS 側も
整理できるのではないか、という話である。分けたい軸は
次の三つを中心に置く。

- カーネルそのもの
- カーネルを作るためのテスト・生成・検査の道具
- リポジトリにはあるが OS そのものではなく、
  それぞれのアプリであるもの

結論を先に置く。現状はトップレベルこそ
`arch/`・`doc/`・`web-demo/`・`docker/`・`assets/`
に分かれているが、`arch/riscv64/` の中に 181 件が
集まり、カーネル、OS ユーザーランド、アプリ、
テスト用プログラム、ホスト側ツールがほぼフラットに
混ざっている。整理するなら、役割で分ける軸を
第一にし、その中で共通コードとアーキ・ボード依存を
分ける二段構えがよい。ただし一気に動かさず、
壊れにくいホスト側ツールとテストから段階的に移す。

## 現状の棚卸し

トップレベルの内訳は次のとおり。

| 置き場所 | 件数 | 中身 |
|---|---:|---|
| `arch/` | 181 | riscv64 が 179 件、arm64 / x86_64 は README 各1件 |
| `doc/` | 56 | 設計メモ、仕様、学習用 HTML |
| `web-demo/` | 12 | デモページ、ビルド、外部由来の xterm.js 等 |
| `assets/` | 9 | ロゴ SVG と生成 PNG、生成スクリプト |
| `docker/` | 3 | Dockerfile、README、entrypoint |
| 直下 | 7 | README、CHANGELOG、VERSION、build.sh、設定類 |

`arch/riscv64/` の 179 件のうち、サブディレクトリに
入っているのは `boards/` (k210 20件、virt 11件)、
`man/` 12件、`karei/` 7件、`nami/` 10件、
`fnv/` 2件、`recv/` 2件だけである。残りは直下に
並び、ファイル名だけでは役割が分からないものも多い。
例えば `saver.c` はカーネル側の検出で
`saverprog.c` がユーザープログラム、`uptime.c` と
`perf.c` は `/usr/bin` に入るが実体は検証用、
`copy.c` は実機確認のために用意した小さな道具である。

### 分類の軸と集計

全 268 件を次の 7 分類に割り当てた。ファイル単位の
一覧は末尾の付録に置く。分類は「いま何の役割か」で
決め、将来の置き場所とは分けて数えた。

| 分類 | 件数 | 判定の目安 |
|---|---:|---|
| カーネル本体 | 82 | カーネルイメージに組み込まれるコード、ボード層、埋め込みの仕組み |
| OS ユーザーランド | 16 | 起動・常駐・シェル・man 等、OS の顔になる自作プログラムとその man |
| アプリ | 19 | OS でなくても成立する個別のプログラム。独自バージョンの karei / smfplay / nami を含む |
| テスト用プログラム | 27 | ゲストで走らせて確認するためのもの。異常系と検証用を含む |
| ホスト側ツール | 29 | ビルド、イメージ生成、素材取得、検査、テスト駆動。作るために使うもの |
| 配布・見せ方 | 75 | doc、README、CHANGELOG、VERSION、assets の正本、docker、web-demo の自作部分 |
| 外部由来・生成物 | 20 | xterm.js、ライセンス文、パッチ、生成テーブル、生成 PNG 等 |

読み取れることは三つある。

1. カーネル本体 82 件のうち 30 件は `boards/` で、
   残り 52 件が `arch/riscv64/` 直下に並ぶ。
   共通にできそうなもの (fs、vfs、fat、kfs、elf、
   proc の一部等) と RISC-V 固有のもの
   (trap、switch、user.S、vm の下側等) が
   同じ場所にある。
2. アプリ 19 件のうち、すでにディレクトリを持つのは
   karei / nami / fnv / recv の中身だけである。
   paint、ed、uux、top、wm 等は直下の単一ファイルで、
   カーネルやテストと見分けが付かない。
3. テスト用プログラム 27 件とホスト側ツール 29 件を
   合わせると 56 件で、全体の約 2 割である。
   「作るもの」と「作るために使うもの」を分ける
   既存の約束から見ても、ここが一番混ざっている。

### 要判断のもの

ソース冒頭、build.sh、rootfs-manifest での使われ方を
見ても境界が割れるものを残す。付録の集計では
括弧内の分類に入れた。

| 対象 | 割れる理由 |
|---|---|
| `clock.c`、`saverprog.c` (OS ユーザーランド) | 常駐・起動系だが、表示そのものはアプリに近い。userland-design の決定で OS の仕事を痩せさせた結果の置き場所 |
| `top.c`、`vol.c`、`wm.c`、`oled.c` (アプリ) | OS の状態を見る・操作する道具で、システムユーティリティとも言える |
| `ed.c`、`ima.c`、`uux.c`、`paint.c` (アプリ) | 明らかにアプリだが、デモや VT の客として OS 側の検証も兼ねる |
| `copy.c` (アプリ) | 実機確認のために作った道具。普段使いのコマンドにするか、テスト側へ寄せるか |
| `fnv/`、`recv/` (アプリ) | IwaC 製の小さいコマンド。OS ユーザーランドか、独立したアプリか。recv は Hatoba と対になる |
| `uprog.c` (テスト) | 最初のユーザープログラムで、歴史的には OS の一部。いまは `/usr/sbin/uprog` に入る |
| `uptime.c`、`perf.c`、`ptr.c` (テスト) | 検証用だが `/usr/bin` に入り、普段使いにもなる。perf はベンチの物差しでもある |
| `screen.c` / `screen.h` (OS ユーザーランド) | vtcon と oledcon が共有する画面層。ユーザーランド共通部品の置き場所が要る |
| `man/` の各ページ | 対象ごとに所有者が違う。kfs はカーネル、iwac / tako は外部由来、paint / fnv / wm はアプリ側 |
| `rootfs-manifest.txt` (ホスト側ツール) | 生成の入力だが、配置の正本でもある。ツール側か、配布の定義側か |
| `instructions.md` (配布・見せ方) | 命令早見表。doc 側か、arch 側に置く学習資料か |
| `assets/` の PNG (外部由来・生成物) | SVG が正本で PNG は生成物だが、配布物としてコミットしている |
| `nami/` の表ファイル (外部由来・生成物) | 生成テーブルだが、生成手順と一緒にアプリ側へ置く方が自然にも見える |

要判断は上表の 13 項目、ファイル数では 47 件
である。分類案を決めるときに、ここへ答えを
書き足していく。

## 分類案のディレクトリ構成

役割を第一の軸にし、アーキ・ボード依存は
カーネルの中で分ける案を本命に置く。

```text
kernel/
  common/          共通コード (fs, vfs, fat, kfs, elf,
                   proc の共通部, klog, saver 検出 等)
  arch/riscv64/    trap, switch, user.S, vm の下側,
                   instructions.md
  arch/arm64/      将来の置き場 (現 README)
  arch/x86_64/     将来の置き場 (現 README)
  boards/k210/     ボード層
  boards/virt/     ボード層
  include/         syscall 番号等、カーネルと
                   ユーザーランドで共有する定義
userland/
  system/          getty, vtcon, oledcon, nish, man,
                   clock, saver, uname, screen 共有部
  apps/            paint, ed, uux, top, vol, wm, oled,
                   ima, copy, fnv, recv
  karei/           karei, smfplay (独自バージョン)
  nami/            nami (独自バージョン)
tests/
  guest/           ゲストで走るテスト用プログラム
  host/            test.sh, test-*.py, 検査スクリプト
tools/
  build/           build.sh の実体、素材ビルド
  image/           make_rootfs, make_kfs, make_sd_image,
                   rootfs-manifest, check_sd_image
share/man/         対象の所有者ごとに分けるか、
                   各プログラムの隣に置く
doc/ assets/ docker/ web-demo/   現状維持
```

IwaC 側と揃える点は、名前の約束である。
IwaC では自作が `userland/own`、移植が
`userland/ports`、hello 系が `examples` に分かれる。
KosabaOS 側の自作ユーザーランドは全部 own なので、
`userland/system` と `userland/apps` のように
役割で割る方が合う。外部由来 (IwaC 素材、tako) は
いまもリポジトリに入れず素材として取得する形で、
この整理でも変えない。テスト用プログラムは
IwaC の examples とは違い「確認のためのもの」なので、
`tests/guest` として分ける。

共通コードとアーキ依存の切り分けは
`doc/porting.md` の基準に合わせる。共通コードは
`arch/` の外、ボード差分はボード層、CPU 差分は
アーキ層、という現行の約束を、役割優先の構成では
`kernel/common`・`kernel/arch/<arch>`・
`kernel/boards/<board>` と読み替える。
ただし現行コードの多くは、共通にできそうでも
RISC-V 前提のまま書かれている。移動と同時に
共通化までやろうとすると作業が膨らむので、
まずは「将来共通にしたいもの」を `kernel/common`
へ置き、前提が残る箇所はコメントで明示する、
という porting.md の線引きどおりでよい。

### 別リポジトリへ出す候補

- karei: 「落ち着いたら別リポジトリに分け、
  Windows の VST にもしたい」という既存方針がある。
  smfplay と音楽素材の生成道具も一緒に動く。
  出す場合は、OS 側は素材として取得する形
  (tako や IwaC 素材と同じ流儀) に寄せる。
- nami: 独自 MP3 デコーダを核に育てるプレーヤーで、
  別リポジトリ化の候補になる。ただし実時間再生の
  検証が OS 側のオーディオ基盤と密に結び付いて
  いる間は、同居の方が反復が速い。
- fnv / recv: 小さいので、出す理由は薄い。
  recv は Hatoba と対になるため、出すなら
  Hatoba 側との関係を先に決める。
- paint / ed / uux 等の単一ファイルアプリ:
  リポジトリ内に `userland/apps/` として置く。
  個別に育ったら、その時点で切り出す。

別リポジトリ化はディレクトリ整理とは別の判断で、
整理の段取りには含めない。置き場所を先に
`userland/karei/` のように独立させておくと、
切り出すときの移動が小さくなる。

## バージョン管理方針との対応

`doc/versioning.md` の分類と、このメモの分類は
ほぼ対応する。

| versioning.md | このメモ | 番号 |
|---|---|---|
| OS (カーネル＋自作ユーザーランド) | カーネル本体、OS ユーザーランド、アプリの一部 | `VERSION` とビルド番号 |
| 単独で進化するもの | アプリのうち karei / smfplay / nami | 各自の `<名前>_VERSION` |
| kfs 形式 | カーネル本体のうち kfs と生成道具 | 形式バージョン |
| 外部由来 | 外部由来・生成物の一部、素材として取得する IwaC / tako | ピン留め |
| 番号を持たない | テスト、ホスト側ツール、配布・見せ方 | リポジトリに追随 |
| 配布の形 | `web-demo/`、`docker/` | OS バージョンで表す |

ずれるのはアプリの扱いである。versioning.md では
paint や ed も OS バージョンに含める自作
ユーザーランドだが、このメモでは「OS そのものでは
ないもの」として分けた。置き場所を分けても
番号の付け方は変えず、単独進化の対象を増やす
ときは versioning.md に理由を書いてから、という
既存の約束どおりにする。逆に、置き場所の分類が
決まれば versioning.md の該当例も新しいパスで
書き直す必要がある。

## 移行の段取り案

一気に動かさず、壊れたときの切り分けがしやすい
順に分ける。各段は branch で行い、検証が通ったら
main へマージする既存の運用どおりとする。

| 段 | 動かすもの | 主に壊れうる所 |
|---|---|---|
| 0 | このメモと分類の決定、リンクの棚卸し | なし (ドキュメントのみ) |
| 1 | ホスト側ツール (`tools/`、`tests/host/`) | build.sh からの呼び出し、test.sh の相対パス、CI・Pages ワークフロー |
| 2 | テスト用プログラム (`tests/guest/`) | build.sh のコンパイル行、embed.S、fs.c の埋め込み表、rootfs-manifest の成果物名 |
| 3 | アプリ (`userland/apps/`、karei / nami の独立) | 素材ビルドの出力先、build.sh の取り込み、rootfs-manifest、man の配置 |
| 4 | OS ユーザーランド (`userland/system/`、man) | 埋め込み表、起動順序 (getty 等)、screen 共有部の参照 |
| 5 | カーネル (`kernel/common`・`arch`・`boards`) | インクルードパス、リンカスクリプト、ボード別ビルド、Docker・web-demo の素材取得 |
| 6 | 別リポジトリ化 (karei 等、判断が付いたら) | 素材取得のピン留め、ライセンス文、案内文 |

各段の検証は、少なくとも次を行う。

- virt と K210 の両ボードでビルドが通ること
  (K210 はビルドのみでよい。実機確認は別)
- test.sh の関係シナリオを部分実行し、段の
  区切りでは全実行すること。出力は最後まで読む
- rootfs イメージが生成でき、`/usr/bin` 等の
  配置が段の前後で変わらないこと
  (配置の正本は rootfs-manifest のまま)
- web-demo と docker のビルドが通ること。
  Pages デプロイ後は公開ページで起動を確認する
- ドキュメント内の旧パス参照を grep で数え、
  残すものと直すものを分けること

パス参照が散らばっている場所は、build.sh
(コンパイル行と素材取り込み)、embed.S と fs.c
(埋め込み表)、rootfs-manifest.txt と make_rootfs.py
(成果物の置き場所)、test.sh と test-*.py
(シナリオと素材パス)、web-demo/build-demo.sh と
docker/Dockerfile (カーネルと rootfs の取得)、
`.github/workflows/pages.yml` である。段ごとに
この一覧を grep し直すのが安全である。

## リンク切れと貼り直し

パスを動かすと、過去に張ったリンクが切れる。
規模感を数えておく。

- リポジトリ内: README と doc・docker・web-demo・
  man の中で `arch/riscv64/` への言及は 55 箇所、
  24 ファイルに散らばる。GitHub の blob / tree 形式の
  リンクはリポジトリ内には無い。
- Qiita アドベント記事: ローカルの原稿で数えると、
  公開済みの 1〜20 日目のうち KosabaOS のソースへ
  リンクがあるのは 13 記事で、リンクは延べ 94 箇所
  (記事内の重複を除くと 83 件)。21〜25 日目の
  下書きにも延べ 59 箇所ある。原稿と公開記事は
  本人の手直しでずれることがあるため、これは
  規模の目安である。

方針は、移動先が決まったら過去記事のリンクを
貼り直す、とする。13 記事・延べ 94 箇所なら、
段の区切りでまとめて直す作業として現実的である。

貼り直し先には二つの選択肢がある。

1. 移動先の新パス (main の最新) へ貼り直す。
   読者はいまのコードへ辿り着けるが、記事の説明と
   コードがその後ずれていく。
2. 記事が書かれた時点のコミットの permalink
   (特定コミットの特定の版) へ貼り直す。
   記事の説明対象は当時の版で固定され、
   ディレクトリ移動にもその後の変更にも強い。

今後リンクを張るときも同じ考え方で使い分ける。

- 記事や設計メモで「この時点のこのコード」を
  説明するリンクは、ブランチ名ではなく
  特定コミットの permalink にする。
- 案内用に最新を見せたいリンク (README の
  入口、デモページからのリポジトリ案内等) は
  main の最新を指す。
- permalink は古い版を指し続けるので、
  「いまの姿」を示したい場所に使うと古い情報へ
  誘導してしまう。使い分けをリンクの側で決める。

リポジトリ内の doc のパス言及 55 箇所は、
移動の段ごとに grep して直す。歴史を述べる
記述 (「当時は arch/riscv64/ にあった」等) は
直さず残す。

## 決めること

1. 分類の境界: 要判断 13 項目の答え。特に
   OS ユーザーランドとアプリの線 (top、vol、wm、
   oled、fnv、recv)、検証用だが `/usr/bin` に
   入るもの (uptime、perf、ptr) の置き場所。
2. 構成の形: 役割優先 (`kernel/`・`userland/`・
   `tests/`・`tools/`) でよいか。man ページを
   `share/man/` に集めるか、各プログラムの隣に
   置くか。共有定義 (`kernel/include/`) の範囲。
3. 共通コードの扱い: `kernel/common` へ置く基準。
   移動と共通化を分けるか、段5でどこまでやるか。
4. 別リポジトリ化の範囲: karei をいつ出すか。
   nami、fnv、recv はどうするか。出す場合の
   素材取得の形。
5. 移行の段の切り方: 上の段1〜5 の順序と粒度。
   どの段までを一つの branch にするか。
6. リンクの扱い: 過去記事の貼り直し先を
   新パスにするか当時の permalink にするか。
   今後のリンクの使い分けを運用として決めるか。
7. versioning.md の書き直し: 分類が決まったら
   該当例のパスとアプリの扱いを合わせる。

## 実施記録 (2026-12-20)

段1〜5を 1 つの branch で段ごとに commit を分けて
実施した。ゲスト側の配置 (/bin・/usr/bin・/usr/share 等)
と振る舞いは変えていない。ビルド成果物の置き場所は
`build/riscv64/` に寄せた (従来は `arch/riscv64/` 直下)。
rootfs の中身 (kfs の一覧) は整理前後で一致を確認した。

要判断 13 項目の決め方は次のとおり。

- clock / saverprog: 常駐・起動系として
  `userland/system/`。
- top / vol / wm / oled: システムユーティリティ寄りだが
  個別の道具として `userland/apps/`。
- ed / ima / uux / paint / copy: アプリとして
  `userland/apps/`。copy は実機確認用だが普段使いの
  コマンドとして残す。
- fnv / recv: 小さい自作コマンドとして
  `userland/apps/fnv/`・`userland/apps/recv/`。
  別リポジトリ化はしない。
- uprog / uptime / perf / ptr: 検証用として
  `tests/guest/`。ただしゲスト内の配置 (/usr/sbin/uprog、
  /usr/bin/uptime 等) は従来どおり。
- screen 共有部: `userland/system/screen.c`・`screen.h`
  として vtcon / oledcon が共有する形を維持。
- man ページ: 所有者ごとに分けず `share/man/` に集める。
  ゲスト内の /usr/share/man/ と姿が対応する。
- rootfs-manifest: 配置の正本として
  `tools/image/rootfs-manifest.txt`。成果物欄は
  `build/riscv64/` からの相対で書く。
- instructions.md: `kernel/arch/riscv64/` に置く。
- assets の PNG: 生成物だが配布物として現状維持。
- nami の生成表: 生成手順と一緒に `userland/nami/`。

共有定義の `kernel/include/` は、現時点で共有ヘッダが
無いため作らなかった。syscall 番号の共有ヘッダを作る
ときに置き場所として使う。

Qiita 記事のリンク貼り直しはこの整理の範囲外で、
アドベントカレンダー側で扱う。貼り直しに使えるよう、
移動前後のパスの対応表を末尾の付録に置く。

## 付録: ファイル単位の分類一覧

前提コミット `fbc2a94` の追跡ファイル 268 件を
分類ごとに並べる。要判断のものは集計上の分類に
入れてある。

### カーネル本体 (82 件)

```text
arch/riscv64/audio.h
arch/riscv64/blkdev.h
arch/riscv64/boards/k210/blkdev.c
arch/riscv64/boards/k210/board.h
arch/riscv64/boards/k210/i2c.c
arch/riscv64/boards/k210/i2s.c
arch/riscv64/boards/k210/kernel.ld
arch/riscv64/boards/k210/lcd.c
arch/riscv64/boards/k210/lcd.h
arch/riscv64/boards/k210/mshim.S
arch/riscv64/boards/k210/mshim.c
arch/riscv64/boards/k210/rtc.c
arch/riscv64/boards/k210/sd.c
arch/riscv64/boards/k210/sd.h
arch/riscv64/boards/k210/sd_hw.c
arch/riscv64/boards/k210/sd_hw.h
arch/riscv64/boards/k210/smp.c
arch/riscv64/boards/k210/start.S
arch/riscv64/boards/k210/uart.c
arch/riscv64/boards/k210/vmhook.c
arch/riscv64/boards/k210/wdt.c
arch/riscv64/boards/virt/board.h
arch/riscv64/boards/virt/i2c.c
arch/riscv64/boards/virt/kernel.ld
arch/riscv64/boards/virt/ramdisk.c
arch/riscv64/boards/virt/rtc.c
arch/riscv64/boards/virt/smp.c
arch/riscv64/boards/virt/start.S
arch/riscv64/boards/virt/traplog.c
arch/riscv64/boards/virt/uart.c
arch/riscv64/boards/virt/virtio_blk.c
arch/riscv64/boards/virt/wdt.c
arch/riscv64/bridge.c
arch/riscv64/bridge.h
arch/riscv64/display.c
arch/riscv64/display.h
arch/riscv64/elf.c
arch/riscv64/elf.h
arch/riscv64/embed.S
arch/riscv64/fat.c
arch/riscv64/fat.h
arch/riscv64/font5x7.h
arch/riscv64/fs.c
arch/riscv64/fs.h
arch/riscv64/gfx.c
arch/riscv64/gfx.h
arch/riscv64/i2c.h
arch/riscv64/input.c
arch/riscv64/input.h
arch/riscv64/kernel.c
arch/riscv64/kfs.c
arch/riscv64/kfs.h
arch/riscv64/klog.c
arch/riscv64/klog.h
arch/riscv64/mem.c
arch/riscv64/mem.h
arch/riscv64/page.c
arch/riscv64/page.h
arch/riscv64/panic.h
arch/riscv64/proc.c
arch/riscv64/proc.h
arch/riscv64/saver.c
arch/riscv64/saver.h
arch/riscv64/smp.c
arch/riscv64/smp.h
arch/riscv64/ssd1315.c
arch/riscv64/ssd1315.h
arch/riscv64/switch.S
arch/riscv64/time.c
arch/riscv64/time.h
arch/riscv64/trap.S
arch/riscv64/trap.c
arch/riscv64/trap.h
arch/riscv64/traplog.h
arch/riscv64/uart.h
arch/riscv64/user.S
arch/riscv64/version.h
arch/riscv64/vfs.c
arch/riscv64/vfs.h
arch/riscv64/vm.c
arch/riscv64/vm.h
arch/riscv64/wdt.h
```

### OS ユーザーランド (16 件)

```text
arch/riscv64/clock.c
arch/riscv64/getty.c
arch/riscv64/man.c
arch/riscv64/man/man.md
arch/riscv64/man/nish.md
arch/riscv64/man/pipe.md
arch/riscv64/man/ps.md
arch/riscv64/man/signal.md
arch/riscv64/man/uname.md
arch/riscv64/nish.c
arch/riscv64/oledcon.c
arch/riscv64/saverprog.c
arch/riscv64/screen.c
arch/riscv64/screen.h
arch/riscv64/uname.c
arch/riscv64/vtcon.c
```

### アプリ (19 件)

```text
arch/riscv64/copy.c
arch/riscv64/ed.c
arch/riscv64/fnv/fnv.c
arch/riscv64/ima.c
arch/riscv64/karei/karei.c
arch/riscv64/karei/music/README.md
arch/riscv64/karei/smfplay.c
arch/riscv64/man/fnv.md
arch/riscv64/man/paint.md
arch/riscv64/man/wm.md
arch/riscv64/nami/mp3dec.c
arch/riscv64/nami/nami.c
arch/riscv64/oled.c
arch/riscv64/paint.c
arch/riscv64/recv/recv.c
arch/riscv64/top.c
arch/riscv64/uux.c
arch/riscv64/vol.c
arch/riscv64/wm.c
```

### テスト用プログラム (27 件)

```text
arch/riscv64/atest.c
arch/riscv64/badinsn.c
arch/riscv64/chain.c
arch/riscv64/crash.c
arch/riscv64/devtest.c
arch/riscv64/eat.c
arch/riscv64/fattest.c
arch/riscv64/fdtest.c
arch/riscv64/fptest.c
arch/riscv64/gdemo.c
arch/riscv64/gjob.c
arch/riscv64/keywait.c
arch/riscv64/misalign.c
arch/riscv64/mmaptest.c
arch/riscv64/nami/wavgen.c
arch/riscv64/nap.c
arch/riscv64/perf.c
arch/riscv64/pipetest.c
arch/riscv64/ptr.c
arch/riscv64/redirtest.c
arch/riscv64/seek.c
arch/riscv64/sigtest.c
arch/riscv64/slow.c
arch/riscv64/stattest.c
arch/riscv64/tone.c
arch/riscv64/uprog.c
arch/riscv64/uptime.c
```

### ホスト側ツール (29 件)

```text
.github/workflows/pages.yml
.gitignore
arch/riscv64/build-iwac-materials.sh
arch/riscv64/build-tako-materials.sh
arch/riscv64/build.sh
arch/riscv64/check_sd_image.py
arch/riscv64/fnv/build-fnv.sh
arch/riscv64/gen_splash_logo.py
arch/riscv64/karei/build-karei.sh
arch/riscv64/karei/make_test_mid.py
arch/riscv64/karei/make_waves.py
arch/riscv64/karei/music/make_repertoire.py
arch/riscv64/make_kfs.py
arch/riscv64/make_rootfs.py
arch/riscv64/make_sd_image.py
arch/riscv64/make_test_wav.py
arch/riscv64/nami/build-nami.sh
arch/riscv64/nami/check-align.py
arch/riscv64/qemu-net.sh
arch/riscv64/recv/build-recv.sh
arch/riscv64/recv/mkstream.py
arch/riscv64/rootfs-manifest.txt
arch/riscv64/test-drive.py
arch/riscv64/test-k210.py
arch/riscv64/test-select.py
arch/riscv64/test.sh
arch/riscv64/user.ld
assets/make-logo-png.py
build.sh
```

### 配布・見せ方 (75 件)

```text
.dockerignore
CHANGELOG.md
README.md
VERSION
arch/arm64/README.md
arch/riscv64/instructions.md
arch/riscv64/man/kfs.md
arch/x86_64/README.md
assets/logo-mono.svg
assets/logo.svg
doc/audio-dma-design.md
doc/audio-driver-design.md
doc/clean-room.md
doc/dev-design.md
doc/dev-notes.md
doc/exec-multilevel.md
doc/fork-design.md
doc/fs-design.md
doc/future-notes.md
doc/gfx-design.md
doc/heap-design.md
doc/host-bridge-design.md
doc/ima-design.md
doc/jobs-design.md
doc/k210-lcd-driver.md
doc/karei-design.md
doc/kosaba-fs-design.md
doc/lcd-basics.md
doc/namespace-design.md
doc/nami-design.md
doc/oled-design.md
doc/pipe-design.md
doc/porting.md
doc/privilege-modes.md
doc/qemu-net.md
doc/realtime-audio-design.md
doc/realtime-design.md
doc/recv-design.md
doc/roadmap-multitasking.md
doc/rootfs-design.md
doc/scheduler-plan.md
doc/screen-layer-design.md
doc/screensaver-design.md
doc/sd-design.md
doc/sd-exec-design.md
doc/sd-roadmap.md
doc/sd-write-design.md
doc/signal-design.md
doc/smp-design.md
doc/stat-design.md
doc/stderr-design.md
doc/steps-1-3.html
doc/steps-4-5.html
doc/steps-6.html
doc/syscalls.md
doc/test-selection.md
doc/time.md
doc/top-design.md
doc/trap-recovery-design.md
doc/userland-design.md
doc/versioning.md
doc/vm-overview.md
doc/wasm-demo-design.md
doc/wasm-display-design.md
doc/wm-design.md
doc/wsl2-guide.md
docker/Dockerfile
docker/README.md
docker/entrypoint.sh
web-demo/.gitignore
web-demo/README.md
web-demo/build-demo.sh
web-demo/build-wasm.sh
web-demo/index.html
web-demo/node-test/verify-demo.js
```

### 外部由来・生成物 (20 件)

```text
arch/riscv64/boards/k210/splash_logo.h
arch/riscv64/man/iwac.md
arch/riscv64/man/tako.md
arch/riscv64/nami/dcttab.c
arch/riscv64/nami/hufftab.c
arch/riscv64/nami/imdcttab.c
arch/riscv64/nami/powtab.c
arch/riscv64/nami/sfbtab.c
assets/logo-16.png
assets/logo-180.png
assets/logo-192.png
assets/logo-32.png
assets/logo-48.png
assets/logo-512.png
web-demo/LICENSES/OpenSBI-BSD-2-Clause.txt
web-demo/LICENSES/riscv-rust-MIT.txt
web-demo/LICENSES/xterm.js-MIT.txt
web-demo/riscv-rust-fork.patch
web-demo/xtermjs/xterm.css
web-demo/xtermjs/xterm.js
```

## 付録: 移動前後のパスの対応表

整理前 (`fbc2a94`) から整理後への対応。Qiita 記事の
リンク貼り直しに使う。

| 移動前 | 移動後 |
|---|---|
| `arch/arm64/README.md` | `kernel/arch/arm64/README.md` |
| `arch/riscv64/atest.c` | `tests/guest/atest.c` |
| `arch/riscv64/audio.h` | `kernel/common/audio.h` |
| `arch/riscv64/badinsn.c` | `tests/guest/badinsn.c` |
| `arch/riscv64/blkdev.h` | `kernel/common/blkdev.h` |
| `arch/riscv64/boards/k210/blkdev.c` | `kernel/boards/k210/blkdev.c` |
| `arch/riscv64/boards/k210/board.h` | `kernel/boards/k210/board.h` |
| `arch/riscv64/boards/k210/i2c.c` | `kernel/boards/k210/i2c.c` |
| `arch/riscv64/boards/k210/i2s.c` | `kernel/boards/k210/i2s.c` |
| `arch/riscv64/boards/k210/kernel.ld` | `kernel/boards/k210/kernel.ld` |
| `arch/riscv64/boards/k210/lcd.c` | `kernel/boards/k210/lcd.c` |
| `arch/riscv64/boards/k210/lcd.h` | `kernel/boards/k210/lcd.h` |
| `arch/riscv64/boards/k210/mshim.S` | `kernel/boards/k210/mshim.S` |
| `arch/riscv64/boards/k210/mshim.c` | `kernel/boards/k210/mshim.c` |
| `arch/riscv64/boards/k210/rtc.c` | `kernel/boards/k210/rtc.c` |
| `arch/riscv64/boards/k210/sd.c` | `kernel/boards/k210/sd.c` |
| `arch/riscv64/boards/k210/sd.h` | `kernel/boards/k210/sd.h` |
| `arch/riscv64/boards/k210/sd_hw.c` | `kernel/boards/k210/sd_hw.c` |
| `arch/riscv64/boards/k210/sd_hw.h` | `kernel/boards/k210/sd_hw.h` |
| `arch/riscv64/boards/k210/smp.c` | `kernel/boards/k210/smp.c` |
| `arch/riscv64/boards/k210/splash_logo.h` | `kernel/boards/k210/splash_logo.h` |
| `arch/riscv64/boards/k210/start.S` | `kernel/boards/k210/start.S` |
| `arch/riscv64/boards/k210/uart.c` | `kernel/boards/k210/uart.c` |
| `arch/riscv64/boards/k210/vmhook.c` | `kernel/boards/k210/vmhook.c` |
| `arch/riscv64/boards/k210/wdt.c` | `kernel/boards/k210/wdt.c` |
| `arch/riscv64/boards/virt/board.h` | `kernel/boards/virt/board.h` |
| `arch/riscv64/boards/virt/i2c.c` | `kernel/boards/virt/i2c.c` |
| `arch/riscv64/boards/virt/kernel.ld` | `kernel/boards/virt/kernel.ld` |
| `arch/riscv64/boards/virt/ramdisk.c` | `kernel/boards/virt/ramdisk.c` |
| `arch/riscv64/boards/virt/rtc.c` | `kernel/boards/virt/rtc.c` |
| `arch/riscv64/boards/virt/smp.c` | `kernel/boards/virt/smp.c` |
| `arch/riscv64/boards/virt/start.S` | `kernel/boards/virt/start.S` |
| `arch/riscv64/boards/virt/traplog.c` | `kernel/boards/virt/traplog.c` |
| `arch/riscv64/boards/virt/uart.c` | `kernel/boards/virt/uart.c` |
| `arch/riscv64/boards/virt/virtio_blk.c` | `kernel/boards/virt/virtio_blk.c` |
| `arch/riscv64/boards/virt/wdt.c` | `kernel/boards/virt/wdt.c` |
| `arch/riscv64/bridge.c` | `kernel/common/bridge.c` |
| `arch/riscv64/bridge.h` | `kernel/common/bridge.h` |
| `arch/riscv64/build-iwac-materials.sh` | `tools/build/build-iwac-materials.sh` |
| `arch/riscv64/build-tako-materials.sh` | `tools/build/build-tako-materials.sh` |
| `arch/riscv64/build.sh` | `tools/build/build-riscv64.sh` |
| `arch/riscv64/chain.c` | `tests/guest/chain.c` |
| `arch/riscv64/check_sd_image.py` | `tools/image/check_sd_image.py` |
| `arch/riscv64/clock.c` | `userland/system/clock.c` |
| `arch/riscv64/copy.c` | `userland/apps/copy.c` |
| `arch/riscv64/crash.c` | `tests/guest/crash.c` |
| `arch/riscv64/devtest.c` | `tests/guest/devtest.c` |
| `arch/riscv64/display.c` | `kernel/common/display.c` |
| `arch/riscv64/display.h` | `kernel/common/display.h` |
| `arch/riscv64/eat.c` | `tests/guest/eat.c` |
| `arch/riscv64/ed.c` | `userland/apps/ed.c` |
| `arch/riscv64/elf.c` | `kernel/common/elf.c` |
| `arch/riscv64/elf.h` | `kernel/common/elf.h` |
| `arch/riscv64/embed.S` | `kernel/arch/riscv64/embed.S` |
| `arch/riscv64/fat.c` | `kernel/common/fat.c` |
| `arch/riscv64/fat.h` | `kernel/common/fat.h` |
| `arch/riscv64/fattest.c` | `tests/guest/fattest.c` |
| `arch/riscv64/fdtest.c` | `tests/guest/fdtest.c` |
| `arch/riscv64/fnv/build-fnv.sh` | `userland/apps/fnv/build-fnv.sh` |
| `arch/riscv64/fnv/fnv.c` | `userland/apps/fnv/fnv.c` |
| `arch/riscv64/font5x7.h` | `kernel/common/font5x7.h` |
| `arch/riscv64/fptest.c` | `tests/guest/fptest.c` |
| `arch/riscv64/fs.c` | `kernel/common/fs.c` |
| `arch/riscv64/fs.h` | `kernel/common/fs.h` |
| `arch/riscv64/gdemo.c` | `tests/guest/gdemo.c` |
| `arch/riscv64/gen_splash_logo.py` | `tools/image/gen_splash_logo.py` |
| `arch/riscv64/getty.c` | `userland/system/getty.c` |
| `arch/riscv64/gfx.c` | `kernel/common/gfx.c` |
| `arch/riscv64/gfx.h` | `kernel/common/gfx.h` |
| `arch/riscv64/gjob.c` | `tests/guest/gjob.c` |
| `arch/riscv64/i2c.h` | `kernel/common/i2c.h` |
| `arch/riscv64/ima.c` | `userland/apps/ima.c` |
| `arch/riscv64/input.c` | `kernel/common/input.c` |
| `arch/riscv64/input.h` | `kernel/common/input.h` |
| `arch/riscv64/instructions.md` | `kernel/arch/riscv64/instructions.md` |
| `arch/riscv64/karei/build-karei.sh` | `userland/karei/build-karei.sh` |
| `arch/riscv64/karei/karei.c` | `userland/karei/karei.c` |
| `arch/riscv64/karei/make_test_mid.py` | `userland/karei/make_test_mid.py` |
| `arch/riscv64/karei/make_waves.py` | `userland/karei/make_waves.py` |
| `arch/riscv64/karei/music/README.md` | `userland/karei/music/README.md` |
| `arch/riscv64/karei/music/make_repertoire.py` | `userland/karei/music/make_repertoire.py` |
| `arch/riscv64/karei/smfplay.c` | `userland/karei/smfplay.c` |
| `arch/riscv64/kernel.c` | `kernel/common/kernel.c` |
| `arch/riscv64/keywait.c` | `tests/guest/keywait.c` |
| `arch/riscv64/kfs.c` | `kernel/common/kfs.c` |
| `arch/riscv64/kfs.h` | `kernel/common/kfs.h` |
| `arch/riscv64/klog.c` | `kernel/common/klog.c` |
| `arch/riscv64/klog.h` | `kernel/common/klog.h` |
| `arch/riscv64/make_kfs.py` | `tools/image/make_kfs.py` |
| `arch/riscv64/make_rootfs.py` | `tools/image/make_rootfs.py` |
| `arch/riscv64/make_sd_image.py` | `tools/image/make_sd_image.py` |
| `arch/riscv64/make_test_wav.py` | `tests/host/make_test_wav.py` |
| `arch/riscv64/man.c` | `userland/system/man.c` |
| `arch/riscv64/man/fnv.md` | `share/man/fnv.md` |
| `arch/riscv64/man/iwac.md` | `share/man/iwac.md` |
| `arch/riscv64/man/kfs.md` | `share/man/kfs.md` |
| `arch/riscv64/man/man.md` | `share/man/man.md` |
| `arch/riscv64/man/nish.md` | `share/man/nish.md` |
| `arch/riscv64/man/paint.md` | `share/man/paint.md` |
| `arch/riscv64/man/pipe.md` | `share/man/pipe.md` |
| `arch/riscv64/man/ps.md` | `share/man/ps.md` |
| `arch/riscv64/man/signal.md` | `share/man/signal.md` |
| `arch/riscv64/man/tako.md` | `share/man/tako.md` |
| `arch/riscv64/man/uname.md` | `share/man/uname.md` |
| `arch/riscv64/man/wm.md` | `share/man/wm.md` |
| `arch/riscv64/mem.c` | `kernel/common/mem.c` |
| `arch/riscv64/mem.h` | `kernel/common/mem.h` |
| `arch/riscv64/misalign.c` | `tests/guest/misalign.c` |
| `arch/riscv64/mmaptest.c` | `tests/guest/mmaptest.c` |
| `arch/riscv64/nami/build-nami.sh` | `userland/nami/build-nami.sh` |
| `arch/riscv64/nami/check-align.py` | `userland/nami/check-align.py` |
| `arch/riscv64/nami/dcttab.c` | `userland/nami/dcttab.c` |
| `arch/riscv64/nami/hufftab.c` | `userland/nami/hufftab.c` |
| `arch/riscv64/nami/imdcttab.c` | `userland/nami/imdcttab.c` |
| `arch/riscv64/nami/mp3dec.c` | `userland/nami/mp3dec.c` |
| `arch/riscv64/nami/nami.c` | `userland/nami/nami.c` |
| `arch/riscv64/nami/powtab.c` | `userland/nami/powtab.c` |
| `arch/riscv64/nami/sfbtab.c` | `userland/nami/sfbtab.c` |
| `arch/riscv64/nami/wavgen.c` | `tests/guest/wavgen.c` |
| `arch/riscv64/nap.c` | `tests/guest/nap.c` |
| `arch/riscv64/nish.c` | `userland/system/nish.c` |
| `arch/riscv64/oled.c` | `userland/apps/oled.c` |
| `arch/riscv64/oledcon.c` | `userland/system/oledcon.c` |
| `arch/riscv64/page.c` | `kernel/common/page.c` |
| `arch/riscv64/page.h` | `kernel/common/page.h` |
| `arch/riscv64/paint.c` | `userland/apps/paint.c` |
| `arch/riscv64/panic.h` | `kernel/common/panic.h` |
| `arch/riscv64/perf.c` | `tests/guest/perf.c` |
| `arch/riscv64/pipetest.c` | `tests/guest/pipetest.c` |
| `arch/riscv64/proc.c` | `kernel/common/proc.c` |
| `arch/riscv64/proc.h` | `kernel/common/proc.h` |
| `arch/riscv64/ptr.c` | `tests/guest/ptr.c` |
| `arch/riscv64/qemu-net.sh` | `tests/host/qemu-net.sh` |
| `arch/riscv64/recv/build-recv.sh` | `userland/apps/recv/build-recv.sh` |
| `arch/riscv64/recv/mkstream.py` | `userland/apps/recv/mkstream.py` |
| `arch/riscv64/recv/recv.c` | `userland/apps/recv/recv.c` |
| `arch/riscv64/redirtest.c` | `tests/guest/redirtest.c` |
| `arch/riscv64/rootfs-manifest.txt` | `tools/image/rootfs-manifest.txt` |
| `arch/riscv64/saver.c` | `kernel/common/saver.c` |
| `arch/riscv64/saver.h` | `kernel/common/saver.h` |
| `arch/riscv64/saverprog.c` | `userland/system/saverprog.c` |
| `arch/riscv64/screen.c` | `userland/system/screen.c` |
| `arch/riscv64/screen.h` | `userland/system/screen.h` |
| `arch/riscv64/seek.c` | `tests/guest/seek.c` |
| `arch/riscv64/sigtest.c` | `tests/guest/sigtest.c` |
| `arch/riscv64/slow.c` | `tests/guest/slow.c` |
| `arch/riscv64/smp.c` | `kernel/arch/riscv64/smp.c` |
| `arch/riscv64/smp.h` | `kernel/arch/riscv64/smp.h` |
| `arch/riscv64/ssd1315.c` | `kernel/common/ssd1315.c` |
| `arch/riscv64/ssd1315.h` | `kernel/common/ssd1315.h` |
| `arch/riscv64/stattest.c` | `tests/guest/stattest.c` |
| `arch/riscv64/switch.S` | `kernel/arch/riscv64/switch.S` |
| `arch/riscv64/test-drive.py` | `tests/host/test-drive.py` |
| `arch/riscv64/test-k210.py` | `tests/host/test-k210.py` |
| `arch/riscv64/test-select.py` | `tests/host/test-select.py` |
| `arch/riscv64/test.sh` | `tests/host/test.sh` |
| `arch/riscv64/time.c` | `kernel/common/time.c` |
| `arch/riscv64/time.h` | `kernel/common/time.h` |
| `arch/riscv64/tone.c` | `tests/guest/tone.c` |
| `arch/riscv64/top.c` | `userland/apps/top.c` |
| `arch/riscv64/trap.S` | `kernel/arch/riscv64/trap.S` |
| `arch/riscv64/trap.c` | `kernel/arch/riscv64/trap.c` |
| `arch/riscv64/trap.h` | `kernel/arch/riscv64/trap.h` |
| `arch/riscv64/traplog.h` | `kernel/common/traplog.h` |
| `arch/riscv64/uart.h` | `kernel/common/uart.h` |
| `arch/riscv64/uname.c` | `userland/system/uname.c` |
| `arch/riscv64/uprog.c` | `tests/guest/uprog.c` |
| `arch/riscv64/uptime.c` | `tests/guest/uptime.c` |
| `arch/riscv64/user.S` | `kernel/arch/riscv64/user.S` |
| `arch/riscv64/user.ld` | `tools/build/user.ld` |
| `arch/riscv64/uux.c` | `userland/apps/uux.c` |
| `arch/riscv64/version.h` | `kernel/common/version.h` |
| `arch/riscv64/vfs.c` | `kernel/common/vfs.c` |
| `arch/riscv64/vfs.h` | `kernel/common/vfs.h` |
| `arch/riscv64/vm.c` | `kernel/arch/riscv64/vm.c` |
| `arch/riscv64/vm.h` | `kernel/arch/riscv64/vm.h` |
| `arch/riscv64/vol.c` | `userland/apps/vol.c` |
| `arch/riscv64/vtcon.c` | `userland/system/vtcon.c` |
| `arch/riscv64/wdt.h` | `kernel/common/wdt.h` |
| `arch/riscv64/wm.c` | `userland/apps/wm.c` |
| `arch/x86_64/README.md` | `kernel/arch/x86_64/README.md` |

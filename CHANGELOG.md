# KosabaOS リリースノート

変更の記録。番号の正本はリポジトリ直下の `VERSION`
ファイルで、起動表示と `uname` は
`KosabaOS <番号>+build.<ビルド番号> (<git の短いハッシュ>)`
の形になる。

運用:

- マイナーバージョン (真ん中) は、大きな機能が付いたら
  上げる (0.2.0 → 0.3.0 のように)。パイプや新しい
  syscall のような、できることが増える変更が目安。
  小さい追加や修正だけの場合は末尾を上げる
  (0.2.0 → 0.2.1 のように) か、ビルド番号の増加に
  任せて Unreleased に溜める。
- ビルド番号は `git rev-list --count HEAD` (コミット総数)
  で、ビルド時に自動で入る。手で上げたりファイルへ
  書き戻したりしない。
- 日々の変更は下の Unreleased 節に書き足し、番号を
  上げる時に日付を付けて節を確定する。利用者から見える
  変更 (機能、コマンド、表示、互換性の変化) を書き、
  内部の整理だけのものは省いてよい。

## Unreleased

### 変更

- nami の MP3 デコーダを高速化した (段3〜5 float 化、
  Lee 高速32点DCT、ミラーリング16タップFMA窓掛け、
  ビットバッファ化等)。実素材計測で ST44 -67.2% /
  FREE128 -60.0% (QEMU icount)。float 化で PCM 出力が
  変わるためシナリオ AC の期待 FNV を更新した。
  IWAC_REV を d7c90f2 (IwaC MP3高速化 A-1〜A-4) へ追随
- Web デモのパス構成を改装した。トップ (/) は
  RISC-V 版と Arm64 版への入口ページになり、RISC-V 版は
  /riscv64/ へ移った。Arm64 版 (/arm64/) は従来どおり

### 追加

- krane (IdeaPad Duet / MT8183) 実機対応の準備段3。
  MT8183 ボード層 (kernel/boards/krane/) を新設し、
  任意ロード位置からの自己リロケーション、DTB 由来の
  GICv3 アドレス・GICR_TYPER アフィニティ走査、SimpleFB
  の Normal Non-Cacheable マッピング、Depthcharge 向け
  FIT / USB イメージ生成ツール (tools/image/make_krane_fit.py、
  make_krane_usb.sh) と起動手順書 (doc/krane-boot.md) を
  追加した。ビルド・FIT 構造・自己リロケーション＋1200x1920
  SimpleFB 起動はエミュレータ上で検証済み、実機は未着のため未確認
- krane (IdeaPad Duet / MT8183) 実機対応の準備段1・段2。
  共通層にアーキ非依存の最小 FDT (DTB) パーサ
  (kernel/common/fdt.c) を追加し、Arm64 側に Linux
  Arm64 Image ヘッダ、EL2→EL1 降格、PSCI SMC/HVC
  自動切替、SimpleFB 画面出力バックエンド、DTB
  initrd からの rootfs 起動を入れた。QEMU virt で
  検証済み、実機は未着のため未確認
- Arm64 版 Wasm デモを別ページ /arm64/ として追加した。
  エミュレータは waarm64 (MIT) を無改造で使い、
  SimpleFB 画面と DTB initrd で起動する。RISC-V 版
  ページからはフッターのリンクのみ追加
- Arm64 (AArch64) 対応フェーズ1 (QEMU virt、GICv3)。
  kernel/arch/arm64/ (EL1・39ビットVAのMMU・Generic
  Timer・PSCI SMP) と kernel/boards/arm64-virt/
  (PL011・PL031 RTC・virtio-blk)、tools/build/
  build-arm64.sh を追加した。syscall の番号と意味は
  共通で、呼び出し方だけ arm64 は svc #0・番号 x8・
  引数 x0〜x4 (doc/syscalls.md)。ユーザーランドの
  syscall 呼び出しは userland/kosaba_syscall.h へ
  集約した。ARCH=arm64 ./tests/host/test.sh で
  全89シナリオが RISC-V と同じ内訳で通る。
  実機 (krane / MT8183) は未対応
- IwaC の Arm64 バックエンド段1〜段4に追随した
  (IWAC_REV 54a0cff、iwac 0.3.0 / libc 0.24.0)。
  `--arch arm64` で KosabaOS Arm64 用 ELF を出し、
  Arm64 版 iwac.elf は既定出力が arm64 になる。
  tools/build/build-iwac-materials.sh が
  ARCH=arm64 に対応し、iwac.elf と移植・自前
  ツール一式を Arm64 でビルドできる。
  段4で Arm64 KosabaOS 上のセルフホスト固定点
  (iwac2.elf == iwac3.elf) を確認した

- flock (87) と open_ex の SHLOCK / EXLOCK を実装した
  (doc/file-lock-design.md 段1)。BSD flock 形の助言的
  ロックで、保持単位は OFD (dup2・引き継ぎの複製は
  同じ保持)。共有同士は両立し、排他はどちらとも
  両立しない。競合時は既定で待ち、NONBLOCK では
  EWOULDBLOCK、捕捉シグナルでは EINTR で戻る。
  解放は明示の LOCK_UN、最後の参照の close、段・
  ジョブの終了時後始末。自分・凍結した祖先との
  競合は EDEADLK で返す (flock の仕様に無い拡張)

- ファイル実体と OFD (開いたファイルの記述) を分離し、
  open_ex (86) / fsync (88) / ftruncate (89) を実装した
  (doc/file-lock-design.md 段0)。存在確認・作成・排他
  (CREAT|EXCL)・切り捨て (TRUNC)・追加書き (APPEND)・
  読み書き両用を 1 回の syscall で行い、失敗は負の
  errno で返す。dup2 と標準 fd の継承は位置を共有する
  形に変わり、別々に開いた fd 間でもファイルの大きさは
  一致する。fsync は FAT の目録項確定を閉じる前に
  前倒しする (保証はデバイスへ出し終えたまで)。
  ftruncate は縮小・零埋め延長ができる

- シグナルマスク syscall 85 (sig_mask) を実装した
  (POSIX sigprocmask 相当、doc/signal-design.md)。
  実行単位ごとにマスクを持ち、マスク中の SIGINT /
  SIGTERM は保留として覚えて解除の時点で届ける。
  SIGKILL は止められず、全ビット指定
  (sigfillset 相当) もそのまま受ける。マスクは
  exec の子とジョブへ継承する。Berkeley DB 1.85 が
  ファイル操作中の割り込みを止めるための口で、
  libc 側の sigset_t 一式は IwaC 側で足す

- 音声時計 syscall 53 (audio_clock) を実装した
  (予約番号の使用開始、doc/realtime-audio-design.md
  段3)。再生済みフレーム数・まだ鳴っていない
  フレーム数・実効レートを返す。仮想オーディオ
  デバイスに再生済みフレーム数とストリーム世代の
  レジスタを足し、デモ JS が Web Audio の進行を
  書き戻す。あわせて virt の audio_close も K210 と
  同じく流し切りを待つ形にし、`xmas` は終わり際に
  音声時計を見ながら雪を降らせ続けて、画面と音の
  終わりを合わせる形にした (ホスト側キューに
  数秒分溜まるため、画面が約 5.6 秒先に終わって
  いた。2026-12-25 実測)

- Web デモに Goldfish RTC (0x101000、読み専用) を
  足した。riscv-rust fork のデバイスがホスト時刻
  (`Date.now()`) を epoch ナノ秒で返すので、デモでも
  起動行に壁時計が出て時計が合うようになった
  (doc/time.md)。あわせて `xmas` と `sl` は終了時に
  端末リセット (ESC c) を出す形にした。Web デモの
  xterm.js では画面クリアだけでは表示のスクロール
  位置が戻らず、終了後のプロンプト表示と実際に
  打てる場所が縦にずれて見えたため。スクロール
  バックも消える割り切り
- OpenBSD 移植の `chmod` / `basename` / `dirname` /
  `yes` / `pwd` を同梱した (chmod v1.45、
  basename v1.14、dirname v1.17、yes v1.9、
  pwd v1.14。libc 0.19.0)。実行ビットを立てる
  手段が外部コマンドとして揃った。あわせて Nish
  組み込みの `chmod` / `pwd` を `nichmod` / `nipwd`
  へ改名した (素の名前は本物の移植、ni* は組み込み
  という約束に合わせた。cp 束の nirm 等と同じ。
  ディスクが無いときの最低限の手段は ni* 側に残る)

- Web デモで音が鳴るようになった。riscv-rust fork に
  仮想オーディオデバイス (PCM FIFO、0x1000a000) を
  足し、カーネル virt バックエンドが audio syscall
  (40〜42) の PCM をそこへ送り、デモ JS が Web Audio
  で再生する。FIFO が満ちると audio_write が待って
  ゲストを実時間にペーシングする。デバイス不在の
  QEMU では従来どおり無音のダミーに落ちる。
  あわせて `xmas` に単音 BGM (ジングルベル、1857年
  James Lord Pierpont 作曲、パブリックドメインの
  旋律を自前で打ち込み。歌詞・編曲・録音・訳詞は
  不使用) を付けた。整数演算の 2 オペレータ FM
  (鈴っぽい音)、8000Hz モノラル、`-q` で無音。
  再生は約 2 秒プリバッファしてから始め、キューが
  枯れたら約 1 秒溜め直す (短い途切れの繰り返しが
  ケロケロ聞こえたため、2026-12-25)。BGM 中は
  sleep せず audio_write の待ちで実時間に合わせる
  実機 K210 では同じ経路で I2S から鳴る形
  (doc/wasm-audio-design.md)

- `xmas` を追加。ASCII art のクリスマスツリーに
  雪が降るジョークコマンドの自作版 (雪は横に
  揺れながら落ちて地面に積もる、ANSI カラー任意、
  `-c` 色なし、`-s ms` 速さ、`-n frames` コマ数、
  既定は 250ms × 60 コマで約 15 秒)。端末サイズは
  COLUMNS / LINES、既定は LCD に合わせた 53x24、
  OLED (TERM=dumb) は 21x8 で小さいツリー。
  Ctrl-C で画面を片付けて終わる
- readv (68) / writev (69) syscall を追加した。
  複数のバッファを 1 回の呼び出しで読み書きする
  分散・集合入出力で、libc の readv / writev の
  写し先。iovcnt は libc の IOV_MAX と同じ 1024 件
  まで受け、引数の検証は転送前に全部済ませる。
  パイプへの合計 4096 バイト以下の writev は、
  全部入る空きができるまで待って割り込まれずに
  入れる (原子性)。それを超える場合は従来の
  write と同じ部分書き込み。コンソール出力への
  writev も途中で他の出力が割り込まない。
  仕様と割り切りは doc/syscalls.md の
  readv / writev の節
- 画面層核 (screen.c) に CSI 最小セットを入れた
  (カーソル移動・位置指定・画面/行消去・保存/復帰)。
  Nish の画面クリアや行編集が LCD / OLED でも効く
  ようになった。色や未知のシーケンスは従来どおり
  読み捨てる (doc/screen-layer-design.md)
- `sl` を追加。`ls` と打ち間違えると蒸気機関車が
  画面を横切るジョークソフトの自作版 (`-a` 事故、
  `-l` 小さい機関車、`-F` 飛ぶ)。端末サイズは
  COLUMNS / LINES、既定は LCD に合わせた 53x24、
  OLED (TERM=dumb) は 21x8 で小さい機関車。
  速度は `-s ms` で 1 コマごとの待ちを指定でき、
  既定は待ちなしの最大スピード (`-s 50` で従来の
  1 秒 20 桁)。Caps Lock のまま `ls` と打ったときの
  大文字 `LS` でも同じ機関車が走る

### 変更

- `kernel/arch/riscv64/trap.c` (7,675 行) を
  分割した。RISC-V 固有のトラップ入口・
  CSR・タイマとユーザー文脈のアクセサは
  arch 側 (`arch_trap.h` / `trap.c` /
  `uaccess.c`) に残し、syscall
  ディスパッチ、fd・OFD・パイプ・
  ファイルロック、exec・ジョブ・PID、
  シグナル、コンソール、パス解決、
  オーディオ供給は `kernel/common/` の
  ドメイン別ファイル (`syscall.c` /
  `fd.c` / `uproc.c` / `signal.c` /
  `console.c` / `path.c` / `audio.c`) へ
  移した。将来の Arm64 対応の下準備で、
  挙動は変えていない
- 同梱する IwaC を BDB 段12
  (btree 誤訳の修正: 配列メンバに
  ポインタ演算を 2 回続けたとき
  2 回目の歩幅が 1 バイトになって
  いたのを直した。リンクの壁 3 件も
  修正: nori のオブジェクト数上限を
  128 へ、extern 先行の関数ポインタ
  変数の UND 化、static 名の断片間
  衝突・誤結合。回避策なしで
  Berkeley DB 1.85 がリンクでき、
  hash / btree / recno が動く形。
  BDB 自体は同梱しない。
  iwac 0.2.0 / libc 0.24.0 のまま、
  IwaC main `37c52fc`) へ追随した
- 同梱する IwaC をファイルロック
  libc 受け口 (open を open_ex (86) への
  写しにし、flock (87) を追加、
  fsync (88) / ftruncate (89) を
  実体化。旧カーネルへの
  フォールバックは無く、同梱物は
  作り直し前提。iwac 0.2.0 /
  libc 0.24.0、IwaC main `4602356`)
  へ追随した。man flock を同梱した
- 同梱する IwaC を frag アリーナ拡張
  (分割ビルド用のアリーナを
  917,504 バイトから 1,310,720 バイトへ
  広げ、データ量の判定を 1MB から
  1.5MB へ移した。セルフホストの
  固定点が通常の形で確認できる形。
  iwac 0.2.0 / libc 0.23.0 のまま、
  IwaC main `1761f2e`) へ追随した
- 同梱する IwaC を LP64 化段4の
  セルフホスト回帰修正 (配列要素・
  ポインタ戻り値・キャスト・va_arg の
  ポインタ値に基底の型タグが付いて
  住所が切り詰められていたのを、
  ポインタ値の型タグを住所 (8) に
  揃えて修正。ゲスト iwac が
  `free(alloc_list[i])` で落ちていた。
  iwac 0.2.0 / libc 0.23.0 のまま、
  IwaC main `3cf7350`) へ追随した
- 同梱する IwaC を LP64 化
  (int 4 バイト化 段1+段2+段3。
  short 2 / int 4 / enum 4 バイト、
  long とポインタは 8 バイトのまま。
  iwac 0.2.0 / libc 0.23.0、
  IwaC main `b0056d7`) へ追随した。
  型の幅と構造体配置が変わるため、
  旧 iwac で作ったバイナリとの互換は
  なく、同梱物は作り直し前提。
  カーネルは LP64 なので syscall 境界の
  配置は揃う
- 同梱する IwaC を int 4 バイト化
  段0 (現行の型の幅・配置・溢れの
  物差しを test.sh に置き、設計メモ
  doc/int-width-design.md で洗い出し。
  挙動変更なし。IwaC main
  `2700924`) へ追随した。
  libc は 0.22.0 のまま
- 同梱する IwaC を BDB 段11
  (メンバの先の要素への書き込み文。
  `p->dir[i] = ...` の形と
  `p->dir[i]++` / `++p->dir[i]` の
  前置・後置に対応。IwaC main
  `f820d2d`、Berkeley DB 1.85 の通過は
  31/31 でコンパイルの壁は無くなった。
  残るのは型の幅の配置とリンク・実行)
  へ追随した。libc は 0.22.0 のまま
- 同梱する IwaC を for の欄の式・
  カンマ演算子・関数ポインタの間接呼び出しと
  キャスト対応 (for の初期化・更新の欄で代入や
  関数呼び出し等の式、カンマ演算子、
  `(*fp)(...)` と `fp(...)` の両形の間接呼び出し、
  関数ポインタへのキャスト。IwaC main
  `2cd6b92`、Berkeley DB 1.85 の通過は
  28/31) へ追随した。libc は 0.22.0 のまま
- 同梱する IwaC をプリプロセッサ段3と
  sigset libc (`-D` / `-U` オプション。
  `-D名前` は 1、`-D名前=値`、関数マクロ
  形式も可。`-I` / `-std` と書いた順に効く。
  libc 0.22.0 で sigset_t 一式 /
  sigprocmask (syscall 85 sig_mask の
  libc 側) と mkstemp を追加し、
  man sigprocmask / mkstemp を同梱した。
  IwaC main `e155e85`、Berkeley DB 1.85 の
  通過は 28/31) へ追随した
- 同梱する IwaC を BDB 段8
  (libc の名前・キャスト越し書き込み・
  構造体の代入・Duff's device。libc 0.21.0 で
  endian.h / machine/endian.h、abort、
  open の O_EXCL (既存で EEXIST) と
  O_SHLOCK / O_EXLOCK (ENOSYS)、
  fcntl の F_GETFD / F_SETFD (FD_CLOEXEC の
  往復) を追加し、man abort / endian /
  fcntl / open を同梱した。IwaC main
  `7361e7a`、Berkeley DB 1.85 の通過は
  21/31) へ追随した。OS 側の flock 相当、
  FD_CLOEXEC の子起動時の実クローズ、
  SIGABRT の実体はまだ無く、受け口まで
- 同梱する IwaC を BDB 段7
  (`->` メンバへの複合代入と左辺評価1回。
  `(p)->flags &= ~(f)` の形と全演算子
  (`+= -= *= /= %= &= |= ^= <<= >>=`) を
  変数・要素・メンバ (`.` と `->`)・`*` ポインタの
  左辺へ文でも式でも受ける。変数以外は左辺を
  1回だけ評価する (C17 6.5.16.2)。
  IwaC main `aa0d47f`) へ追随した。
  libc は 0.20.0 のまま
- 同梱する IwaC を匿名構造体メンバ対応
  (queue マクロ CIRCLEQ_ENTRY の
  `struct { ... } hq;` 等の形。libc 0.20.0 で
  sys/queue.h に CIRCLEQ 一式、sys/types.h に
  caddr_t、man queue を追加。IwaC main `844c19c`)
  へ追随した
- `xmas` BGM の 1 拍を 230ms から 1875 サンプル
  (8000Hz で 234.375ms) にした。64 拍の旋律が
  ちょうど 15 秒になり、既定の 60 コマ × 250ms と
  ぴったり合って最後の音で終わる。従来は曲が
  280ms 短く、終わり際に旋律が頭へ戻って最初の
  「ミミ」が余計に鳴っていた (2026-12-25)
- 同梱する IwaC を `-std` 段1
  (K&R 形式の関数定義の読み方だけに対応。
  C89〜C17、既定含む、で受けて定義ごとに警告し、
  C23 でエラー。暗黙 int はどのモードでも受けない。
  IwaC main `3002de6`) へ追随した。
  libc は 0.19.0 のまま
- 同梱する IwaC を `-std` オプション段0
  (`-std=` 値 c89 / c90 / c99 / c11 / c17 / c23 の
  受け付けと内部の版番号のみで、振る舞いは不変。
  既定 C17、知らない値はエラー、繰り返しは最後が
  効く。`__STDC_VERSION__` はまだ無い。
  IwaC main `1110e02`) へ追随した。
  libc は 0.19.0 のまま
- 同梱する IwaC を BDB 段6
  (指令行の中の複数行コメント対応。
  コメントは空白1つとして扱い、複数行
  コメントの中の改行は指令行の終わりに
  ならない。C17 5.1.1.2 翻訳フェーズ3。
  IwaC main `894602f`) へ追随した。
  libc は 0.19.0 のまま
- 同梱する IwaC を BDB 段5
  (前方構造体 typedef、未完成タグの登録と
  後からの完成。C17 6.7.2.3。UINT_MAX の
  0xffffffffU への修正も含む。
  IwaC main `092406a`) へ追随した。
  libc は 0.19.0 のまま
- 同梱する IwaC を chmod 束移植
  (OpenBSD chmod / basename / dirname / yes / pwd、
  libc に libgen.h と basename / dirname、
  strtoul / strtoull、getcwd(NULL, 0)、
  fchownat、uid_from_user / gid_from_group、
  strtofflags 等を追加。libc 0.19.0、
  IwaC main `f8cc807`) へ追随した。
  `man chmod` ほか 5 ページと、ゲストで使うための
  /usr/include/libgen.h・/usr/lib/libgen.c・
  /usr/lib/pwcache.c も素材として取り込む形にした
- 同梱する IwaC を BDB 段4
  (関数ポインタの構造体メンバ、
  `戻り値 (*名前) (引数の型の並び);` と
  関数ポインタ配列メンバを直接書ける形。
  IwaC main `753d770`) へ追随した。
  libc は 0.18.0 のまま
- 同梱する IwaC を BDB 段3
  (匿名 enum の typedef、
  `typedef enum { ... } 名前;` と
  タグ付きの形を受ける。
  IwaC main `14cb7b0`) へ追随した。
  libc は 0.18.0 のまま
- 同梱する IwaC を BDB 段2
  (typedef の再定義を名目上の型で判定し、
  同じ型への再 typedef を通す形。C17 6.7.3、
  IwaC main `133038a`) へ追随した。
  libc は 0.18.0 のまま
- 同梱する IwaC を readv/writev の
  syscall 差し替え (libc の readv / writev が
  syscall 68 / 69 を 1 回呼ぶ形になり、
  パイプへの合計 4096 バイト以下の writev の
  原子性が libc 経由でも効く。libc 0.18.0、
  IwaC main `44178e2`) へ追随した。
  旧カーネルへのフォールバックは無く、
  68 / 69 未定義のカーネルでは -1 / EIO に
  なる (原子性の約束が黙って消えない形を
  取った割り切り)
- 同梱する IwaC を BDB 段1
  (`__signed` 対応、libc に sys/uio.h と
  readv/writev を追加、libc 0.17.0、
  IwaC main `f50a90c`) へ追随した。
  `man readv` と、ゲストで使うための
  /usr/include/sys/uio.h・/usr/lib/uio.c も
  素材として取り込む形にした
- 同梱する IwaC をプリプロセッサ段2
  (可変長マクロと `__VA_OPT__`、
  IwaC main `89c6aef`) へ追随した
- 同梱する IwaC を man iwac 追加
  (iwac の使い方とプリプロセッサの書き方、
  IwaC main `d44ed17`) へ追随した。
  `man iwac` は IwaC 側のページ本文を
  素材として取り込む形にし、KosabaOS 側の
  短い写しは置かなくなった
- 同梱する IwaC をプリプロセッサ段1
  (文字列化 `#` と連結 `##`、raw 実引数、
  IwaC main `76eff97`) へ追随した
- RAM FS のファイル表の枠を 64 から 128 へ広げた。
  埋め込みプログラムの増加で起動直後から大半が
  埋まり、一時ファイルを作る余裕が数枠しか
  残っていなかった (tar の確認が枠不足で落ちる
  形になっていた)。rootfs 段2・段3 で埋め込みが
  減るまでの手当てで、BSS の増分は約 9.7KB
- 同梱する IwaC をプリプロセッサ段0
  (式の `#if` / `#elif` / `#undef` / マクロ名63文字、
  IwaC main `7da95e4`) へ追随した。無効範囲の
  `#if` / `#elif` の式は評価せず、置き換え511文字超の
  `#define` は切り捨てずエラーになる。定義済みマクロ
  (`__IWAC__` / `__KOSABA__`) も `#undef` できる
- スクリーンセーバーの起動表示 (`saver: start`) を
  コンソールへ出さなくなった。遷移の記録は従来どおり
  カーネルログの `saver: on` / `saver: off` に残る。
  全画面を取れなかったときの知らせは従来どおり
  コンソールに出る

## 0.4.0 - 2026-12-21

環境変数の導入 (入口 ABI a2 = envp、新 syscall
exec_argv / job_run_argv、Nish の変数と export) を
受けて真ん中を上げた。実行単位ごとに環境を持ち、
シェルから子へ設定を渡せるようになった版。

### 追加

- 環境変数の段0・段1 (doc/env-design.md)。
  入口 ABI に a2 = envp を足し、exec (8) / job_run (20) の
  a2 を envp 配列として定義 (NULL は起動時環境の引き継ぎ、
  空配列は空の環境)、exec_argv (26) / job_run_argv (27) を
  開いた。getty が固定の初期環境 (PATH / HOME / SHELL /
  TERM / LANG / TMPDIR / PWD。TERM はシリアル・LCD が
  vt100、OLED が dumb) を常駐と Nish へ渡す。Nish は
  シェル変数と export 済み環境を分けて持ち、代入・
  export・unset・$NAME / ${NAME} 展開・コマンド前置き
  代入を受け付け、cd で PWD / OLDPWD を更新する。
  PATH による検索と locale 接続は段2
- IwaC を 8b92569 (libc 0.16.0) へ追随。入口生成が
  a2 = envp を kosaba_init / __kosaba_env_start と
  main へ渡し、libc の environ 一族 (getenv /
  setenv / unsetenv / putenv / clearenv、putenv は
  写しを取る割り切り) が実体を持った。子起動の口
  (kosaba_exec / kosaba_job_run 等) は現在の
  environ を明示的に渡す。外部コマンド env /
  printenv を Web デモと Docker 版の同梱に追加
  (`/usr/bin/`、元ソース、man env / getenv、
  ライセンス文)。主成果物は libc の environ 一族で、
  コマンドは副産物として薄い。名前は
  インターフェース互換の自作として素の名前を使う
  (名前の約束の例外、dc・bc 等と同じ)。
  ls は COLUMNS を getenv で読めるようになった。
  QEMU シナリオ CF を追加

### 変更

- cat と head を OpenBSD 最新版の移植へ差し替えた
  (IwaC d6e62a3 追随、libc 0.15.0 据え置き)。
  cat は bin/cat/cat.c v1.34 (2022-02-09、
  以前は OpenBSD 4.6 の v1.19)、head は
  usr.bin/head/head.c v1.25 (2026-11-20、
  以前は v1.10。進捗記録等の rev 1.11 は誤り
  だった)。どちらも本体無改変で、libc への
  追加は無かった。man cat / man head を追加

- wc を OpenBSD 最新版 (v1.32、2024-09-11) の移植へ
  差し替えた (IwaC 1cd7404 追随、libc 0.15.0)。
  以前は OpenBSD 4.6 (v1.12) の移植に -m の文字数化を
  適応したものだったが、最新版は本体無改変で
  -m の文字数と iswspace の単語区切りを持つ。
  libc へ fdopen を追加し、sys/types.h が int64_t を
  見せるようにした

- リポジトリのディレクトリを役割で整理した
  (`doc/directory-layout-design.md`)。カーネルは
  `kernel/common/`・`kernel/arch/`・`kernel/boards/`、
  OS ユーザーランドは `userland/system/`、アプリは
  `userland/apps/` と `userland/karei/`・`userland/nami/`、
  テストは `tests/`、ビルドとイメージ生成の道具は
  `tools/`、man ページは `share/man/`。ビルド成果物は
  `build/riscv64/` に出る。ゲスト内の配置と振る舞いは
  変えていない

- 外部コマンドの起動を速くした。kfs の読みキャッシュを
  8 ブロック (32KB) から 32 ブロック (128KB) へ増やし、
  ELF ローダの読み刻みを 512 バイトから 4KB へ広げた
  (`ls` の read_at は約 180 回から約 23 回)。
  QEMU virt で `nils /`・`true`・`ls /` を交互に
  30 回ずつ測る計測を 2 組行い、中央値は `ls /` が
  14.7 / 15.4ms から 13.3 / 14.1ms、`true` が
  11.0 / 11.4ms から 10.3 / 10.8ms になった。
  カーネル BSS は約 100KB 増えるが、K210 ビルドでも
  ページプールは 1116 ページ (約 4.36MiB) 残る
- IwaC を d74c13b へ追随。コマンド類が IwaC 側で
  `examples/` から `userland/own/` (自前実装) と
  `userland/ports/` (OpenBSD 移植) へ分かれたのに合わせ、
  同梱ビルドのパス参照を更新し、ゲスト内の元ソースも
  `/usr/share/userland/own/` と `/usr/share/userland/ports/`
  へ分けて置く形にした (`examples/` は hello 系のみ)

- `/usr` を FAT 上の `KOSABA/` から、FAT 上の
  イメージ `KOSABA.IMG` の中身 (独自ファイルシステム
  kfs 1.0) へ替えた。読み専用で、`/usr` への
  書き込み・削除はできなくなった (更新はイメージ
  入れ替え)。名前は大文字小文字を区別し、8.3 別名
  (`.ELF` 等) は無くなった。モード・uid/gid・inode は
  実物になった。イメージが無い旧カードでは従来の
  FAT `KOSABA/` へ落とす。形式バージョンと
  カーネル版の組み合わせ表は doc/kosaba-fs-design.md。
  `man kfs` も追加

### 追加

- IwaC を 7238b3f (libc 0.14.0) へ追随。
  ロケールとワイド文字を実体化した。実装は
  C (US-ASCII) と C.UTF-8 の2つだけで、既定は
  C.UTF-8。setlocale / localeconv /
  nl_langinfo(CODESET)、mbrtowc / wcrtomb 等の
  変換、isw* 分類 (全角空白は iswspace) が
  本物になった。UTF-8 の復号・符号化は
  全17面 (絵文字・漢字拡張を含む) をカバーし、
  文字数は符号位置単位 (書記素クラスタの
  応用は後回し)。`wc -m` がバイト数でなく
  文字数を数えるようになった。man wc /
  setlocale / mbrtowc / iswspace を追加。
  設計は IwaC 側 doc/locale-design.md

- IwaC を 7a4a87d (libc 0.13.0 据え置き) へ追随。
  多倍長計算の段1として、`bc` を Web デモと
  Docker 版の同梱に追加 (`/usr/bin/`、元ソース、
  man、ライセンス文)。dc と同じ libc の核
  (`/usr/lib/bignum.c` の多倍長整数と
  `/usr/lib/decnum.c` の10進小数層) の利用者で、
  コマンドは副産物として薄い (C 風の文法、
  関数定義・再帰・配列・制御文、任意精度の
  10進小数と POSIX bc の scale 規則、
  ibase/obase)。`-l` 数学ライブラリ
  (s/c/a/l/e、j は無し) は bc 言語で書いた
  `bc.library` が正本で、コマンドは同じ本文を
  埋め込んで読むためファイル無しでも使える。
  正本は `/usr/share/bc.library` にも置いた。
  名前は言語互換で相互運用できる自作として
  素の名前を使う (名前の約束の例外、
  fgrep・gzip・diff・patch・tar・dc と同じ)。
  QEMU シナリオ CB を追加
- IwaC を d6fbf4c (libc 0.13.0) へ追随。多倍長計算の
  段0として、多倍長整数の核 (`/usr/lib/bignum.c`、
  `/usr/include/bignum.h`、基数 10^9 のリム) と
  10進小数の層 (`/usr/lib/decnum.c`、
  `/usr/include/decnum.h`、scale を保持し演算の
  scale 規則は POSIX bc の Operations) と `dc` を
  Web デモと Docker 版の同梱に追加 (`/usr/bin/`、元ソース、
  man、ライセンス文)。主成果物は libc 相当で OS 層でも
  使える核であり、コマンドは副産物として薄い
  (逆ポーランド式、四則・剰余・べき乗・平方根、
  レジスタと配列、マクロ、ibase/obase/scale)。
  名前は言語互換で相互運用できる自作として素の名前を使う
  (名前の約束の例外、fgrep・gzip・diff・patch・tar と同じ)。
  QEMU シナリオ CA を追加
- IwaC を 5315129 へ追随。decls.c の #include 化
  (src/decls.c を廃止し、src/iwac.h の extern 宣言を
  各断片が include する形。共有名前の定義から static
  を外し、Asari 形式に vare レコードを追加) を取り込んだ。
  仮定義が未定義シンボルに変わるため iwac の出力配置は
  変わりうる。素材を組み直し、QEMU virt で関係シナリオ
  (gzip・diff・patch・tar) を再検証した
- IwaC を 70837b5 (libc 0.12.0) へ追随。tar の段0として、
  tar 形式の読み書きの核 (`/usr/lib/tarcore.c`、
  `/usr/include/tarcore.h`、512 バイトブロック単位の
  ストリーミングで全体をメモリに載せない) と `tar` を
  Web デモと Docker 版の同梱に追加 (`/usr/bin/`、元ソース、
  man、ライセンス文)。主成果物は libc 相当で OS 層でも
  使える核であり、コマンドは副産物として薄い (書きは
  ustar のみ、読みは ustar と pax 拡張ヘッダ・GNU 形式の
  長い名前・base-256 まで。c/t/x、-f、-z、-v、-C、
  stdin/stdout、メンバー指定、モード文字/ハイフン両形式、
  -z 無指定でも gzip 自動判定、展開の安全規則。
  pax 書き出しや --exclude 等は段1以降・移植側)。
  gzip 連携は外部プロセス+パイプではなく、tar 核と
  gzip 核をライブラリの中で直接つなぐ BSD 系の形。
  名前は形式互換で相互運用できる自作として素の名前を使う
  (名前の約束の例外、fgrep・gzip・diff・patch と同じ)。
  QEMU シナリオ BZ を追加
- IwaC を 411e0ac (libc 0.11.0) へ追随。patch の段0として、
  パッチの解析と適用の核 (`/usr/lib/patchcore.c`、
  `/usr/include/patchcore.h`、ゼロコピー参照で返し
  ファイルシステムを知らない2段) と `patch` を
  Web デモと Docker 版の同梱に追加 (`/usr/bin/`、元ソース、
  man、ライセンス文)。主成果物は libc 相当で OS 層でも
  使える核であり、コマンドは副産物として薄い (unified /
  normal / git ヘッダの読み飛ばしと作成・削除判定 /
  offset 走査と fuzz / 逆適用 / パスの安全 / 失敗時に
  元を壊さない書き換え、終了ステータス 0・1・2。
  context / ed 形式や git rename 等は段1以降・移植側)。
  名前は形式互換で相互運用できる自作として素の名前を使う
  (名前の約束の例外、fgrep・gzip・diff と同じ)。QEMU
  シナリオ BY を追加
- IwaC を c244afc (libc 0.10.0) へ追随。diff の段0として、
  編集列を求める核 (`/usr/lib/diffseq.c`、
  `/usr/include/diffseq.h`、Myers の線形空間版で、intern
  した ID 列を受けて最小の編集列を返す) と `diff` を
  Web デモと Docker 版の同梱に追加 (`/usr/bin/`、元ソース、
  man、ライセンス文)。主成果物は libc 相当で OS 層でも
  使える核であり、コマンドは副産物として薄い (normal /
  unified `-u`・`-U n` / `-q` / `-a` / `-L` / stdin `-` /
  片方ディレクトリ / バイナリ判定 / 末尾改行なし、終了
  ステータス 0・1・2。`-r`・`-c`・`-e` 等は段1以降)。
  名前は形式互換で相互運用できる自作として素の名前を使う
  (名前の約束の例外、fgrep・gzip と同じ)。QEMU シナリオ
  BX を追加
- IwaC を 615ec1c (libc 0.9.0) へ追随。圧縮・伸長の
  段1として、DEFLATE 圧縮 (固定 Huffman ブロックと
  無圧縮ブロックの逃げ道) と gzip 包みの書き出しを
  核 (`/usr/lib/deflate.c`) に追加し、`gzip` を
  Web デモと Docker 版の同梱に追加 (`/usr/bin/`、
  man、ライセンス文)。主成果物は libc 相当で
  OS 層でも使える核であり、コマンドは副産物として
  薄い (オプションは -c -d -f -k -t のみ、圧縮
  レベルは持たない)。圧縮率は追い込んでおらず、
  調整点と実測の物差しは IwaC 側の設計メモと
  test/deflate-measure.py に残した。動的 Huffman
  と zlib 形式は段2
- IwaC を 45fee3a (libc 0.8.0) へ追随。圧縮・伸長の
  段0として、DEFLATE / gzip 伸長の核
  (`/usr/lib/deflate.c`、`/usr/include/deflate.h`) と
  `gunzip` / `zcat` を Web デモと Docker 版の同梱に
  追加 (`/usr/bin/`、元ソース、man、ライセンス文)。
  主成果物は libc 相当で OS 層でも使える核であり、
  コマンドは副産物として薄い (オプションは
  -c -d -f -k -t のみ)。圧縮と zlib 形式は段1以降。
  名前は gzip 形式互換で相互運用できる自作として
  素の名前を使う (名前の約束の例外)
- IwaC を 6d5a1b9 (libc 0.7.0) へ追随。Web デモと
  Docker 版の同梱に `cp` / `mv` / `rm` / `mkdir` /
  `rmdir` (OpenBSD bin/ の移植) を追加 (`/usr/bin/`、
  元ソース、man、ライセンス文)。割り切りは rename が
  コピー+unlink、ディレクトリの移動は EXDEV 経由で
  mv 内蔵の cp+rm 経路、`cp -p` はモードのみ。
  libc の `lib/file.c` と `sys/mount.h` / `sys/time.h` /
  `sys/wait.h` を `/usr/include/`・`/usr/lib/` に配置。
  Nish 組み込みの `rm` / `mkdir` / `rmdir` は名前の
  約束 (素の名前=本物の移植、ni*=Nish 組み込み) に
  沿って `nirm` / `nimkdir` / `nirmdir` へ改名した
  (素の名前は外部版が解決される)
- バージョン管理の方針を `doc/versioning.md` に
  まとめた。自作ユーザーランドは基本 OS バージョンに
  含め、単独で進化する karei / smfplay / nami だけ
  独自バージョンを持つ形 (開始版は全部 0.1.0、
  `--version` で「名前 版」を表示)

- Web デモと Docker 版の同梱に `od` (OpenBSD hexdump
  一式の移植) と `kod` (バイト列ダンプの自前実装) を
  追加 (`/usr/bin/`、元ソース、man、ライセンス文)。
  IwaC は afc50fd (libc 0.3.0) へ追随。名前の約束
  (素の名前=本物の移植、k*=自作の別実装、ni*=Nish
  組み込み) を案内に明記
- IwaC を cdebe6b (libc 0.4.0) へ追随。printf の
  浮動小数点変換 (%f %e %g %a) が入り、同梱コマンドの
  リンクへ `fmt_float.c` を追加 (`/usr/lib/` にも配置)。
  `od` の浮動小数点形式も正しく出るようになった
- IwaC を 0f8bd8d (libc 0.5.0) へ追随。Web デモと
  Docker 版の同梱に `kill` (OpenBSD bin/kill の移植) を
  追加 (`/usr/bin/kill`、元ソース、man、ライセンス文)。
  対象は PID で、素の `kill` は外部版が解決される
  (Nish 内蔵は `nikill`)。libc の signal/kill/raise と
  getpid/getppid が入り、`lib/signal.c` を `/usr/lib/` に
  配置
- IwaC を dd145fa (libc 0.6.0) へ追随。Web デモと
  Docker 版の同梱に `ktime` (コマンドの実時間を測る
  自前実装) を追加し、`time` は同じ実体を生成時に
  複製した別名として置いた (`/usr/bin/`、元ソース、
  man、ライセンス表記)。表示は BSD 風1行と `-p`
  形式で、user/sys は常に 0.00。libc に
  clock_gettime が入った

### 変更

- PID の上限をパラメータ化。既定値は BSD 系
  (OpenBSD / FreeBSD の PID_MAX) と同じ 99999 で、
  ビルド時の環境変数 `KOSABA_PID_MAX` で変えられる。
  上限に達したら 1 へ戻って空いている番号を探し
  (使用中の PID は飛ばす)、終わった番号は一周後に
  再利用される。従来は単調増加で再利用しなかった

## 0.3.0 - 2026-12-19

Ctrl-C / シグナルと PID の導入を受けて真ん中を上げた。
前面プログラムを止める手段と、実行単位を指す番号が
揃った版。

### 追加

- PID: 実行単位ごとに単調増加・再利用なしの PID を
  割り当てるようになった (getty が 1、常駐と Nish と
  前面コマンドと背景ジョブは起動した順)。getpid (83)
  と PID 指定の kill (84) を追加し、`ps` に PID と
  親 PID、`jobs` に PID が出る。`nikill` は素の数字を
  PID 指定、`%N` をジョブ番号指定として受ける
  (job_kill 23 のジョブ番号指定は互換として残る)。
  `man ps` を追加。fork / wait は次段

- Ctrl-C とシグナル: 前面プログラムを Ctrl-C で止められる
  ようになった。SIGINT / SIGKILL / SIGTERM の3つを持ち、
  既定 / 無視 / 捕捉 (保留 + 待ちの -4 EINTR) を実行単位
  ごとに設定できる (sig_disposition 28、console_mode 29、
  job_kill 23 の a1 拡張)。raw モードでは Ctrl-C が文字
  として届く。Nish はプロンプトで Ctrl-C が行キャンセルに
  なり、組み込み `nikill [-INT|-TERM|-KILL] <番号>` で
  ジョブへシグナルを送れる。`man signal` を追加。
  オーディオを開いたプログラムが閉じずに終わっても
  カーネルが止めるようになった

- Web デモと Docker 版の同梱に固定文字列検索 `fgrep`
  (自前実装) を追加 (`/usr/bin/`、元ソース、man、
  表記)。IwaC は 204da25 へ追随

- Web デモと Docker 版の同梱に OpenBSD 移植の小物
  `echo` / `tee` / `tr` / `cut` / `uniq` / `true` / `false`
  を追加 (`/usr/bin/`、元ソース、man、ライセンス文)。
  IwaC は 715cd3f (libc 0.2.0) へ追随
- Web デモと Docker 版に tako + Microsoft BASIC を同梱:
  `/usr/bin/tako` (自作 6502 エミュレータ) と
  `/usr/share/tako/basic.bin` (mist64/msbasic)、
  `man tako`、ライセンス表記
  (`/usr/share/licenses/tako.txt`)。起動は
  `tako /usr/share/tako/basic.bin`、終了は ESC
- KosabaOS のロゴ: 直線の K の開いた所に縞模様の抽象サバが
  入る形。正本は `assets/logo.svg`、単色版
  `assets/logo-mono.svg`、PNG は `assets/logo-*.png`。
  トップ README 冒頭と Web デモの header / favicon に表示

### 変更

- Nish 組み込み `kill` を `nikill` へ改名。素の `kill` は
  外部版コマンドの名前として空け、組み込みは
  `nils` / `nicat` / `niecho` と同じ ni 接頭辞にした
- Web デモ (Pages) のビルド番号が `build.1` になっていた
  問題を修正。Actions の checkout が浅いクローンで
  コミット総数が1になっていたため、全履歴を取る形にした
- Nish 組み込み `echo` を `niecho` へ改名。素の `echo` は
  外部版 (OpenBSD 移植) が解決し、パイプの段にも書ける。
  `nils` / `nicat` と同じ ni 接頭辞の形
- 起動時の ASCII アートを K ロゴの形へ差し替え:
  直線の K の開いた所に縞模様の抽象サバが入る
  9 行の表示で、右に KosabaOS の文字を添えた
- Nish の job 終了表示を既定で出さない形へ変更。
  前面実行とパイプラインの正常終了は静かになり、
  確認したいときは `nish -v` か `set -v` で出す。
  終了ステータスが 0 でない場合と背景ジョブの
  完了通知は従来どおり出る

## 0.2.0 - 2026-12-18

0.1.0 (2026-12-15) 以降の機能追加をまとめて真ん中を
上げた。ビルド番号の自動表示もこの版から。

### 追加

- パイプ段0: syscall 67 `pipe` と、Nish の2段
  パイプライン (`cat hello.txt | wc` の形)。リダイレクト
  との併用、背景実行、終了ステータスは最後の段。
  `man pipe` と `/test/pipetest` も追加 (main 6f78132)
- Docker 版を main へ: clone して `docker build` /
  `docker run --rm -it kosabaos` で Nish プロンプトへ
  直行する。`/mnt/sd` はボリュームで永続化できる
  (main cb0894c、builder の libc6-dev 修正 e3a0f82)
- Web デモと Docker 版に IwaC と OpenBSD 移植
  ユーティリティを同梱: `/usr/bin/iwac`、wc / cat /
  head / tail / ls、libc のヘッダとソース、サンプルと
  元ソース、`/usr/share/licenses/` のライセンス文、
  `man iwac` / `man ls`。同梱の一覧とライセンスの場所は
  デモページ、README、起動時の1行で案内する
  (main f69f030、ls は 0833215)
- ビルド番号の自動表示: `0.2.0+build.<N> (<ハッシュ>)`。
  rootfs の `VERSION.TXT` にも `build:` 行が入る

### 変更

- Nish の組み込み `ls` / `cat` を `nils` / `nicat` へ
  改名。素の `ls` / `cat` は外部版 (OpenBSD 移植) が
  普段の顔になり、組み込みはディスク無しのときの
  最低限の手段として残る。パイプ内だけ外部、という
  場合分けは無くなった (main 2776c4c)
- 同梱 IwaC の追随: cat の malloc 失敗とゲスト iwac
  生成物の fault、終了ステータスが printf の戻り文字数
  になる不具合が直った版へ (main 3f7838b、7073fa2)
- fts の遅延構築が入った IwaC へ追随し、`ls /` が
  約1秒から約0.02秒になった (main 5bef05e)

## 0.1.0 - 2026-12-15

最初の番号。起動表示と `uname` が
`KosabaOS 0.1.0 (<ハッシュ>)` の形になり、rootfs の
`VERSION.TXT` にも番号が入るようになった。

この時点の到達点の主なもの: 実機 K210 と QEMU virt の
両対応、Nish (リダイレクト、ジョブ、実行ビット、
sh 風の裸実行)、rootfs 段1 (固定マウント表、LFN 読み、
`/usr` と man)、名前空間の Unix 化 (`/mnt/sd`、`/etc`、
`/tmp`)、起動ロゴ、`/dev` 段1、WM 段2 と Wasm 仮想
ディスプレイ、paint、stat / chmod、匿名 mmap、
オーディオと nami の実時間再生、ホストブリッジ、
ブラウザで動く Web デモ (GitHub Pages)。

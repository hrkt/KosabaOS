# ファイルロックと読み書き両用オープンの設計メモ

2026-12-26 設計メモ。同日 11:35 JST にユーザーが
「この内容でよいので、document に残してから、
実装進めて」と承認し、9 節の確認点 9 件は
メモの提案どおりで確定した。段0 (実体・OFD +
open_ex + fsync + ftruncate) と段1 (flock) を
実装し、段0・段1とも main へ入れた (2026-12-26)。
段2 (kfs 書き) は独立で今回はやらない。
実装の境界仕様の正本は doc/syscalls.md の
「ファイル管理の続き 2 (86〜89)」の節。
mmap 共有は別途考える話として切り分ける
（doc/mmap-shared-inventory.md）。

きっかけ: Berkeley DB 1.85 が iwac でコンパイル通過
31/31 になり、実行側の壁として、既存ファイルの
O_RDWR オープン、O_SHLOCK / O_EXLOCK、fsync の実態、
ftruncate 縮小が残った。ユーザーの決定は
「ファイルのロックだの追加書きは、システムコール
追加して OS レベルでちゃんとやろう。かつ、先に
kfs 側の書きもやっておいたほうがいいなら、そう
しよう」（2026-12-26）。

## 0. 先に結論

- 新規 syscall を 4 本足す案を推す。
  86 `open_ex`、87 `flock`、88 `fsync`、
  89 `ftruncate`。既存 open（4）と create（9）は
  互換のため残す。
- 土台として、fd の写し方式をやめ、
  「開いたファイルの実体」と「オープンごとの状態
  （open file description、以下 OFD）」を分ける。
  ロック、追加書き、dup2 での位置共有、FAT の
  dirty 担当、別々に開いた fd 間の大きさの一致は、
  どれもこの土台の上に乗る。
- ロックは POSIX fcntl ロックではなく BSD flock
  形にする。BDB が使う O_SHLOCK / O_EXLOCK は
  flock の約束であり、保持単位も OFD で素直に
  表せる。
- **kfs 書き（段1）は先にやらない。**
  BDB のデータファイルは当面 /mnt/sd（FAT）に置く。
  試験用には RAM FS の /tmp も使える。/usr は
  システムイメージとして読み専用のままにする。
  kfs 書きは、ここで決める VFS 操作の約束を
  実装する相手として後から足すほうが、作業が
  重ならない（7 節）。

参照仕様: POSIX open / write / fsync / ftruncate
（IEEE Std 1003.1）の各節。O_SHLOCK / O_EXLOCK と
flock は POSIX に無い BSD 拡張なので、意味づけは
BSD の公開仕様（flock の共有・排他・OFD 単位の
保持）を基準にする。BDB ソースの確認は意図的な
移植対象の範囲で行った。仕様外の判断は
「自前判断」と明記する。

## 1. 現状の実物

### syscall と fd

- open（4）は a0 = パス、a1 = アクセス方式
  （0 読み、1 書き、2 両用）。通常ファイルは
  読み専用だけを受け、書き専用・両用は
  デバイスだけ（doc/syscalls.md、trap.c の
  SYS_OPEN）。
- create（9）は a1 = 0 切り捨て、1 中身を保って
  書き込み用。位置は先頭からで、追記は
  lseek で末尾へ寄せてから書く約束。
- fd は段（exec の深さ＋ジョブ、VM_LEVELS = 21）
  ごとに最大 8 本、ファイル用は実質 5 本。
  fd_entry が vnode の写し、位置、writable、
  access を丸ごと持つ。dup2 と標準 fd の
  引き継ぎは複写で、位置は共有されない。
  FAT の目録書き戻し担当は複製時に移す
  （fd_copy_entry が複製元の dirty を落とす）。
- パイプだけが例外で、実体＋参照数を持つ。
  待ちは文脈を ecall の位置で退避し、再開時に
  syscall をやり直す形（pipe_wait_block）。
  ロック待ちもこの作法に乗せられる。
- 開いているファイルの照合は vfs_same_file
  （同じマウントで ino 一致）。unlink は
  開いているファイルを消せないので、ino の
  再利用と開いたままの実体が混ざる経路は
  現行でも塞がれている。

### VFS と相手ごと

- vfs_ops は lookup / readdir / create / unlink /
  mkdir / rmdir / chmod / read / write /
  close_write。create の引数は append の真偽だけ。
- RAM FS: 実体は fs_file 表の項で、大きさは
  実体が持つ。読み側は実体の現在の大きさを
  映す特別扱いが trap.c にある。
- FAT: データ本体はその場で SD へ書き、目録項
  （大きさ・先頭クラスタ・時刻）と FAT
  キャッシュと FSInfo の確定は close 時
  （fat_close_write）。開いた状態（fat_file）は
  fd の写しの中にある。同じファイルを別々に
  書くと、大きさ・鎖の末尾・容量の写しが
  食い違う。
- kfs: /usr、読み専用。書き込み系の操作は
  全部空欄で -1。マウントには読み専用の旗が
  ある。
- blkdev には flush の口が無い。fsync で
  保証できるのは「カーネルが書き込みを
  デバイスへ出した」までで、SD カード内部の
  キャッシュまでは届かない。

### libc 側（IwaC、固定版 1761f2e で確認）

- open は O_CREAT の有無で create（9）と
  open（4、読み専用）へ振り分ける。O_RDWR の
  意味は落ち、O_CREAT 付き既存ファイルは
  O_APPEND のときだけ中身が残る。O_EXCL は
  stat での事前確認で、原子性は無い。
- O_SHLOCK / O_EXLOCK は ENOSYS で失敗させる
  （黙って無視しない、は正しい現状）。
- fsync は no-op で常に成功。ftruncate は
  伸長のみで、縮小は ENOSYS。
- errno に EAGAIN / EWOULDBLOCK と EROFS が
  まだ無い。

### BDB の使い方

- dbopen は flags をそのまま各 open へ渡す。
  受ける旗は O_CREAT / O_EXCL / O_EXLOCK /
  O_NONBLOCK / O_RDONLY / O_RDWR / O_SHLOCK /
  O_TRUNC。ロック旗は利用者が付ける形で、
  BDB 自体は flock を呼ばない。保持期間は
  DB を開いている間ずっとで、close で終わる。
- hash / btree は O_RDONLY か O_RDWR。
  O_WRONLY は受け付けない。既存 DB は中身を
  保って読み書きし、作成は O_CREAT | O_RDWR。
- mpool_sync は dirty ページを全部書いてから
  fsync する。recno の close は元データ
  ファイルへ書き戻してから ftruncate で
  切り詰める。

## 2. 土台: 実体と OFD の分離

ロックだけを後付けすると、fd の写し方式の
食い違い（位置、大きさ、dirty 担当）が
そのまま残る。先に土台を分ける。

- **ファイル実体**（file entity）: 同じ
  ファイルを開いている間だけ生きる表の項。
  マウント＋ino で同定し、参照数を持つ。
  相手ごとの開いた状態（FAT の fat_file、
  RAM の fs_file への参照、kfs の inode 番号）と
  現在の大きさ、ロック状態を持つ。
  表の大きさは自前判断で、例えば 64 件。
  満杯なら open は失敗する（-ENOMEM 相当）。
- **OFD**: open 1 回ごとの状態。実体への参照、
  アクセス方式、読み書き位置、O_APPEND の旗、
  ロック保持の単位。fd は OFD への参照を持つ。
- dup2 と標準 fd の引き継ぎは OFD の参照数を
  増やすだけにする。これで位置が共有される
  ようになり、POSIX の dup の約束に揃う。
  従来「位置は共有されない」前提のプログラムが
  あるかは実装時にシナリオで確かめる。
- close は OFD の参照を減らし、最後の参照で
  ロック解放と書き込みの締め（FAT 目録確定）
  を行う。段・ジョブの終了時後始末
  （clear_fds）も同じ経路を通すので、
  Ctrl-C や保護違反で終わっても解放される。
- 別々に開いた OFD は位置を共有しないが、
  実体の大きさと FAT の鎖状態は共有する。
  片方が伸ばした分は、もう片方の読み・
  lseek 末尾・fstat に即座に見える。
- exec の子は従来どおり標準 fd だけを引き継ぐ。
  引き継いだ OFD のロックは子と親で共有され、
  親が凍結している間も保持は続く。
  FD_CLOEXEC の実クローズは別の残りで、
  このメモでは扱わない。

vfs_ops への追加は、相手ごとに次の形を推す。

- `open_ex(mnt, rel, flags, mode, out)`:
  存在確認・作成・切り捨て・排他を相手の
  中で一括して行い、実体材料（vnode）を返す。
  既存 create はこの上に載せ替える。
- `sync(vn)`: 書き込みの確定。FAT は
  fat_close_write の中身（FAT キャッシュ →
  目録項 → FSInfo）。close 時の締めも同じ
  ものを呼ぶ。
- `truncate(vn, length)`: 伸縮。4 節。

## 3. open_ex（86）と追加書き

既存 open（4）に引数を足す案は、a2 以降が
不定値の既存呼び出しと区別できないので採らない。
create（9）の拡張も、読み専用・両用・ロックを
載せると意味が濁る。新規番号で一本化する。

```
86 open_ex  a0 = パス、a1 = flags、a2 = mode
            戻り値 fd（3 以上）/ 負の errno
```

flags はカーネル側のビット列で、libc の
O_* 値とは別に決める（libc が写す）。
案: 下位 2 ビットがアクセス方式
（0 読み、1 書き、2 両用。既存 open と同じ値）、
続いて CREAT、EXCL、TRUNC、APPEND、
SHLOCK、EXLOCK、NONBLOCK。

意味づけ（POSIX open 基準）:

- アクセス方式は通常ファイルにも許す。
  読みは access != 1、書きは access != 0 の
  ときだけ。逆向きは -EBADF 相当。
  writable の真偽は access から導く形に寄せる。
- 無いファイルは、CREAT があれば作る
  （mode は RAM FS では実モード、FAT では
  実行ビット判定に影響しない範囲で受ける。
  既存ファイルの mode は変えない）。
  CREAT が無ければ -ENOENT。
- CREAT | EXCL は既存なら -EEXIST。
  存在確認と作成はカーネルの 1 回の呼び出し
  の中で行うので、走者間の競合でも原子的に
  なる（syscall の中では走者が切り替わらない
  前提。実装時に確かめる）。
- TRUNC は書き・両用のときだけ受け、長さを
  0 にする。読み専用との組み合わせは POSIX
  では未定義なので、自前判断で -EINVAL にし、
  黙って切り捨てない。
- EXCL 単独（CREAT 無し）も POSIX では
  意味が定まらない。自前判断で -EINVAL。
- ディレクトリは -EISDIR。読み専用マウント
  （kfs の /usr）への書き・両用・CREAT・
  TRUNC は -EROFS 相当。デバイスは従来どおり
  アクセス方式だけを受け、CREAT 等は -EINVAL。
- SHLOCK と EXLOCK の同時指定は -EINVAL。
  ロックの取得は 5 節。NONBLOCK はロック
  待ちにだけ効き、通常ファイルの読み書きは
  従来どおり待たない。
- 順序: 存在確認・作成 → ロック取得 →
  TRUNC。ロック待ちで中断しても、既存の
  中身は切り捨てられていない。作成した
  空ファイルが残るのは POSIX の open 失敗時と
  同じ扱いとする。

追加書き（APPEND）:

- OFD に旗を持ち、write / writev のたびに、
  書き始める直前に位置を実体の現在の末尾へ
  寄せる。open 時や lseek 時ではない。
- 1 回の write / writev の中では位置の決定と
  書き込みを割り込まれずに行う。部分書き込みで
  戻った場合、次の write で改めて末尾へ寄せる。
- 読み位置は同じ OFD の位置を共有する
  （POSIX どおり）。lseek は位置を動かせるが、
  次の書き込みで末尾へ戻る。
- Nish の `>>` と libc の O_APPEND はこの形へ
  寄せ、従来の「create の append 形＋lseek」は
  互換として残す。

libc 境界: libc open は O_* をカーネル flags へ
写して open_ex を 1 回呼ぶ形にし、stat での
事前確認と create / open の振り分けをやめる。
mode と umask の扱いは libc に残すが、
作成と mode 付けの原子性が要る場合は
カーネルへ mode を渡す形（a2）を正とする。

## 4. fsync（88）と ftruncate（89）

```
88 fsync      a0 = fd        戻り値 0 / 負の errno
89 ftruncate  a0 = fd、a1 = 長さ（符号付き 64 ビット）
              戻り値 0 / 負の errno
```

fsync:

- 対象は通常ファイルの fd。実体の sync 操作を
  呼ぶ。FAT はデータ本体（書き込み時に SD へ
  出し済み）に加え、FAT キャッシュ、目録項
  （大きさ・先頭クラスタ・時刻）、FSInfo を
  この時点で確定する。fat_close_write を
  「締め」から「確定」へ読み替え、close 時も
  同じものを呼ぶ。確定後も fd は開いたままで、
  続きの書き込みは dirty を立て直す。
- RAM FS は揮発なので、成功を返すだけ。
  kfs 読み専用も、読み fd への fsync は
  成功とする（自前判断。BDB は両用で開く）。
- デバイス・パイプ・コンソールは -EINVAL。
  閉じた fd は -EBADF。
- 保証範囲は「カーネルがデバイスへ書き込みを
  出し終えた」まで。blkdev に flush が無いので、
  SD カード内部キャッシュの電源断保証は
  約束しない。flush の口は kfs 段3 の
  クラッシュ耐性と一緒に決める。
- libc fsync は syscall 88 を呼ぶ形にし、
  no-op の約束をやめる。

ftruncate:

- 書き・両用の fd だけ受ける。読み専用は
  -EINVAL、負の長さは -EINVAL。
- 伸長は間を 0 で埋める（現行 libc の形を
  カーネルへ移す）。縮小は鎖を切り詰める。
  RAM FS はブロック鎖の切り詰めと、残る
  ブロックの末尾ゼロ埋め（再伸長で古い中身が
  見えないため）。FAT はクラスタ鎖の切り詰めと
  解放、残るクラスタの末尾ゼロ埋め。
- FAT の縮小は、目録項の大きさを先に確定して
  から鎖を解放する順序にする。途中で電源が
  落ちても、目録が解放済みクラスタを指す形に
  ならない（漏れたクラスタは fsck 相当で
  回収する側に寄せる）。つまり ftruncate 縮小は
  メタデータ確定を伴う操作として扱う。
- 他の OFD の位置は動かさない。末尾より後ろの
  位置からの読みは終端（0 バイト）、書きは
  間を 0 で埋めて伸ばす現行の意味づけのまま。
  APPEND の OFD は次の書き込みで新しい末尾へ
  寄る。
- libc ftruncate は syscall 89 を呼ぶ形にし、
  位置の保存・復元をやめる（POSIX でも
  位置は変わらない）。

## 5. ファイルロック（flock 形）

```
87 flock  a0 = fd、a1 = op
          戻り値 0 / 負の errno
          op: 1 = 共有、2 = 排他、8 = 解放、
              4 = 待たない（組み合わせ可）
```

op の値は BSD flock の並びに合わせるか、
カーネル独自にするかは実装時に決める。
libc が写すので、どちらでも境界は閉じる。

意味づけ（BSD flock 基準）:

- ロックは実体に対して、OFD 単位で保持する。
  共有同士は両立し、排他は共有・排他どちらとも
  両立しない。同じ OFD からの再取得は
  変換として扱う（共有→排他、排他→共有、
  同じ種類の再取得は成功）。
- 別々に開いた OFD は、同じ走者の中でも
  競合する。dup2 で複製した fd は同じ OFD
  なので競合しない。
- 解放は、明示の op = 解放、OFD の最後の
  参照の close、段・ジョブの終了時後始末の
  どれでも起きる。Ctrl-C（SIGINT 既定）や
  保護違反で終わる場合も後始末経路を通す。
- ロックは助言的（advisory）で、ロックして
  いない OFD の読み書き自体は止めない。
  BDB の排他は、開く側が全員ロック旗を
  付けることで成立する。強制ロックにすると
  シェルのリダイレクトや cp が突然失敗する
  形になるので採らない。
- open_ex の SHLOCK / EXLOCK は、fd が
  利用者に見える前に取得する。取得できなければ
  fd は返らない。

競合時の振る舞い:

- 既定は待つ。パイプ待ちと同じ作法で、
  文脈を ecall の位置で退避して他の走者へ
  番を回し、解放で起こして syscall を
  やり直す。待ち状態は走者ごとに 1 つ
  （前面用とジョブ用に、pipe_wait と並べて
  lock_wait を持つ）。
- 待たない指定（flock の op のビット、
  open_ex の NONBLOCK）では即座に
  -EWOULDBLOCK 相当を返す。libc は
  EAGAIN / EWOULDBLOCK を足して写す。
- 捕捉設定のシグナルが待ち中に来たら
  -EINTR（既存の -4 と同じ値）で戻る。
  マスク中の保留では起きない。既定動作の
  シグナルは走者を終わらせ、保持していた
  ロックは後始末で解放される。
- 公平さは約束しない。解放で待ち手全員を
  起こし、最初に走った者が取る（パイプ待ちと
  同じ割り切り）。
- 自分自身との競合（同じ走者が排他保持中に
  別 OFD で排他を待つ、凍結した親が保持中に
  exec の子が待つ）は、待つと永久に進まない。
  flock の仕様に死活検出は無いが、KosabaOS の
  段の形では検出できる。自前判断の候補として、
  同じ走者・祖先段が保持している場合は
  -EDEADLK 相当を返す案を置く（確認点）。

POSIX fcntl ロック（F_SETLK 等）は採らない。
保持単位がプロセスで、どれか 1 つの fd を
閉じると全部外れる約束は、OFD 単位の現行の
形と合わず、BDB も使っていない。将来
fcntl ロックが要る移植が出たら、flock との
相互作用を含めて別に設計する。

## 6. syscall 番号とエラー表現

- 番号は意味のブロックで割り当てる流儀
  （doc/syscalls.md）。ファイル関係の
  60 番台は 62 / 63（symlink 予約）、
  66（cred 予約）以外埋まっており、
  70 番台は表示予約、80〜85 はプロセス関係。
  空きは 86 以降なので、86〜89 を
  「ファイル管理の続き 2」として置く。
  実装時は doc/syscalls.md へ先に追記して
  番号を確保する。
- 新規 4 本のエラーは負の errno で返す
  （-ENOENT、-EEXIST、-EISDIR、-EINVAL、
  -EBADF、-EROFS、-EWOULDBLOCK、-ENOSPC、
  -EIO）。既存 syscall の「失敗は -1」は
  変えない。-EINTR は既存の -4 と一致する。
  errno の数値は libc の並びに合わせ、
  カーネル側にも同じ表を置く。
- libc へ渡す境界の仕様:
  - open: O_* → カーネル flags の写し、
    mode の受け渡し、負の戻り値を errno へ。
    O_SHLOCK / O_EXLOCK の ENOSYS をやめる。
  - flock: sys/file.h に LOCK_* と宣言を足し、
    syscall 87 へ写す。
  - fsync / ftruncate: syscall 88 / 89 へ写す。
  - errno.h に EAGAIN / EWOULDBLOCK / EROFS /
    EDEADLK（採る場合）を足す。
  - man open / flock / fsync / ftruncate を
    同じ変更で更新し、助言的ロックであること、
    fsync の保証範囲を明記する。

## 7. kfs 書きを先にするかどうか

結論は「先にしない」。判断材料は次のとおり。

kfs 書き（段1）の実物（doc/kosaba-fs-design.md
6 節）: create / write / unlink / mkdir /
rmdir / 切り捨て、書き込み先の決定
（/home のようなデータ用イメージか /usr 自身か）、
ホスト側 fsck、劣化対策（noatime、メタデータ
集約、割り当て巡回）、blkdev 書き込み計測まで
含む中〜大の作業で、クラッシュ耐性は
段 A（無し）から段 B（順序の約束）まで。
ログは段3。

- BDB の前提にはならない。DB ファイルは
  /mnt/sd（FAT、書き込み実績あり）に置ける。
  名前は 8.3 の範囲で付ける。試験や一時 DB は
  RAM FS の /tmp で足りる。/usr はシステム
  イメージで、DB の置き場ではない。
- kfs を先に書いても、open_ex・ロック・
  fsync・ftruncate の syscall と OFD の土台は
  別に要る。逆に土台と VFS 操作の約束
  （open_ex / sync / truncate）を先に決めれば、
  kfs 段1 はその約束を実装する相手として
  独立に進められる。順序を逆にすると、
  kfs 側の都合で約束が歪むか、FAT 側で
  作り直しになる。
- 耐性の面でも、kfs 段1（段 A / B）は
  現行 FAT と同水準で、BDB の fsync の
  約束を強くはしない。強くするのは段3の
  ログと blkdev flush で、これは BDB 実行の
  前提ではない。
- 触る場所が重なる（trap.c、vfs.h / vfs.c）。
  並行に進めると競合するので、直列にする
  なら BDB 側を先にするほうが、動くものが
  早く出る。

例外は、書き込み可能な永続領域そのものが
目的の場合（/home を置きたい、FAT の 8.3 や
書き込み偏りを避けたい）で、その場合は
kfs 段1 を独立の段として起こす。BDB は
その後、/home 上でも同じ syscall で動く。

## 8. 段の分け方と順序の提案

### 段0: 実体と OFD、open_ex、fsync、ftruncate

- ファイル実体表と OFD を入れ、fd の写し方式を
  置き換える。dup2 の位置共有、別々に開いた
  fd 間の大きさ一致がここで揃う。
- syscall 86 open_ex、88 fsync、89 ftruncate。
  既存 open（4）/ create（9）は内部で
  同じ経路へ寄せ、見え方は変えない。
- libc open / fsync / ftruncate の追随。
- 動くようになるもの: 既存 DB の O_RDWR
  オープン、O_CREAT で消えない作成、追加書き、
  fsync の実体、recno の切り詰め。
  単独走者なら hash / btree / recno が
  データベースとして動く見込み（リンク側の
  材料は IwaC 側）。
- 規模感: カーネル 400〜700 行
  （実体・OFD の置き換えが主）、libc 100 行前後。

### 段1: ロック

- syscall 87 flock、open_ex の SHLOCK /
  EXLOCK / NONBLOCK、ロック待ちと起床、
  終了時解放。
- libc flock と open のロック旗の追随。
- 動くようになるもの: 複数走者が同じ DB を
  開く場合の排他。O_EXLOCK で開いた DB は、
  もう一方の O_EXLOCK / O_SHLOCK オープンが
  待つか、NONBLOCK なら EWOULDBLOCK で
  失敗する。
- 規模感: カーネル 200〜350 行、libc 50 行前後。

### 段2: kfs 書き（独立）

- doc/kosaba-fs-design.md の段1を、段0で
  決めた VFS 操作の約束の実装として行う。
  書き込み先（データ用イメージとマウント点）、
  fsck、劣化対策の判断はその段の設計で。
- BDB とは独立。/home ができれば DB の
  置き場の選択肢が増えるだけ。

テストの形: ゲストテストに、O_RDWR で
書いて読み直す、O_CREAT | O_EXCL の競合、
O_APPEND の末尾寄せ（lseek 後も）、
fsync 後に close せず別 fd で読み直す、
ftruncate 縮小と再伸長で古い中身が見えない、
ジョブ間で排他ロックが競合し解放で進む、
NONBLOCK が EWOULDBLOCK、Ctrl-C で
保持側が終わると解放される、を足す。
QEMU シナリオ追加。FAT 上の確認は SD
イメージ付きシナリオで。K210 はビルドまで、
実機は未確認として分ける。

## 9. 確認点と仮説

確認点（決めてほしいこと）:

1. 順序は段0（open_ex 等）→ 段1（ロック）→
   kfs 書き独立、でよいか。kfs 書きを先に
   する理由（/home が欲しい等）があれば
   そちらを優先する。
2. BDB のデータファイルの置き場は当面
   /mnt/sd（FAT）でよいか。/usr は読み専用の
   まま、でよいか。
3. ロックは flock 形（OFD 単位、助言的）で
   よいか。fcntl ロックは作らない。
4. 競合時は既定で待つ形でよいか
   （NONBLOCK 指定時だけ即時失敗）。
5. 自分自身・凍結した親との競合を
   EDEADLK 相当で失敗させるか、仕様どおり
   待ち続ける形にするか。
6. 新規 syscall のエラーは負の errno で
   返す形でよいか（既存の -1 は変えない）。
7. EXCL 単独と読み専用 TRUNC は EINVAL で
   失敗させる形でよいか。
8. fsync の保証は「デバイスへ出し終えた」
   までとし、SD 内部キャッシュの電源断保証は
   約束しない形でよいか。
9. ftruncate 縮小はメタデータ確定を伴う
   （目録先行）形でよいか。遅延確定にすると
   電源断で目録が解放済み鎖を指す。

仮説（実測で確かめること）:

- 段0までで BDB が単独走者で動く見込みだが、
  リンク・実行の実測はまだ無い。別の壁が
  出る可能性がある。
- syscall の中では走者が切り替わらない前提で
  O_CREAT | O_EXCL と追加書きの原子性を
  約束する。タイマ割り込みの扱いを実装時に
  確かめる。
- dup2 の位置共有化で壊れる既存プログラムは
  無い見込み。シナリオ全実行で確かめる。
- 実体表 64 件で足りる見込み。fd の上限
  （段ごと 8 本 × 21 段）から逆算すると
  理論上は超えうるので、満杯時の失敗を
  明記して様子を見る。

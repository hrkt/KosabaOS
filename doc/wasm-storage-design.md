# Web デモのファイル入出力・ブラウザ永続化 設計メモ

2026-12-28 作成。公開 Web デモ（RISC-V `/riscv64/`・Arm64 `/arm64/`）で、ユーザーがデモ上で書いたソースコードや生成物をリロード後もブラウザ側に残し、PC とのファイル出し入れも行えるようにするための設計検討。

関連メモ:
- `doc/wasm-demo-design.md`（RISC-V Wasm デモの全体設計）
- `doc/sd-design.md` / `doc/sd-write-design.md`（FAT32 とブロックデバイス）
- `doc/host-bridge-design.md`（ホストブリッジ `KHB1`）

---

## 1. 狙いと要件

1. **リロード耐性（ブラウザ内永続化）**:
   - デモ上で `ed` や `iwac` を使って書いた `.c` ソースや成果物を、ページを閉じたりリロードしたりしても失わない。
2. **OS 更新との両立**:
   - 公開デモの `/usr`（`KOSABA.IMG`、IwaC や移植コマンド群）が更新されたとき、ユーザーの保存データが原因で古い OS バイナリに固定されないこと。
3. **PC とのファイル入出力**:
   - PC から `.c`・`.h`・`.mp3`・`.wav` 等をドラッグ＆ドロップ／ファイル選択で持ち込める。
   - KosabaOS 上で作ったファイルを PC へ個別ダウンロード（および `.img` まるごと書き出し）できる。
   - 対応ブラウザ（Chrome / Edge）では、PC のローカルフォルダとの明示的な同期も選べるようにする。
4. **RISC-V / Arm64 両デモでの共通化**:
   - 永続化・FAT32 読み書き・UI は共通 JS モジュールにし、エミュレータごとの差分は薄いアダプタに閉じ込める。

---

## 2. 現状のストレージ構成（ソース確認済み）

2026-12-28 時点の `KosabaOS/main`（`575bd4b`）の構成:

- **`rootfs.img`（FAT32、約 12 MiB）**:
  - 1 枚の FAT32 イメージの中に、`/usr` 用の読み専用イメージ `KOSABA.IMG`（kfs 1.0）と、読み書き可能な `/mnt/sd` 領域が同居している。
- **RISC-V デモ（`web-demo/index.html` + `riscv-rust`）**:
  - `rootfs.img` を `riscv.setup_filesystem(Uint8Array)` で `virtio-blk`（`0x10001000`）へ渡す。
  - ゲストの書き込みは Wasm 内のディスクバッファにのみ反映され、リロードで消える。
  - 現状 `riscv-rust` には書き換わったディスクバッファを JS 側へ取り出すエクスポート関数が無い（追加は数行で可能）。
- **Arm64 デモ（`web-demo/arm64/arm64-vm.js` + `waarm64`）**:
  - `rootfs.img` をゲスト RAM の `0x4A00_0000`（`INITRD_OFFSET`）へ配置し、DTB `/chosen` の `linux,initrd-start`/`end` で渡す。
  - `kernel/boards/arm64-virt/ramdisk.c` がその RAM 領域をそのまま `blkdev` として読み書きする。
  - 共有 `WebAssembly.Memory` 上にそのまま載っているため、JS（Worker）から Wasm 無改造で参照・書き戻しできる。
- **カーネル側 FAT32 ドライバ（`kernel/common/fat.c`）**:
  - `board_blkdev()` で単一のブロックデバイスを受け取る。
  - FAT テーブル用に 1 セクタ分のキャッシュ（`fat_cache[512]` / `fat_cache_lba` / `fat_cache_dirty`）を持ち、ファイル書き込み操作の末尾で `fat_cache_flush()` を呼んで `blkdev->write` へ書き戻す。

---

## 3. 最重要の設計論点: OS 更新（`/usr`）とユーザーデータの分離

`rootfs.img` 全体をそのまま IndexedDB や OPFS に保存して次回起動時に再利用すると、**公開デモ側で `/usr`（`KOSABA.IMG`）を更新しても、ユーザーは古い `KOSABA.IMG` を使い続けてしまう**問題が起きる。

これを避ける方式として 2 案を比較する。

### 方式 1: 単一 FAT32 イメージ＋ユーザー領域ファイル同期（段 1〜2 の本命）

- 起動時は**毎回配信側の最新 `rootfs.img` を取得**してベースにする。
- ブラウザ側ストレージ（IndexedDB）には、`KOSABA.IMG` やシステム生成物を除いた**ユーザー領域のファイル群**（例: `/mnt/sd/WORK/` 配下、または `KOSABA.IMG`・初期サンプル以外の変更ファイル）を `{ path, bytes, mtime }` として保存する。
- **起動時**: 最新 `rootfs.img` のメモリ上コピーへ、保存済みユーザーファイルを JS の軽量 FAT32 ライタで書き込んでから VM を起動する。
- **実行中 / 終了時**: VM 内の FAT32 イメージを JS の軽量 FAT32 リーダで走査し、ユーザー領域の差分を IndexedDB へ書き戻す。
- **長所**:
  - カーネル（`board_blkdev()` / `fat.c`）を一切改造せずに RISC-V / Arm64 両デモで動く。
  - OS・`/usr` の更新が常に自動で反映され、ユーザーファイルだけが残る。
  - 保存サイズが小さい（ユーザーが書いたソース数 KB〜数 MB のみ。12 MiB 丸ごと保存しない）。
  - JS 側がファイル一覧をそのまま知っているため、個別ダウンロード・D&D UI が素直に作れる。
- **短所**:
  - JS 側に最小限の FAT32 リーダ／ライタ（LFN または 8.3）を持つ必要がある（Python 版 `tools/image/make_sd_image.py` と同じ仕様で数百行規模）。
  - リアルタイムのセクタ単位永続化ではないため、保存タイミング（自動スナップショット＋明示保存ボタン）の設計が要る。

### 方式 2: 2 ディスク分離＋ブロック直結（段 3・長期の本命）

- ディスクを 2 枚に分離する:
  1. **システム領域（読み専用）**: `KOSABA.IMG`（`/usr`、配信側から毎回取得。initrd または 1 台目の `blkdev`）。
  2. **ユーザー仮想 SD（読み書き、FAT32、4〜8 MiB）**: `user-sd.img`（`/mnt/sd`、ブラウザの OPFS / IndexedDB に永続化）。
- ユーザー仮想 SD のセクタ read/write を、Worker 内の **OPFS `FileSystemSyncAccessHandle`** へ直結する（未対応ブラウザは IndexedDB へフォールバック）。
- **長所**:
  - OS 更新とユーザー領域が物理レベルで完全分離される。
  - ゲストが書いた瞬間にセクタが永続化され、タブを急に閉じても失われない。
  - `user-sd.img` をそのままダウンロードして実機 SD カードや QEMU（`-drive file=user-sd.img,...`）と往復できる。
- **短所**:
  - カーネル側の `board_blkdev` 複数化（または `initrd` = kfs / `virtio-blk` = ユーザー SD の整理）と、`riscv-rust` 側の 2 台目 `virtio-blk` 追加が必要。

### 採用方針

- **段 1〜2 は方式 1** で進める（カーネル無改造・RISC-V / Arm64 共通基盤で早期に実用化）。
- 将来、大容量ファイルや即時ブロック永続化が欲しくなった段階で **段 3 として方式 2** へ移行できるように、JS 側ストレージ層は `StorageBackend` インターフェース越しに切る。

---

## 4. ブラウザ側永続化（IndexedDB / OPFS）の使い分け

| 項目 | IndexedDB | OPFS (`FileSystemSyncAccessHandle`) |
|---|---|---|
| 対応ブラウザ | Chrome / Safari / Firefox すべて | 主要ブラウザ対応（ただし**同期ハンドルは Web Worker 専用**、一部プライベートモードで制限あり） |
| 実行スレッド | メインスレッド・Worker 両対応 | Worker 必須 |
| 向いている用途 | 方式 1 のファイル単位保存、全ブラウザ共通フォールバック | 方式 2 のセクタ単位同期ブロック I/O（Arm64 Worker 等） |

### 設計ルール
- **段 1（方式 1）では IndexedDB を標準バックエンド**とする（RISC-V はメインスレッド、Arm64 は Worker だが、メインスレッド側で統一して IndexedDB を叩ける）。
- **データ構造（IndexedDB）**:
  - DB 名: `kosabaos-web-storage`（RISC-V と Arm64 で**同じユーザー領域を共有**するか、名前空間を分けるか選べる。ソースコード共有の観点では共通 `/mnt/sd/WORK/` にしておくと、RISC-V で書いた `.c` を Arm64 デモでそのまま試せて便利）。
  - ストア `files`: key = 正規化パス（例: `WORK/hello.c`）、value = `{ bytes: Uint8Array, mtime: number, size: number }`。
  - ストア `meta`: `{ schemaVersion: 1, lastSavedAt: number }`。
- **安全策**:
  - UI に必ず **「保存済みユーザーファイルを初期化」** ボタンを置く（破損時やクリーンスタート用）。
  - ブラウザ容量保護のため、合計サイズ上限（例: 16 MiB）と 1 ファイル上限（例: 4 MiB）を設け、超過時は明示的に警告を出す。

---

## 5. PC とのファイル入出力 UI とゲスト整合性

### 5.1 UI 構成（折りたたみパネル / ドロワー）
ターミナルや画面の邪魔にならないよう、ヘッダに「ファイル（永続化）」トグルボタンを置き、開くと以下を操作できるようにする:

1. **ユーザーファイル一覧**（`/mnt/sd/WORK/` 相当）:
   - ファイル名・サイズ・更新状態を表示。
   - 各行に **「ダウンロード」**・**「削除」** ボタン。
2. **取り込み（PC → KosabaOS）**:
   - ファイル選択ボタン＋ドラッグ＆ドロップ枠（複数ファイル可、`.c` / `.h` / `.txt` / `.mp3` / `.wav` 等）。
3. **保存・書き出し**:
   - **「今すぐブラウザへ保存」** ボタン（＋自動保存インジケータ）。
   - **「SD イメージ (.img) 書き出し」** ボタン（実機や QEMU へ持ち出せる）。
4. **ローカルフォルダ同期（任意・対応ブラウザのみ）**:
   - `window.showDirectoryPicker` が存在する場合のみ「PC フォルダと同期…」メニューを表示（Safari / Firefox では非表示にして混乱を避ける）。
   - 自動上書きによる事故を防ぐため、**「フォルダから取り込む」** と **「フォルダへ書き出す」** の明示操作に分ける。

### 5.2 ゲスト実行中の整合性（キャッシュ問題）への対処

KosabaOS の `fat.c` は FAT セクタキャッシュ（`fat_cache`）を持ち、開いているファイルディスクリプタもクラスタ番号を保持している。そのため、**ゲスト起動中に JS 側から生 FAT32 イメージを直接書き換えるのは危険**。

方向別にルールを分ける:

- **ゲスト → ホスト（読み取り: ブラウザ保存・PC ダウンロード）**:
  - `fat.c` はファイル書き込み操作の末尾で `fat_cache_flush()` を呼んでいるため、シェルがプロンプトに戻っている（書き込み中でない）タイミングであれば、JS から FAT32 イメージを読み取るだけで整合したファイルを取り出せる。
  - 自動保存は「最後のディスク書き込みから数秒経過したアイドル時」＋「`visibilitychange`（タブ非表示） / `pagehide`」で行う。
- **ホスト → ゲスト（書き込み: D&D アップロード・フォルダ取り込み）**:
  - **段 1（安全・無改造）**: 取り込んだファイルはまず IndexedDB へ保存し、UI に「反映するには再起動してください（今すぐ再起動）」バナーを出す。起動時に最新 `rootfs.img` へ注入されるため、FAT 不整合が一切起きない。
  - **段 2（起動中ライブ反映）**: カーネル側へ「メディア再読込」の口（`fat_invalidate()` 相当、例: `sd_remount` コマンドや HostBridge 通知）を追加し、ゲスト側が開いている FD が無い状態で安全に再マウントできるようにする。

---

## 6. RISC-V / Arm64 の差分吸収（アダプタ設計）

共通モジュール（例: `web-demo/shared/fat32.js`, `web-demo/shared/storage-ui.js`）に対し、各デモは次の 2 操作だけを提供する:

```js
// 起動前: 最新 rootfs.img にユーザーファイルを注入したイメージを渡す
async function bootWithImage(rootfsBytes);

// 実行中: 現在のメモリ上 FAT32 イメージのコピー（または読み取りビュー）を取得する
async function snapshotDiskImage();
```

- **Arm64 デモ（`web-demo/arm64/`）**:
  - `arm64-vm.js` が `WebAssembly.Memory` 上の `INITRD_OFFSET`（`0x4A00_0000`）に `rootfs.img` を置いている。
  - `snapshotDiskImage()` は Worker 内で `memory.buffer` の `INITRD_OFFSET .. INITRD_OFFSET + initrdLen` を `slice()` して `postMessage`（Transferable）するだけ。**`waarm64_core.wasm` は無改造**で完結する。
  - 将来の段 3（方式 2）でも、`waarm64` は `CFG.devices` で `virtio-blk` をサポートしているため、OPFS `SyncAccessHandle` との接続が容易。
- **RISC-V デモ（`web-demo/`）**:
  - 起動前は既存の `riscv.setup_filesystem(rootfsBytes)` をそのまま使える。
  - `snapshotDiskImage()` のために、`web-demo/riscv-rust-fork.patch` へ `export_filesystem() -> Vec<u8>`（または `filesystem_ptr()` / `filesystem_len()`）を数行追加して Wasm を再ビルドする。
  - 副産物として、RISC-V 側も書き込み検知フラグ（`take_disk_dirty() -> bool`）を 1 個足せば、書き込みがあったときだけ自動保存が走るようになり無駄なスナップショットを防げる。

---

## 7. 段階的実装ロードマップ

### 段 1: IndexedDB 永続化＋個別ダウンロード＋起動前 D&D 反映（カーネル無改造）
1. `web-demo/shared/fat32.js` を作成（最小の FAT32 リーダ／ライタ。`make_sd_image.py` が作るイメージに対して Node で往復単体テストを通す）。
2. IndexedDB ラッパとファイルパネル UI（`web-demo/shared/storage-ui.js`）を作成。
3. **Arm64 デモ先行導入**: `waarm64` 無改造で `snapshotDiskImage()` と起動前注入を繋ぎ、動作確認（書いてリロード→残る、PC ダウンロード、D&D→再起動で反映）。
4. **RISC-V デモ追随**: `riscv-rust-fork.patch` に `export_filesystem()` / `take_disk_dirty()` を追加し、同じ共通 UI を接続。RISC-V と Arm64 で IndexedDB のユーザー領域を共有。
5. 自動検証: Node ヘッドレステスト（`verify-demo.js` / `verify-arm64-demo.mjs`）に「ゲストで `/mnt/sd/WORK/test.c` を書く → `snapshotDiskImage()` → `fat32.js` で読み出し一致 → 再起動注入で読める」を追加。

### 段 2: File System Access API（ローカルフォルダ同期）と起動中反映
1. 対応ブラウザ向けに「PC フォルダから取り込む」「PC フォルダへ書き出す」ボタンを追加。
2. 必要ならカーネル側へ `fat.c` のキャッシュ破棄＋再読込口を足し、D&D 後の再起動を不要にする。

### 段 3: 2 ディスク分離＋OPFS ブロック直結（必要になったとき）
1. システム（`KOSABA.IMG`）とユーザー SD（`user-sd.img`）を別デバイスへ分離。
2. Worker の OPFS `FileSystemSyncAccessHandle` でセクタ単位の即時永続化へ移行（未対応環境は IndexedDB フォールバック）。

---

## 8. 気をつける点・既知の制約

- **FAT32 ファイル名**: KosabaOS の `fat.c` は 8.3 と VFAT LFN の両方を読むが、書き込み側の制約（8.3 大文字化や長ファイル名対応範囲）は `doc/sd-write-design.md` に合わせて `fat32.js` 側でも正規化・警告する。
- **空き容量**: 現状の `rootfs.img` は 12 MiB（うち `KOSABA.IMG` が大半を占める）。ユーザーファイル用に十分な空きクラスタ（例: 4 MiB 以上の空き）が `make_rootfs.py` で確保されているか、段 1 着手時に確認し必要ならイメージサイズを見直す。
- **クロスオリジン分離（Arm64）**: Arm64 デモは `coi-serviceworker.js` で COOP/COEP を立てているが、同一オリジンの IndexedDB / OPFS / `<a download>` / `showDirectoryPicker()` は問題なく動作する。
- **プライバシーと容量**: すべてブラウザローカル完結で外部サーバへは一切送信しない。

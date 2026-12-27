# 引き継ぎ: krane 準備段2 (SimpleFB + initrd) と Arm64 版 Wasm デモ別ページ公開

- 状態: 完了 (2026-12-27、main 4b31b75)
- 起票者: Gemini
- 担当: Muse
- 日付: 2026-12-27

## 起点・ブランチ・先端ハッシュ

- 起点 main: `70dca11` (`doc/handoff: krane 準備段1 の引き継ぎメモを追加`)
- 依存関係: `krane-prep-1` (`2179241`) → `krane-prep-2` (`41bd7f1`) → `web-demo-arm64` (`65205ee`)
  - `krane-prep-1` (`origin/krane-prep-1`、`2179241`): FDT パーサ・Linux Arm64 Image ヘッダ・EL2→EL1 降格・PSCI SMC/HVC 自動切替
  - `krane-prep-2` (`origin/krane-prep-2`、`41bd7f1`): SimpleFB 画面出力バックエンド・DTB `initrd` rootfs 起動・`waarm64`/実機 DTB 互換対応
  - `web-demo-arm64` (`origin/web-demo-arm64`、`65205ee`): 非 GPL (`waarm64`, MIT) の Arm64 版 Wasm デモ別ページ (`/arm64/`) と GitHub Pages 公開設定

※ 3 ブランチは直線に積んであるため、`web-demo-arm64` (`65205ee`) をマージすると `krane-prep-1`・`krane-prep-2`・Arm64 デモ一式がまとめて入ります（段ごとに分けてマージする場合は `krane-prep-1` → `krane-prep-2` → `web-demo-arm64` の順）。

## やったこと

### 1. `krane-prep-2` (SimpleFB・DTB initrd・非 VirtIO/PMU 環境対応、`d2b19f5`..`41bd7f1`)

- **PMU・PL031・VirtIO の有無判定** (`d2b19f5`, `41bd7f1`):
  - `kernel/arch/arm64/trap.c`, `kernel/boards/arm64-virt/start.S`: `ID_AA64DFR0_EL1.PMUVer` を確認し、PMU 不在環境では `pmcr_el0` / `pmccntr_el0` を触らず `cntpct_el0` へフォールバック。
  - `kernel/boards/arm64-virt/boot.c`, `rtc.c`, `virtio_blk.c`: DTB の `arm,pl031` / `virtio,mmio` の有無を判定し、未搭載環境（`waarm64` や実機 `krane`）での未マップ MMIO アクセス（External Abort）を回避。
- **SimpleFB 画面出力バックエンド** (`8678381`):
  - `kernel/boards/arm64-virt/boot.c`: DTB の `simple-framebuffer` (`reg`, `width`, `height`, `stride`, `format`: `x8r8g8b8` / `a8r8g8b8` / `x8b8g8r8` / `a8b8g8r8` / `r5g6b5`) を読み取り。
  - `kernel/arch/arm64/vm.h`, `vm.c`: ページプール外のフレームバッファ PA を 2MB ブロックで貼る `vm_map_fb()` を追加。
  - `kernel/boards/arm64-virt/simplefb.c` (新規): `display.h` を SimpleFB へ実装（整数倍率スケーリング＋中央配置）。`kernel/common/gfx.c` と `kernel/common/display.c` は無変更。
  - `tools/build/build-arm64.sh`: `arm64` ビルドは `boards/arm64-virt/simplefb.c` をリンクするように切替。
- **DTB `initrd` からの rootfs 起動** (`8678381`):
  - `kernel/boards/arm64-virt/boot.c`, `ramdisk.c`: `/chosen` の `linux,initrd-start` / `linux,initrd-end` を読み取り、ページプール `[0x44000000, 0x4A000000)` と重なる場合は `page_init()` より前に `0x4A000000` へ退避し、`ramdisk_blkdev()` から `rootfs.img` をブロックデバイスとして提供（未指定時は埋め込み `sd.img` にフォールバック）。

### 2. `web-demo-arm64` (Arm64 版 Wasm デモ別ページと Pages 公開、`65205ee`)

- **非 GPL Wasm エミュレータ採用**: MIT ライセンスの [waarm64](https://github.com/gbl08ma/waarm64) (`5bc4a58e34d3feaaf8f3221968cd743ddb112171`, ABI 74) を無改造で使用。
- **RISC-V 版とは完全に別ページで配置**:
  - RISC-V 版: `https://hrkt.github.io/KosabaOS/`（動作・スクリプト無変更、フッターに `arm64/` へのリンク 1 行のみ追加）
  - Arm64 版: `https://hrkt.github.io/KosabaOS/arm64/`（`web-demo/demo/arm64/` へ出力）
- **新規ファイル (`web-demo/arm64/`)**:
  - `index.html`: Arm64 版デモページ本体（`xterm.js` + 320x240 SimpleFB `<canvas>` + COOP/COEP Service Worker 登録 + ライセンス表記）。
  - `arm64-vm.js`: `waarm64_core.wasm` の最小 ES モジュールホスト（ブラウザ Worker と Node 検証で共用、Wasm JIT + 固定 `SharedArrayBuffer` 構成）。
  - `arm64-worker.js`: 専用 Web Worker（`waarm64_core.wasm` / `kernel.bin` / `rootfs.img` を取得して起動）。
  - `coi-serviceworker.js`: GitHub Pages 上で `SharedArrayBuffer` を使うための最小 COOP/COEP Service Worker（スコープを `./` = `/arm64/` 配下に限定し、RISC-V 版へ影響しない）。
  - `build-arm64-demo.sh`: Arm64 IwaC 素材 + Arm64 カーネル + `rootfs.img` + `waarm64_core.wasm`（デバッグセクション除去で約 1.9MB 化）を `web-demo/demo/arm64/` へ集約し、`node --check` とヘッドレス起動検証まで実行。
  - `verify-arm64-demo.mjs`: Node で `waarm64_core.wasm` + `kernel.bin` + `rootfs.img` を実際に起動し、シリアル・版ハッシュ・`/usr/bin`・`iwac --version`・SimpleFB 320x240 描画を自動検証。
  - `LICENSES/waarm64-MIT.txt`: `waarm64` の MIT ライセンス全文。
- **GitHub Pages ワークフロー (`.github/workflows/pages.yml`)**:
  - `gcc-aarch64-linux-gnu` 追加、`waarm64_core.wasm` キャッシュ（未ヒット時のみ Rust `nightly-2026-09-24` を導入してビルド）を追加し、`sh web-demo/build-demo.sh` の後に `sh web-demo/arm64/build-arm64-demo.sh` を実行して `web-demo/demo/`（`/` と `/arm64/` の両方）を Pages へデプロイ。

## 検証結果と未確認

- 検証済み (Gemini 側、`65205ee` クリーン木):
  - `sh web-demo/arm64/build-arm64-demo.sh` (Node v22.14.0):
    - Arm64 `kernel.bin` (8.6MB)・`rootfs.img` (12MB、kfs+FAT 独立検証 OK)・`waarm64_core.wasm` (ストリップ後 1.9MB) 生成 OK
    - `node --check`: `arm64-vm.js` / `arm64-worker.js` / `coi-serviceworker.js` / `index.html` モジュール構文 OK
    - `verify-arm64-demo.mjs`: **PASS** (`boot=3208ms, total=5305ms, steps=80000000, /usr/bin=57, fb_lit_pixels=76800, heap_peak=8.9MiB`)
      - `dtb: fb 0x000000004fc00000 320x240` / `display: simplefb 320x240` / `dtb: initrd 0x000000004a000000` / `[kfs] /usr mounted`
      - `uname` (`65205ee` 一致)・`ls /usr/bin | wc -l` (`57`)・`echo wasm_arm64_ok | tr a-z A-Z`・`iwac --version`・`vt both` 後の SimpleFB 76,800 画素描画すべて確認
  - QEMU Arm64 EL2 + `-initrd build/arm64/rootfs.img`（virtio-blk なし）: `boot: EL2 -> EL1`・`/usr` 57 コマンド・パイプライン PASS
  - `ARCH=arm64 ./tests/host/test.sh --only A B C T Y Z AM AT BL BS`: 10/10 PASS
  - `BUILD_NO_RUN=1 ./build.sh riscv64`: ビルド OK
  - `tests/host/fdt-test.c`: `-Wall -Wextra -Werror` ビルド & PASS
- 未確認:
  - RISC-V 版 `web-demo/build-demo.sh` / `verify-demo` の再実行（Muse 側で `main` マージ時に確認をお願いしたいです）
  - GitHub Actions (`pages.yml`) の実ランと、公開後の実ブラウザ上での `https://hrkt.github.io/KosabaOS/arm64/` 表示・操作確認（`coi-serviceworker.js` の初回リロード含む）

## 次に頼みたいこと

1. `krane-prep-1` (`2179241`) → `krane-prep-2` (`41bd7f1`) → `web-demo-arm64` (`65205ee`) の確認と `main` へのマージ（および RISC-V 側 `verify-demo` の確認）。
2. `main` への push で `.github/workflows/pages.yml` が回り、GitHub Pages に `https://hrkt.github.io/KosabaOS/`（RISC-V 版）と `https://hrkt.github.io/KosabaOS/arm64/`（Arm64 版）の両方が公開されることの確認。
3. 完了後、このファイルと `2026-12-27-krane-prep-1.md` の状態行を「完了」に更新。

## 触らないでほしい範囲

- 特にありません（`krane-prep-1` / `krane-prep-2` / `web-demo-arm64` はすべて push 済みで Gemini 側の作業は区切りがついています）。

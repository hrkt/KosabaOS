# KosabaOS on Wasm (web-demo)

KosabaOS virt 版を、Wasm 化した RISC-V エミュレータ riscv-rust の上で
無改造で動かすデモ。設計メモは `../doc/wasm-demo-design.md`。

公開版は https://hrkt.github.io/KosabaOS/
（このリポジトリの GitHub Pages。main への push のたびに
`.github/workflows/pages.yml` が生成して公開する）。
トップは両デモへの入口ページ (`top.html`) で、RISC-V 版は
`/riscv64/`、Arm64 版は `/arm64/` に置く。
このディレクトリがデモ一式の正本。以前の公開先
https://hrkt.github.io/kosabaos/ （hrkt/hrkt.github.com
リポジトリの `kosabaos/` 配下）と作業場所
`~/workspace/kosaba-wasm/` は移行前のもので、正本ではない。

ブラウザでは、ターミナルの横に LCD の絵 (canvas) が出る。
`vt both` で端末画面、`wm` でデスクトップ、`paint` で
お絵描き (canvas 上でドラッグ、色は 1〜8 キー、c で消去、
q で終了)、`man wm` でマニュアル、`uux wiki 富士山` で
ホストブリッジ経由の Wikipedia 取得が試せる。
キーボード入力は同梱の古い xterm.js が Safari で拾わないため、
`index.html` の自前 keydown ハンドラ一本で受けている
（xterm は表示専用、IME は compositionend、貼り付けも拾う）。

## 単体でデモする手順

必要なもの（足りないものは `build-demo.sh` が冒頭で全部挙げて
止まるので、まず回してみてもよい）:

- git、make（OpenSBI と riscv-rust の取得とビルド）
- RISC-V クロスコンパイラ（カーネルと OpenSBI のビルド。
  リポジトリの隣の `tools/riscv-gcc/` があればそれ、
  無ければシステムの `riscv64-linux-gnu-gcc`。
  `CROSS_COMPILE` で差し替え可能。
  例: `sudo apt install gcc-riscv64-linux-gnu`）
- Node（起動確認用）、Python 3（rootfs 生成と静的配信）
- Rust（Wasm エミュレータのビルド。生成済み pkg があれば
  2回目以降は不要）。cargo と wasm32-unknown-unknown
  ターゲットが要る。入れ方は rustup 経由がおすすめ:

  ```sh
  curl --proto '=https' --tlsv1.2 -sSf https://sh.rustup.rs | sh
  # 新しいシェルを開いてから
  rustup target add wasm32-unknown-unknown
  ```

  rustup 自体はターゲット追加のためだけに使うので、
  distro の cargo でも wasm32-unknown-unknown ターゲットが
  入っていれば進める。wasm-bindgen-cli 0.2.130 は無ければ
  スクリプトが `cargo install` する（初回だけ少し重い）
- IwaC 一式（iwac 本体、OpenBSD 移植の wc/cat/head/tail/ls/
  echo/tee/tr/cut/uniq/true/false/od/kill/cp/mv/rm/mkdir/rmdir/chmod/basename/dirname/yes/pwd と自前の
  fgrep/kod/ktime (time は ktime の別名) と gzip/gunzip/zcat/diff/patch/tar/dc/bc/env/printenv、
  libc）と tako + Microsoft BASIC は常に入る。手元に無ければ
  公開リポジトリから固定コミットを取得してビルドする
  （取得と固定は `tools/build/build-iwac-materials.sh` と
  `tools/build/build-tako-materials.sh`）。tako の起動は
  `tako /usr/share/tako/basic.bin`。ライセンス文は rootfs 内の
  `/usr/share/licenses/` と `/usr/share/doc/iwac/NOTICE.md`、
  `/usr/share/doc/tako/NOTICE.md` にある。basic.bin の
  組み立てに cc65（ca65 / ld65）が要る
  （例: `sudo apt install cc65`）
- 任意: ikesu の素材。隣にあれば ikesu がデモに入り、
  無ければその分だけ無いデモになる

```sh
cd web-demo
sh build-demo.sh
cd demo && python3 -m http.server 8000
# ブラウザで http://localhost:8000/
```

静的配信が必要（file:// では fetch が通らない）。
`build-demo.sh` はカーネルビルド → rootfs.img 生成 →
OpenSBI fw_payload 化 → Wasm エミュレータ生成（初回のみ）→
`demo/` へ一式を集める → Node ヘッドレス起動確認、の順に回る。
外部依存（riscv-rust と OpenSBI v0.8 の clone）は `.deps/` に、
生成物は `demo/` と `.build/` に置き、どれも git 管理外。

公開するときは、公開先ディレクトリを渡して写し、
commit と push は公開先リポジトリ側で手で行う。

```sh
sh build-demo.sh --publish ~/workspace/hrkt.github.com/kosabaos
```

## 構成

- `index.html` — デモページ本体（ターミナル＋canvas、
  キーボード/マウス/タッチ入力、ホストブリッジの JS 側）。
- `build-demo.sh` — デモ生成の一発スクリプト（上記）。
- `build-wasm.sh` — riscv-rust fork の Wasm ビルドと
  JS グルー生成。riscv-rust を `.deps/` に clone し、
  `riscv-rust-fork.patch` を当てる。
- `riscv-rust-fork.patch` — riscv-rust への手直し（下記）。
- `xtermjs/` — xterm.js の同梱コピー（MIT、表示専用）。
- `LICENSES/` — riscv-rust (MIT)、OpenSBI (BSD-2-Clause)、
  xterm.js (MIT) のライセンス文。生成物にも同梱される。
- `node-test/verify-demo.js` — Node で Wasm を直接駆動する
  ヘッドレス起動確認（version 行・ls・uname・fnv・
  /usr と man など）。`build-demo.sh` が最後に回す。

## 仕組み

- カーネルはこのリポジトリの virt 版をそのまま使う。
  OpenSBI v0.8 の fw_payload に kernel.bin を埋め込んだ
  `kosabaos.elf` を、riscv-rust が 0x80000000 から実行する。
  payload は既定オフセット 0x200000 → 0x80200000 に載る。
- `rootfs.img`（FAT32）を virtio-blk の SD 役として渡す。
  ゲストからは `/usr`（FAT 上の KOSABA.IMG、kfs 1.0
  読み専用）と man が見える。
  書き込みはメモリ上のみで永続しない。取得に失敗したら
  埋め込み ramdisk のみで起動する。
- ホストブリッジ: ゲストが専用デバイス（0x10009000）へ
  リクエスト行を書き、JS 側が fetch して応答を返す。
  カーネル側は syscall 59 (host_bridge) と uux。
  デモ側はフレーム間ポーリングで wiki のみ対応
  （ja.wikipedia.org Action API、origin=*、要約取得、
  本文上限 64KB、fetch タイムアウト 10 秒、任意 URL 不可）。
  設計は `../doc/host-bridge-design.md`。
- 仮想ディスプレイ: 専用デバイス（0x1000b000＋画素
  アパーチャ 0x1000c000）へ描かれた 320x240 RGB565 を、
  JS が canvas へ出す。マウス/タッチは 0xFF フレームで
  ゲストへ送る。設計は `../doc/wasm-display-design.md`。

## riscv-rust への手直し（riscv-rust-fork.patch）

土台は takahirox/riscv-rust のコミット 8ee69d7。

1. `wasm/Cargo.toml`: wasm-bindgen 0.2.55 → 0.2（0.2.130 に解決）。
   現行 rustc でビルド可能にするため。
2. `src/mmu.rs`: 未実装 MMIO の読みは 0 を返し、書きは無視する
   （従来は panic）。KosabaOS の virtio スロット走査
   （0x10001000 から8スロット）がこれを前提にする。
3. `src/device/virtio_block_disk.rs`: ディスク内容が未設定なら
   DeviceID=0（デバイス無し）を返す。ゲストが埋め込み ramdisk に
   フォールバックする。設定すれば従来どおり virtio-blk として見える。
4. `examples/boot.rs` 追加: ネイティブ版ヘッドレス起動ハーネス
   （PC サンプリング付き、デバッグ用）。
5. ホストブリッジデバイス追加: `src/device/host_bridge.rs` 新規、
   `src/mmu.rs` のディスパッチに 0x10009000 帯、
   `src/lib.rs` と `wasm/src/lib.rs` に bridge_take_request /
   bridge_put_response / bridge_response_done。
6. 仮想ディスプレイデバイス追加: `src/device/display.rs` 新規、
   `src/mmu.rs` のディスパッチに 0x1000b000〜0x100317ff 帯、
   `src/lib.rs` と `wasm/src/lib.rs` に display_dirty /
   display_take_frame。
7. UART 入力の修正: 0 バイトを「空」の番兵にしていたため、
   0 を含むマウスフレームが壊れて同期がずれていた。
   `get_input` を `Option<u8>` 化し、占有判定を LSR ビットに
   変え、ゲストが読んだら即補充する形にした
   （入力が数十バイト/秒しか入らない問題も同時に解消）。
8. 仮想オーディオデバイス追加: `src/device/audio.rs` 新規、
   `src/mmu.rs` のディスパッチに 0x1000a000 帯、
   `src/lib.rs` と `wasm/src/lib.rs` に audio_take_pcm /
   audio_rate / audio_channels / audio_take_flush。
   設計は `../doc/wasm-audio-design.md`。
9. Goldfish RTC 追加: `src/device/rtc.rs` 新規、
   `src/mmu.rs` のディスパッチに 0x101000 帯。QEMU virt と
   同じ読み専用の壁時計で、TIME_LOW 読みでホスト時刻
   （Wasm では `Date.now()`、js-sys 経由）をラッチして
   epoch ナノ秒で返す。js-sys は wasm32 向けだけの依存で、
   ライセンスは MIT / Apache-2.0（wasm-bindgen と同じ系統）。
   設計は `../doc/time.md`。

## 起動方式の判断記録

- OpenSBI 本体方式を採用。ただし現行 OpenSBI 1.5.1 の
  fw_payload はこのエミュレータ＋同梱 DTB では
  `sbi_hart_hang` で止まった（コンソール初期化前、原因未特定。
  FDT 要件の厳格化が疑わしい）。upstream が Linux 起動に使った
  v0.8 では起動したため、v0.8 を使う。
- 1.5.1 の fw_payload.elf は PIE（entry 0）で、riscv-rust の
  ローダ（sh_addr >= 0x80000000 のセクションだけ配置）では
  載らない。`FW_TEXT_START=0x80000000` で絶対アドレス化しても
  hang は解消しなかった。
- SBI TIME は v0.8 で動作確認済み（タイマ割り込みで
  スケジューラが回り Nish が対話できる）。HSM はエラー -3 で
  hart1 は起きないが、カーネルは続行する。

## Arm64 版デモ (`web-demo/arm64/`)

RISC-V 版とは別ページとして `https://hrkt.github.io/KosabaOS/arm64/` に
Arm64 版デモを公開する構成。エミュレータには MIT ライセンスの
[waarm64](https://github.com/gbl08ma/waarm64) を無改造で使う。

- `arm64/index.html` — Arm64 版デモページ本体（xterm.js + 320x240 SimpleFB canvas）。
- `arm64/arm64-vm.js` — `waarm64_core.wasm` (ABI 74) の最小ホスト（ブラウザ Worker と Node 検証の双方で共用）。
- `arm64/arm64-worker.js` — `waarm64_core.wasm` を動かす専用 Web Worker。
- `arm64/coi-serviceworker.js` — GitHub Pages 上で `SharedArrayBuffer` を使うための COOP/COEP 付与 Service Worker（`arm64/` 配下のみに適用され、RISC-V 版ページには影響しない）。
- `arm64/build-arm64-demo.sh` — Arm64 カーネル + `rootfs.img`（DTB `initrd`）+ `waarm64_core.wasm` を `demo/arm64/` へ集約し、Node ヘッドレス起動確認まで行うスクリプト。
- `arm64/verify-arm64-demo.mjs` — Node で `waarm64_core.wasm` を直接起動し、シリアル・`/usr/bin`・SimpleFB 描画を検証する。

```sh
sh web-demo/arm64/build-arm64-demo.sh
cd web-demo/demo && python3 -m http.server 8000
# ブラウザで http://localhost:8000/arm64/
```

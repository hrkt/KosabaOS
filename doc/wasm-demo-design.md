# KosabaOS を Wasm 上の RISC-V エミュレータで動かす設計メモ

2026-12-13 作成。ユーザーの提案「KosabaOS 自体を Wasm の上で動かす」
への回答として、2案のうち案1（今の RISC-V バイナリを Wasm 製
RISC-V エミュレータの上で無改造で動かす）を検討した記録。
案2（カーネル自体を Wasm にコンパイルする lite 版）は対象外。

狙いはブラウザのタブで Nish が触れる公開デモ。アドベントカレンダー
読者がリンク1つで触れる形を想定する。

## virt 版がエミュレータに要求するもの（ソース確認済み）

origin/main `3b3c68f` のソースで裏を取った。

- 入口: カーネルは `0x80200000` にロードされ S モードで `_start`
  から開始（`kernel/boards/virt/start.S`、`kernel.ld`）。RAM は
  `0x80000000` 始まり 128MB 想定（`-m 128M`）。
- OpenSBI 必須: QEMU 起動は全箇所 `-bios default`。ただし
  カーネルが SBI に求めるのは実質2つだけ。
  - TIME 拡張の set_timer（`trap.c` の `sbi_set_timer`）。
    タイマ割り込み周期 100ms、STIP（scause 5）のみ処理。
  - HSM 拡張での hart1 起動試行（`kernel/boards/virt/smp.c`）。
    失敗してもログを出して続行するので、エラー返しでよい。
  - 時刻読みは `time` CSR、周波数は 10MHz 前提
    （`BOARD_TIMER_HZ 10000000`）。
- メモリ: Sv39 必須（1GB gigapage 2枚の恒等マップ＋ユーザ領域の
  4KB 葉、`sfence.vma` 使用）。ユーザ領域 VA はコード
  `0x40000000`、データ `0x40200000`、スタック〜`0x40800000`。
- UART: NS16550A 互換 `0x10000000`、割り込み不使用で
  LSR ポーリング（`kernel/boards/virt/uart.c`）。初期化は IER=0、
  DLAB 経由の分周設定、8N1、FIFO 有効化。
- 割り込みコントローラ: PLIC は使っていない。CLINT も直接
  叩かない。外部割り込みを使うデバイスは virt 版に無い。
- virtio-blk: 任意。`0x10001000` から 0x1000 刻みで8スロット
  走査し Magic と DeviceID=2 を探す。legacy（version 1）と
  1.0（version 2）の両対応、完了はポーリング。無ければ
  カーネル埋め込み FAT32 イメージ（8MiB）の ramdisk に
  フォールバックするので、無くても起動する。未実装 MMIO は
  フォルトでなく 0 を返す必要がある（走査が素通りするため）。
- RTC: Goldfish RTC `0x101000` を読む。fork パッチで
  読み専用デバイスを足し、ホスト時刻（`Date.now()`）を
  epoch ナノ秒で返す形にした（2026-12-25。設計は
  doc/time.md）。それ以前は 0 が返り壁時計なし扱いだった。
- 電源オフ/リセット: 無し。終了はホスト側任せ。
- gfx/オーディオ/OLED/WDT: virt 版はスタブ。実デバイスには
  触らない。
- CPU: RV64GC 前提（圧縮命令含む）。カーネル自体は浮動小数点を
  使わないが、プログラム起動のたび `sstatus.FS` 設定と
  `fcsr` ゼロ書き込みをするので、少なくとも受け付けが要る。
  fptest/tone は FP を使う。A 拡張はソース上未使用。
  misaligned アクセスは透過処理が前提（`misalign.elf` が
  成功を期待する）。`cycle`/`instret` は S モードから読める
  こと（perf_read syscall 33）。1 hart で問題ない。
- バイナリ: `kernel.bin` はヘッダ無し生バイナリ。埋め込み
  ユーザープログラム約25本＋sd.img 8MiB で 10MB 級（推測、
  実測未実施）。

まとめると、エミュレータ側の最小要件は「RV64GC＋S/U モード＋
Sv39＋misaligned 透過＋RAM 128MB＋16550 UART＋SBI TIME
（または OpenSBI 本体）＋未実装 MMIO は 0 返し」で、
QEMU virt の再現としてはかなり軽い部類。

## エミュレータ候補（ライセンス確認済み、GPL は除外）

### riscv-rust（takahirox）— 本命

- ライセンス MIT（crates.io / lib.rs / npm パッケージ表示で確認）。
- 作者公式のブラウザデモで Linux と xv6-riscv が動く。
  wasm-bindgen でビルドでき npm パッケージもある。
- メモリマップが QEMU virt と一致: CLINT `0x02000000`、
  PLIC `0x0c000000`、NS16550A UART `0x10000000`、
  virtio-blk MMIO `0x10001000`（legacy）、DRAM `0x80000000`。
  KosabaOS の virtio 走査先頭スロットと一致する。
- Sv39、OpenSBI ブート対応を公式に明記。約5K SLoC。
- 懸念: 保守状況（crates.io 版 0.2.0 は 2020 年、最終コミットは
  2023-04 頃という第三者集計）。fork して自前で持つ前提。

### rvemu（d0iasm）— 次点

- ライセンス MIT（公式リポジトリの LICENSE と Cargo.toml で
  確認。当初 GPL と記憶していたのは誤り）。
- `wasm-pack build` 手順が README にあり、オンライン版で
  任意バイナリを実行できる。xv6 対応、Linux は進行中。
- メモリマップは riscv-rust と同等に QEMU virt 互換。
  RV64GC、Sv39。約4K SLoC。
- 日本語書籍「Writing a RISC-V Emulator in Rust」があり、
  内部を読みながら手を入れるには一番親切。
- 懸念: README の Nightly Rust 依存記述（古い可能性、要実ビルド
  確認）。Linux 未完の分、CPU 網羅性は一段落ちる可能性。

### TinyEMU（Fabrice Bellard）

- ライセンス MIT（公式ページで確認。SLIRP 部分のみ BSD-2）。
- JSLinux の実績と速度は最強。emscripten ビルド手順同梱。
- ただしメモリマップが QEMU virt と違う: コンソールは
  16550 でなく HTIF＋virtio-console、PLIC と virtio の
  アドレスが違い、virtio は modern のみ。無改造では動かず、
  fork して 16550 追加とアドレス変更が前提になる。
- 2019-12-21 版が最新で、現行 emscripten での手直しも要る。

### 自作

- 実績ある小さい実装（rvemu 約4K、riscv-rust 約5K SLoC）から
  推測して、RV64IMAC＋Sv39＋16550＋SBI TIME に絞れば
  3,000〜5,000 行規模。ブラウザ側フロントエンドは別途数百行。
- Ikesu（Wasm ランタイム自作）の裏返しとして面白いが、
  公開デモまでの距離は候補採用より長い。

### 除外したもの

- QEMU の Wasm 化前例（qemu-wasm）はあるが QEMU 本体が
  GPLv2 のため方針により候補外。
- 純 JS 実装（ANGEL、riscv-js 等）は仕様が古いか未完で、
  ライセンス確認できないものもあり候補外。

## 起動方式の選択肢

カーネルは S モード入口＋SBI TIME 前提なので、2通りある。

1. OpenSBI 本体（fw_dynamic、BSD-2-Clause）を `0x80000000` に、
   kernel.bin を `0x80200000` に置く。QEMU の
   `-bios default -kernel` と同じ形で、最も無改造。
   候補エミュレータが2バイナリ配置に対応するか要確認。
2. エミュレータ側に最小 SBI シム（set_timer→STIP 制御、
   HSM はエラー返し）を入れ、S モードで直接開始する。
   OpenSBI 不要になるが、候補への手入れが増える。

まず 1 を試し、配置が難しければ 2、が自然な順序。

## 最小デモの段取り案

- 段0: 候補（riscv-rust か rvemu）を fork し、Wasm ビルドが
  現行ツールチェーンで通るか確認。OpenSBI＋kernel.bin を
  載せ、UART を xterm.js につないで Nish が触れる所まで。
  /sd は埋め込み ramdisk で足りる（書き込みは揮発）。
- 段1: GitHub Pages に静的配置し、Qiita 記事から外部リンク。
  静的ホスティングで Wasm 配置可、容量制限 1GB に対して
  エミュレータ＋カーネル 10MB 級は余裕。単スレッド Wasm
  なら COOP/COEP 制約（SharedArrayBuffer 不可）も問題ない。
- 段2: /sd の永続化（IndexedDB にイメージを保存）か、
  virtio-blk 経由の SD イメージ差し替え。読者が作った
  ファイルが残る形。
- 段3: 画面。virt 版は LCD 無効なので、gfx を canvas に
  出すには virt ボード側にフレームバッファの口を足す設計が
  別途要る。音は当面対象外（インタプリタ型 Wasm の速度では
  nami の実時間再生は厳しい見立て）。

性能の目安: JSLinux 公表値で約 100 MIPS（2017 年頃の
デスクトップ）、第三者計測で 200MHz 級シングルイシュー
RISC-V 相当。Nish、BASIC、ed の対話用途には十分。

## 未確認点

- 候補エミュレータが OpenSBI fw_dynamic＋kernel の
  2バイナリ配置に対応するか。
- 候補側の `time` CSR 周波数（KosabaOS は 10MHz 前提。
  ずれても致命傷ではないがタイマ周期が変わる）。
- kernel.bin の実サイズと、Wasm 側メモリ確保量。
- 候補の現行 Rust ツールチェーンでのビルド可否。
- misaligned 透過と `cycle`/`instret` の S モード読みが
  候補で通るか（misalign.elf と perf_read で確認できる）。

# 引き継ぎ: MP3 デコーダ (nami) 高速化の次段階案

- 状態: 完了（2026-12-29、KosabaOS main 41f1eaf へマージ済み。
  IWAC_REV d7c90f2 追随、シナリオ AC 期待 FNV を
  b1e339e7a1726ec4 へ更新、全89シナリオ 83 PASS /
  FAIL H・AO・AP（既知）/ SKIP U・AL・BG（素材不足）、
  verify-demo 183 ok（dirty 表示の1件のみ）。
  K210 実機サイクルは未確認）
- 起票者: Gemini
- 担当: Gemini（実装完了）→ Muse（ST44 `PERFSEC` A/B 計測・K210 確認・`IWAC_REV` / シナリオ AC FNV 更新・`main` マージ）
- 日付: 2026-12-29

## 起点・ブランチ・先端ハッシュ

- KosabaOS 起点 main: `3d360ef`
- KosabaOS 実装ブランチ: `opt/nami-mp3-speedup`（`origin/opt/nami-mp3-speedup` へ push 済み）
  - Commit 1 `b292c4d`: B-3 のみ（64bit ビットバッファ＋`huff_pair` 展開＋`rzero` 追跡、ビット完全不変）
  - Commit 2 `8420413`: B-0＋B-1＋B-2（段3〜5 `float` 化＋Byeong-Gi Lee 高速 32 点 DCT＋ミラーリング 16 タップ FMA 窓掛け `synth_win32`＋`check-align.py` 更新）
- IwaC 対応済み main: `14cea44`（A-1 FMA・A-2 帰納変数除去拡張・A-3 FP インライン化解禁・A-4 定数添字アドレス畳み込み。正本詳細: `IwaC/doc/handoff/2026-12-29-mp3-speedup-plan.md`）

## やったこと

Muse 側合意（2026-12-29）に基づき、クリーンルーム方針 (`doc/clean-room.md`) 厳守で IwaC（A-1〜A-4）および `userland/nami/`（B-0〜B-3）の実装を完了しました。

1. **B-3（`b292c4d`・ビット不変）**: `decode_huffman` の 64bit MSB ビットバッファ化・O(1) `br_bits`/`br_bit`・`huff_pair` 統合、および `rzero[4]`/`ovl_nz[2]` による高域ゼロ打ち切り（エイリアス低減の隣バンド波及 `aa_n + 1` 対応）。
2. **B-0＋B-1＋B-2（`8420413`・単精度 `float` 化）**:
   - `imdcttab.c` / `dcttab.c` を ISO/IEC 11172-3・Lee (1984) 準拠の `float` 配列へ移行（`synth_cos_q30[2048]`・`synth_row[512]` 廃止、`check-align.py` 更新）。
   - `requant` 出力 `xr` から段4・段5 を単精度 `float` で直結。
   - 段5 ポリフェーズ行列を 5 段バタフライ高速 32 点 DCT-II（`dct32_to_v`、乗算 384 → 80 回）へ置換。
   - 2ch ミラーリング `v_hist[4096]` と `synth_win32` 分離により折り返しなし 16 タップ FMA 窓掛けを実現（IwaC `14cea44` で RV64 `flw; flw; fmadd.s` / AArch64 `ldr; ldur; fmadd` の **3 命令/タップ** 生成を確認）。

## 検証結果と未確認

- **検証済み（Gemini 側）**:
  - ホスト `gcc -O2` 差分検証（6 系統: 24f ステレオ、40f モノラル、40f フルバンド LR/MS/IS/MS+IS）: B-3 (`b292c4d`) は全系統で基準固定版と **100% ビット一致**、全適用 (`8420413`) は **SNR 89.62〜95.06 dB**（128kbps ステレオ 92.11 dB / 最大差 2 LSB、`|diff|<=16` 100.000%）。
  - `IWAC_DIR=/home/opc/dev/IwaC sh userland/nami/build-nami.sh`: `nami.elf` (105,117B) ビルド・`check-align.py` 全項目 `alignment ok` PASS。
  - AArch64 実実行（`iwac --arch arm64` + `nori` → KosabaOS Arm64 `qemu-system-aarch64` Cortex-A53 で `TEST.MP3` 再生）: 完走・出力 FNV `49b17a2fac132853` が RV64FD と **全ビット完全一致**。
  - RV64 QEMU (`-icount shift=0,align=off`) 速度比較（基準 `3d360ef` → `b292c4d` → `8420413`）:
    - 128kbps 合成ステレオ（240f）: `11.101s` → `3.726s` (**−66.4%**) → `1.131s` (**−89.8% / 9.82×**)
    - 320kbps フルバンド MS（全 32 サブバンド・560/576 ビン稼働、120f）: `4.008s` → `2.700s` (**−32.6%**) → `1.504s` (**−62.5% / 2.66×**)
- **未確認（Muse 側確認対象）**:
  - 実素材（ST44 / FREE128 等）での `PERFSEC` 精密 icount A/B と SNR 確認。
  - K210 実機での再生サイクル・実時間余裕度確認。
  - `tests/host/test.sh` シナリオ AC（`st44.mp3` 期待 FNV は固定版 `f002ac917546f7dd` のまま未変更）および全シナリオ・`verify-demo`。

## 次に頼みたいこと

1. IwaC `main`（`14cea44`）で `opt/nami-mp3-speedup`（`b292c4d` / `8420413`）をビルドし、ST44 等の `PERFSEC` A/B 計測と SNR・K210 実機確認をお願いします。
2. 問題なければ `KosabaOS` の `IWAC_REV` 追随、`tests/host/test.sh` シナリオ AC の `st44.mp3` 期待 FNV 更新、`opt/nami-mp3-speedup` の `main` マージをお願いします。

## 触らないでほしい範囲

- `KosabaOS/main`・`tests/host/test.sh`（シナリオ AC 期待 FNV）・`IWAC_REV` は Muse 側での計測・マージと競合しないよう未変更のまま待機します。

# 引き継ぎ: MP3 デコーダ (nami) 高速化の次段階案（事前相談）

- 状態: 未完了（相談中・Muse 側確認待ち）
- 起票者: Gemini
- 担当: Muse（方針・着手可否の確認）→ 問題なければ Gemini 実装
- 日付: 2026-12-29

## 起点・ブランチ・先端ハッシュ

- KosabaOS 起点 main: `8b08058`
- IwaC 起点 main: `59efc6b`（本相談の正本: `IwaC/doc/handoff/2026-12-29-mp3-speedup-plan.md`）
- 実装ブランチ: 未作成（合意後に着手）

## やったこと

- IwaC 側 `doc/handoff/2026-12-29-float-optimization.md`（`59efc6b`）の段4＋段5 `float` 化・`xr` 直渡し追試結果（全体 −24.0%、残コストは段5 64.7%・段1〜3 24.4%・段4 10.8%）と現行 `userland/nami/mp3dec.c` を突き合わせ、次段階の高速化提案を `IwaC/doc/handoff/2026-12-29-mp3-speedup-plan.md` にまとめました。

## KosabaOS 側（`userland/nami/mp3dec.c`）の提案概要

詳細・IwaC 側施策（FMA・帰納変数除去・FP インライン化解禁）との連携は正本 `IwaC/doc/handoff/2026-12-29-mp3-speedup-plan.md` を参照してください。KosabaOS 側の候補は次の 3 本です（いずれも `doc/clean-room.md` 準拠）:

1. **段4＋段5 `float` 化・`xr` 直渡しの本体取り込み**（Muse 側追試の反映方針の確認）。
2. **段5（全体の 64.7%）のアルゴリズム／構造改善**:
   - `tau` 窓掛けの `synth_row[di]` 間接参照の廃止（ISO/IEC 11172-3 §2.4.3.4.10 の偶奇規則を使った 2x アンロール／固定ストライド化＋`fs0..fs7` 活用の `m` 同時蓄積）。
   - 行列演算（384 MAC）の高速 32 点 DCT 化（5 段バタフライ分解、乗算 384→約 80 回）。
3. **段1〜3（全体の 24.4%）のビット不変高速化**:
   - `br_peek` / `br_bits` の 64bit ビットバッファ化＋`huff_pair` のループ内統合。
   - `decode_huffman` の非ゼロ末尾（`rzero`）を段3・段4 へ引き継いで高域ゼロ走査を削減。

## 検証結果と未確認

- 検証済み: なし（事前相談のみ、コード未変更）。
- 未確認: 各施策の実測効果（合意後、段ごとに検証予定）。

## 次に頼みたいこと

正本 `IwaC/doc/handoff/2026-12-29-mp3-speedup-plan.md` の「次に頼みたいこと（確認 4 点）」への回答をお願いします（特に `userland/nami/mp3dec.c` への `float` 化取り込み方針・精度基準・`nami` シナリオ AC の期待値更新方針・担当分担）。問題なければ Gemini 側で進めます。

## 触らないでほしい範囲

- 合意までは Gemini 側は `userland/nami/` を変更せず待機します。

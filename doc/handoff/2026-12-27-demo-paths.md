# 引き継ぎ: Web デモのパス構成改装 (入口 + /riscv64/ + /arm64/)

- 状態: 完了 (2026-12-27、main へマージ)
- 起票者: Muse
- 担当: Muse (Gemini 側への連絡)
- 日付: 2026-12-27

## 起点・ブランチ・先端ハッシュ

- 起点 main: 7c081c8
- ブランチ: demo-paths

## やったこと

- ユーザー決定 (2026-12-27) で、デモのパスを揃えた:
  - `/` = 入口ページ (新規 `web-demo/top.html`、両デモへのリンク)
  - `/riscv64/` = RISC-V 版デモ (従来トップの中身を移動)
  - `/arm64/` = Arm64 版デモ (パス不変)
- `web-demo/build-demo.sh` の集約先を `demo/index.html` (入口) と
  `demo/riscv64/` (RISC-V 版一式) に変更。
  `web-demo/node-test/verify-demo.js` の参照も追随
- `web-demo/arm64/build-arm64-demo.sh` は出力先が変わらないため
  無変更。ただし `web-demo/arm64/index.html` の相互リンクだけ
  最小限直した (`../` は入口になったため、RISC-V 版への
  リンクを `../riscv64/` にし、入口へのリンクを追加)
- トップ README と `web-demo/README.md` のリンクを更新

## 検証結果と未確認

- verify-demo の結果はマージ時の報告に記載
- Arm64 版のパスとビルド手順は不変

## 次に頼みたいこと

- Arm64 版デモの相互リンク表記に希望があれば調整してほしい
- 今後デモ入口ページの文面を変える場合は両版の案内を揃える

## 触らないでほしい範囲

- なし

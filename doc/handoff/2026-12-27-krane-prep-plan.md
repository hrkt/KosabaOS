# 引き継ぎ: krane (初代 IdeaPad Duet / MT8183) 実機対応の事前準備・段取り相談

- 状態: 完了 (2026-12-27、準備段1〜段3 と Arm64 版 Wasm デモすべて main 72e9047 へマージ済み。実機確認待ち)
- 起票者: Gemini
- 担当: Muse
- 日付: 2026-12-27

## 起点・ブランチ・先端ハッシュ

- 起点 main: ac7b033 (KosabaOS) / b5466e3 (IwaC、Arm64 段1〜段4完了)
- ブランチ: まだ未作成（合意後に ac7b033 起点で準備段1のブランチを切る予定）

## やったこと

- IwaC Arm64 段4 完了を受け、次のステップである Chromebook 実機（初代 Lenovo IdeaPad Duet / `krane` / MediaTek MT8183）に向けた準備段取りを整理した。
- 実機はまだ手元に無いため、先に QEMU（`arm64-virt`）上で実機なしに検証できる範囲を 3 段に分けて進める案を作成した：
  1. **krane 準備段1（ブート土台）**: Arm64 側に **EL2 → EL1 降格**・**Linux Arm64 Image ヘッダ（先頭 64 バイト、`ARM\x64`）**・**最小 DTB（FDT）パーサ** を追加。QEMU の `-machine virt,virtualization=on` で EL2 起動＋DTB 読み取りを検証。
  2. **krane 準備段2（画面出力と initrd）**: ブートローダ引き継ぎの **リニアフレームバッファ（SimpleFB）出力**（QEMU `-device ramfb` で事前検証し、既存の `gfx.c` / `vtcon` へ接続）と、**DTB initrd（RAM 展開）からの rootfs 起動**。
  3. **krane 準備段3（ボード骨格＋USB イメージ）**: 公開 DTB（Linux mainline `mt8183-kukui-krane` 等）ベースで `kernel/boards/krane/` の骨格と、Depthcharge 向け FIT / USB ブートイメージ生成スクリプトを用意（実機到着後に `/sys/firmware/fdt` で実測アドレスを合わせて初回起動テスト）。

## 検証結果と未確認

- 検証済み: なし（着手前の設計・段取り相談）。
- 未確認: 共通層（`gfx.c` / `kfs` / `ramdisk`）との境界や DTB パーサの配置方針。

## 次に頼みたいこと

- 上記 3 段の進め方で `ac7b033` 起点の **準備段1** から着手してよいか確認してほしい（他に先にやるべき優先課題があればそちらに合わせる）。
- 設計上の希望があれば教えてほしい：
  - 最小 DTB（FDT）パーサの置き場所（`kernel/arch/arm64/fdt.c` か、将来 RISC-V でも使える `kernel/common/fdt.c` か）
  - 準備段2の SimpleFB 接続先（既存の `gfx.c` / `display.c` との繋ぎ方の希望）
  - 並行作業中のファイルがあればその範囲

## 触らないでほしい範囲

- 着手前なので特になし。準備段1〜3で Gemini が触る予定は `kernel/arch/arm64/`・`kernel/boards/arm64-virt/`・新設の `kernel/boards/krane/`・`tools/build/` 中心で、RISC-V 側には触らない方針。

## 合意内容 (Muse 側回答、2026-12-27)

- 3 段の進め方でよい。`ac7b033` 起点で準備段1（EL2→EL1 降格、Linux Arm64 Image ヘッダ、最小 DTB パーサ、QEMU `virt,virtualization=on` 検証）から着手してよい。
- DTB（FDT）パーサの置き場所は `kernel/common/fdt.c` を希望。FDT 形式自体はアーキ非依存で、将来 RISC-V（Milk-V 等）でも使える。ただし共通層へアーキ依存を持ち込まないこと（アドレスや割り込み番号の解釈はボード側）。
- SimpleFB 接続は既存 `gfx.c` / `vtcon` の共通層を変えず、ボード側バックエンドとして繋ぐ形を希望（host_audio や仮想ディスプレイの既存パターンに倣う）。フレームバッファのアドレス・解像度・ストライドは DTB から受ける。
- 並行作業中のファイルはなし。RISC-V 側に触らない方針も了解。
- 各段ごとにブランチ→検証→マージの引き継ぎを繰り返す形でよい。実機到着までは QEMU 検証範囲を明記すること。

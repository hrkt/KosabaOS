# wm - window manager (stage 2)

## Synopsis

    wm
    wm once

## Description

手動起動のウィンドウマネージャ最小実装。画面バッファを
自分で持ち (private mmap)、desktop 背景と重なった窓枠
2 枚と下部の帯を描いて fb_flush で送る。

起動中は時計帯と LCD 端末が止まる (割り切り)。
`q` キーで終了し、表示の持ち主を返して窓枠が描き直される。
`wm once` は描いてすぐ終了する (自動解放の確認用)。
合成・フォーカス・ドラッグ・ポインタ描画は後の段。

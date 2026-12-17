#!/usr/bin/env python3
"""logo.svg と同じ図形から PNG を生成する。

正本は logo.svg で、こちらは PNG が要る場所 (favicon 等) 向けの
生成用。図形を変えたら logo.svg とこのスクリプトの両方を直す。
使い方: python3 make-logo-png.py (Pillow が要る)
"""
import math
import os

from PIL import Image, ImageChops, ImageDraw

NAVY = (24, 28, 64)      # #181c40
TEAL = (18, 178, 170)    # #12b2aa
LIGHT = (72, 205, 197)   # #48cdc5


def draw(size):
    s = 4  # アンチエイリアス用に4倍で描いて縮める
    w = size * s
    k = size / 800
    img = Image.new("RGB", (w, w), NAVY)
    d = ImageDraw.Draw(img)

    def pts(p):
        return [(x * k * s, y * k * s) for x, y in p]

    # K: 縦棒と斜線 (<) は直線のみ
    d.rectangle([140 * k * s, 120 * k * s, 235 * k * s, 680 * k * s],
                fill=TEAL)
    d.polygon(pts([(235, 400), (550, 120), (660, 120),
                   (370, 400), (660, 680), (550, 680)]), fill=TEAL)
    # サバ: 尾びれと、頭が左を向く抽象の体
    d.polygon(pts([(685, 342), (605, 400), (685, 458)]), fill=LIGHT)
    body = []
    for i in range(161):
        t = i / 160 * 2 * math.pi
        body.append((520 + 120 * math.cos(t),
                     400 + 70 * math.sin(t) * (0.70 - 0.30 * math.cos(t))))
    d.polygon(pts(body), fill=LIGHT)
    # 縞は太い2本。小さい表示でも消えない太さにする
    mask = Image.new("L", (w, w), 0)
    ImageDraw.Draw(mask).polygon(pts(body), fill=255)
    stripes = Image.new("L", (w, w), 0)
    sd = ImageDraw.Draw(stripes)
    for cx in (500, 565):
        sd.arc([(cx - 82) * k * s, 300 * k * s,
                (cx + 82) * k * s, 500 * k * s],
               start=116, end=244, fill=255,
               width=max(1, int(16 * k * s)))
    img.paste(Image.new("RGB", (w, w), NAVY), (0, 0),
              ImageChops.multiply(mask, stripes))
    return img.resize((size, size), Image.LANCZOS)


if __name__ == "__main__":
    here = os.path.dirname(os.path.abspath(__file__))
    # 512/192: manifest・PWA 用、180: apple-touch-icon、
    # 48/32/16: favicon 用
    for size in (512, 192, 180, 48, 32, 16):
        path = os.path.join(here, "logo-%d.png" % size)
        draw(size).save(path)
        print("wrote", path)

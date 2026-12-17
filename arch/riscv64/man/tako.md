# tako - 6502 emulator with Microsoft BASIC

tako は自作の 6502 エミュレータで、KosabaOS の
ユーザープログラムとして動きます。Web デモと Docker 版の
rootfs には、Microsoft BASIC (mist64/msbasic) の
basic.bin と一緒に同梱されています。

## 起動

    tako /usr/share/tako/basic.bin

起動すると BASIC が聞いてきます。

- MEMORY SIZE? と TERMINAL WIDTH? は、そのまま Enter
- キーワードと変数名は大文字で書きます
- INPUT の区切りはセミコロンです

      10 INPUT "A=";A
      20 PRINT A*2
      RUN

- 終了は ESC で Nish へ戻ります
- LOAD / SAVE はファイル名を指定します

## 出所とライセンス

- tako: https://github.com/hrkt/tako (自作、IwaC でビルド)
- Microsoft BASIC: mist64/msbasic に KosabaOS 用
  ターゲットを足して cc65 で組み立てたもの。
  cc65 はビルド道具のみです
- ライセンス表記の全文は /usr/share/licenses/tako.txt、
  出所と版は /usr/share/doc/tako/NOTICE.md にあります

#ifndef KOSABAOS_DISPLAY_H
#define KOSABAOS_DISPLAY_H

/* display.h -- 仮想ディスプレイのデバイス口
 * (doc/wasm-display-design.md)
 *
 * Wasm デモのエミュレータ (riscv-rust) 側に置いた
 * フレームバッファデバイスへ描くための最小ドライバ。
 * 実機 LCD (ST7789) に出るはずの絵 (wm の desktop、
 * vtcon の端末画面、時計帯、窓枠) を、ブラウザの
 * canvas にそのまま出すためのもの。描画の呼び出し側は
 * gfx.c (原語) と trap.c (fb_flush) で、ここは
 * レジスタと画素アパーチャへの書き込みだけを受け持つ。
 *
 * レジスタ配置 (ベース 0x1000b000、バイト単位アクセス):
 *   +0x00 ID0..ID3  読み専用。マジック "KDSP"
 *   +0x04 STATUS    読み専用。bit0 = dirty
 *                   (ホストが未回収の更新あり)
 *   +0x05 CONTROL   書き専用。bit0 = dirty を落とす、
 *                   bit1 = 全面消去
 *   +0x06 WIDTH     読み専用。320 (下位バイトから)
 *   +0x08 HEIGHT    読み専用。240
 *   +0x0a FORMAT    読み専用。1 = RGB565 リトルエンディアン
 * 画素アパーチャは 0x1000c000 から 320*240*2 バイトで、
 * 行優先 RGB565 (実機 LCD と同じ並び)。書くと dirty が
 * 立ち、ホスト (JS) が全面を受け取って canvas へ描く。
 *
 * 実機と本物の QEMU virt にはこのデバイスが無い。
 * BOARD_FEATURE_HOST_DISPLAY が 1 のボード (virt) だけが
 * 起動時にプローブし、無ければ不在として記録して従来の
 * ダミー描画 (klog 要約のみ) に落とす。0 のボード
 * (k210) はアドレスに一切触らない。 */

#include <stdint.h>

/* 起動時のプローブ。trap_init と vm_init の後、
 * スケジューラ開始前に呼ぶこと (プローブ読みの access
 * fault を trap_handler が捕まえる前提のため。bridge と
 * 同じ形)。結果をブートログへ 1 行残す */
void display_probe(void);

/* デバイスが居るか (プローブ結果) */
int display_present(void);

/* 矩形を単色で塗る (絶対座標、画面でクリップする)。
 * 居なければ何もしない */
void display_fill_rect(int x, int y, int w, int h, uint16_t color);

/* 画素列 (RGB565、行優先、1 行 w 画素) を矩形の 1 行分
 * として写す。fb_flush の行送出用で、ストライドの吸収は
 * 呼び出し側が 1 行ずつ呼ぶ形で済ませる (lcd_blit_rect
 * と同じ約束)。居なければ何もしない */
void display_blit_row(int x, int y, int w, const uint16_t *pixels);

/* 5x7 フォントで文字列を描く。クリップ領域 (cx, cy, cw,
 * ch) の内側だけに描く (lcd_draw_text_clip と同じ約束。
 * 字形表は font5x7.h を共有する)。居なければ何もしない */
void display_draw_text_clip(int x, int y, const char *s, int scale,
                            uint16_t color,
                            int cx, int cy, int cw, int ch);

/* プローブ中の access fault かを trap_handler が聞く口。
 * そうなら 1 を返し、呼び出し側が sepc を次の命令へ進める */
int display_probe_fault(uint64_t code, uint64_t stval);

#endif

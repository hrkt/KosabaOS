/* display.c -- 仮想ディスプレイのデバイス口 (display.h 参照)
 *
 * 不在判定は bridge.c と同じ形: 本物の QEMU virt で
 * 未割り当てアドレス 0x1000b000 を読むと load access
 * fault (scause 5) でトラップするので、起動時に一度だけ
 * 「プローブ中」の旗を立てて ID を読み、フォルトが来たら
 * trap_handler が display_probe_fault() で受け止めて
 * 不在と記録する。riscv-rust 上ではデバイスが居れば
 * マジック "KDSP" が読め、居なければ未実装 MMIO として
 * 0 が返る。
 *
 * 描画は画素アパーチャへの直接書き。エミュレータは
 * MMIO アクセスをバイト単位に分解するので、全面更新は
 * 153,600 回のバイト store になるが、音と違って実時間の
 * 制約は無く、遅れても絵が遅れるだけ (段0実測は
 * doc/wasm-display-design.md の追記参照)。 */

#include <stdint.h>
#include "board.h"
#include "display.h"
#include "font5x7.h"
#include "klog.h"

#define DISPLAY_W 320
#define DISPLAY_H 240

#if BOARD_FEATURE_HOST_DISPLAY

#define DISPLAY_BASE     0x1000b000UL
#define DISPLAY_APERTURE 0x1000c000UL
#define REG_ID      0x00
#define REG_CONTROL 0x05

#define CONTROL_CLEAR_FRAME 0x02

static volatile unsigned char *const display_regs =
    (volatile unsigned char *)DISPLAY_BASE;
static volatile uint16_t *const display_pixels =
    (volatile uint16_t *)DISPLAY_APERTURE;

static int display_found = 0;
static int probe_armed = 0;
static int probe_faulted = 0;

void display_probe(void)
{
    static const char magic[4] = { 'K', 'D', 'S', 'P' };
    int i;

    probe_faulted = 0;
    probe_armed = 1;
    /* ここで access fault になっても trap_handler が
     * 受け止めて次の命令へ戻す。読み捨てた値は使わない
     * (フォルトした読みの宛先レジスタは不定のため) */
    (void)display_regs[REG_ID];
    probe_armed = 0;
    if (probe_faulted) {
        display_found = 0;
        kputs("display: virtual display absent (probe fault)\n");
        return;
    }
    for (i = 0; i < 4; i++) {
        if (display_regs[REG_ID + i] != (unsigned char)magic[i]) {
            display_found = 0;
            kputs("display: virtual display absent\n");
            return;
        }
    }
    display_found = 1;
    /* 前の絵が残らないよう黒で消してから始める。
     * 窓枠や帯はこの後の描き直し (kernel.c) と
     * 各走者の cadence で描かれる */
    display_regs[REG_CONTROL] = CONTROL_CLEAR_FRAME;
    kputs("display: virtual display present\n");
}

int display_probe_fault(uint64_t code, uint64_t stval)
{
    if (probe_armed && code == 5 &&
        stval >= DISPLAY_BASE && stval < DISPLAY_BASE + 0x100) {
        probe_faulted = 1;
        return 1;
    }
    return 0;
}

int display_present(void)
{
    return display_found;
}

void display_fill_rect(int x, int y, int w, int h, uint16_t color)
{
    int x0 = x > 0 ? x : 0;
    int y0 = y > 0 ? y : 0;
    int x1 = x + w < DISPLAY_W ? x + w : DISPLAY_W;
    int y1 = y + h < DISPLAY_H ? y + h : DISPLAY_H;
    int px, py;

    if (!display_found) {
        return;
    }
    for (py = y0; py < y1; py++) {
        volatile uint16_t *row =
            display_pixels + py * DISPLAY_W;
        for (px = x0; px < x1; px++) {
            row[px] = color;
        }
    }
}

void display_blit_row(int x, int y, int w, const uint16_t *pixels)
{
    int i;

    if (!display_found || y < 0 || y >= DISPLAY_H) {
        return;
    }
    if (x < 0) {
        pixels -= x;
        w += x;
        x = 0;
    }
    if (w > DISPLAY_W - x) {
        w = DISPLAY_W - x;
    }
    if (w <= 0) {
        return;
    }
    /* アパーチャはデバイスメモリなので、memcpy の
     * ワード単位コピーでもエミュレータ側でバイト store に
     * 分解されるだけ。volatile 経由の素朴なループにして、
     * 書き込みが最適化で消えない形を明示する */
    for (i = 0; i < w; i++) {
        display_pixels[y * DISPLAY_W + x + i] = pixels[i];
    }
}

/* 矩形 (ax, ay, aw, ah) とクリップ領域 (cx, cy, cw, ch) の
 * 交わりを塗る。lcd.c の fill_intersect と同じ形 */
static void fill_intersect(int ax, int ay, int aw, int ah,
                           int cx, int cy, int cw, int ch,
                           uint16_t color)
{
    int x0 = ax > cx ? ax : cx;
    int y0 = ay > cy ? ay : cy;
    int x1 = ax + aw < cx + cw ? ax + aw : cx + cw;
    int y1 = ay + ah < cy + ch ? ay + ah : cy + ch;
    if (x1 > x0 && y1 > y0) {
        display_fill_rect(x0, y0, x1 - x0, y1 - y0, color);
    }
}

void display_draw_text_clip(int x, int y, const char *s, int scale,
                            uint16_t color,
                            int cx, int cy, int cw, int ch)
{
    if (!display_found) {
        return;
    }
    if (scale < 1) {
        scale = 1;
    }
    for (; *s; s++, x += 6 * scale) {
        const uint8_t *g = font5x7_glyph(*s);
        int col, row;
        for (col = 0; col < 5; col++) {
            for (row = 0; row < 7; row++) {
                /* 画面の最上行 (row=0) がテーブルの bit6 */
                if (g[col] & (1u << (6 - row))) {
                    fill_intersect(x + col * scale,
                                   y + row * scale,
                                   scale, scale, cx, cy, cw, ch,
                                   color);
                }
            }
        }
    }
}

#else /* !BOARD_FEATURE_HOST_DISPLAY */

/* このボードには仮想ディスプレイの置き場所が無い
 * (k210)。アドレスには一切触らず、不在として振る舞う */

void display_probe(void)
{
    kputs("display: virtual display absent (board)\n");
}

int display_probe_fault(uint64_t code, uint64_t stval)
{
    (void)code;
    (void)stval;
    return 0;
}

int display_present(void)
{
    return 0;
}

void display_fill_rect(int x, int y, int w, int h, uint16_t color)
{
    (void)x;
    (void)y;
    (void)w;
    (void)h;
    (void)color;
}

void display_blit_row(int x, int y, int w, const uint16_t *pixels)
{
    (void)x;
    (void)y;
    (void)w;
    (void)pixels;
}

void display_draw_text_clip(int x, int y, const char *s, int scale,
                            uint16_t color,
                            int cx, int cy, int cw, int ch)
{
    (void)x;
    (void)y;
    (void)s;
    (void)scale;
    (void)color;
    (void)cx;
    (void)cy;
    (void)cw;
    (void)ch;
}

#endif

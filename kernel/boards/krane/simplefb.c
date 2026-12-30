/* kernel/boards/krane/simplefb.c -- krane 用 SimpleFB バックエンド
 *
 * Depthcharge が DTB の simple-framebuffer で引き継いだ DSI LCD の
 * リニアフレームバッファを Normal Non-Cacheable (vm_map_fb) でマップし、
 * KosabaOS 共通の 320x240 論理画面を整数倍拡大＋中央配置で描く。
 *
 * シリアルケーブル無しの実機切り分け用に board_panic_display() も
 * SimpleFB 上へ赤いエラー帯として直接描画する。
 */

#include <stdint.h>
#include "display.h"
#include "font5x7.h"
#include "klog.h"
#include "panic.h"
#include "vm.h"
#include "xhci.h"

#define LOGIC_W 320
#define LOGIC_H 240

extern uint64_t boot_fb_pa;
extern uint64_t boot_fb_size;
extern uint32_t boot_fb_w;
extern uint32_t boot_fb_h;
extern uint32_t boot_fb_stride;
extern int boot_fb_format;
extern uint32_t boot_fb_rotation;
extern uint64_t boot_dtb_pa;
extern uint64_t boot_initrd_start;
extern uint64_t boot_initrd_end;
extern uint64_t boot_ramoops_console_pa;
extern void krane_psci_reset(void);

static inline uint64_t sfb_cntpct(void)
{
    uint64_t v;
    __asm__ volatile("isb; mrs %0, cntpct_el0" : "=r"(v));
    return v;
}

static inline uint64_t sfb_cntfrq(void)
{
    uint64_t v;
    __asm__ volatile("mrs %0, cntfrq_el0" : "=r"(v));
    return v != 0ULL ? v : 13000000ULL;
}

/* 実機 krane 切り分け (案 A、自前判断・SoC 固有レジスタ不使用):
 * coreboot LB_TAG_FRAMEBUFFER.physical_address == 0 の場合、cbmem -c 実測で
 * Depthcharge が占有していた 0x80000000..0x81180000 (17.5 MiB) に 1 MiB 単位の
 * 識別カラー帯を書き込み、表示 DMA が生きているか・先頭オフセットがどこかを実測する。
 * あわせて 6 秒間 USB キーボード入力を監視して ramoops へ記録し、PSCI SYSTEM_RESET で
 * ChromeOS へ自動復帰して /sys/fs/pstore/console-ramoops-0 を回収できるようにする。 */
static void krane_diag_paint_fb(void)
{
    static const uint32_t colors[18] = {
        0x00FF0000U, /* m=0  0x80000000: 赤 */
        0x0000FF00U, /* m=1  0x80100000: 緑 */
        0x000000FFU, /* m=2  0x80200000: 青 */
        0x00FFFF00U, /* m=3  0x80300000: 黄 */
        0x0000FFFFU, /* m=4  0x80400000: シアン */
        0x00FF00FFU, /* m=5  0x80500000: マゼンタ */
        0x00FFFFFFU, /* m=6  0x80600000: 白 */
        0x00FF8000U, /* m=7  0x80700000: オレンジ */
        0x0080FF00U, /* m=8  0x80800000: 黄緑 */
        0x000080FFU, /* m=9  0x80900000: 水色 */
        0x008000FFU, /* m=10 0x80A00000: 紫 */
        0x00FF0080U, /* m=11 0x80B00000: ピンク */
        0x00800000U, /* m=12 0x80C00000: 暗赤 */
        0x00008000U, /* m=13 0x80D00000: 暗緑 */
        0x00000080U, /* m=14 0x80E00000: 暗青 */
        0x00808000U, /* m=15 0x80F00000: 暗黄 */
        0x00008080U, /* m=16 0x81000000: 暗シアン */
        0x00808080U  /* m=17 0x81100000: 灰 */
    };
    uint64_t m;

    kputs("krane-diag: mapping 0x80000000..0x81200000 (NC) for FB scanout test\n");
    vm_map_fb(0x80000000ULL, 0x01200000ULL);

    for (m = 0ULL; m < 18ULL; m++) {
        uint64_t base = 0x80000000ULL + m * 0x100000ULL;
        uint64_t len = (m == 17ULL) ? 0x80000ULL : 0x100000ULL;
        volatile uint32_t *p;
        uint64_t i, words = len / 4ULL;
        uint32_t c = colors[m];

        /* DTB や initrd と重なるスライスは安全のためスキップ */
        if (boot_dtb_pa != 0ULL && boot_dtb_pa >= base && boot_dtb_pa < base + len) {
            continue;
        }
        if (boot_initrd_start != 0ULL && boot_initrd_start < base + len &&
            boot_initrd_end > base) {
            continue;
        }
        p = (volatile uint32_t *)(uintptr_t)base;
        /* 各 1 MiB の先頭 4 KiB は黒区切り、残りを識別色で塗る */
        for (i = 0ULL; i < 1024ULL && i < words; i++) {
            p[i] = 0x00000000U;
        }
        for (; i < words; i++) {
            p[i] = c;
        }
    }
    __asm__ volatile("dsb sy" ::: "memory");
    kputs("krane-diag: FB color stripes painted; starting xhci_init...\n");
}

static void krane_diag_poll_and_reset(void)
{
    uint64_t end_tick;
    int key_count = 0;

    kputs("krane-diag: xhci_init done; xhci_kbd_present=");
    kput_dec((uint64_t)xhci_kbd_present());
    kputs("\nkrane-diag: polling USB keyboard for 6s before PSCI SYSTEM_RESET...\n");

    end_tick = sfb_cntpct() + sfb_cntfrq() * 6ULL;
    while (sfb_cntpct() < end_tick) {
        int kc = xhci_kbd_try_getc();
        if (kc >= 0) {
            kputs("krane-diag: kbd key=0x");
            kput_hex((uint64_t)(unsigned int)kc);
            if (kc >= 0x20 && kc < 0x7F) {
                kputs(" ('");
                kputc((char)kc);
                kputs("')");
            }
            kputc('\n');
            key_count++;
        }
    }

    kputs("krane-diag: done (keys=");
    kput_dec((uint64_t)key_count);
    kputs("), invoking PSCI SYSTEM_RESET\n");
    krane_psci_reset();
}

static int sfb_ready;
static uint8_t *sfb_base;
static uint32_t sfb_stride;
static uint32_t sfb_phys_w;
static uint32_t sfb_phys_h;
static uint32_t sfb_rot;
static int sfb_scale;
static int sfb_ox;
static int sfb_oy;
static int sfb_fmt;

static uint32_t rgb565_to_x8r8g8b8(uint16_t c)
{
    uint32_t r = (uint32_t)((c >> 11) & 0x1FU);
    uint32_t g = (uint32_t)((c >> 5) & 0x3FU);
    uint32_t b = (uint32_t)(c & 0x1FU);
    r = (r << 3) | (r >> 2);
    g = (g << 2) | (g >> 4);
    b = (b << 3) | (b >> 2);
    return (r << 16) | (g << 8) | b;
}

static uint32_t rgb565_to_x8b8g8r8(uint16_t c)
{
    uint32_t r = (uint32_t)((c >> 11) & 0x1FU);
    uint32_t g = (uint32_t)((c >> 5) & 0x3FU);
    uint32_t b = (uint32_t)(c & 0x1FU);
    r = (r << 3) | (r >> 2);
    g = (g << 2) | (g >> 4);
    b = (b << 3) | (b >> 2);
    return (b << 16) | (g << 8) | r;
}

static inline void put_raw_pixel(int px, int py, uint16_t c565, uint32_t c32)
{
    uint8_t *row = sfb_base + (uint64_t)py * (uint64_t)sfb_stride;
    if (sfb_fmt == 3) {
        ((volatile uint16_t *)row)[px] = c565;
    } else {
        ((volatile uint32_t *)row)[px] = c32;
    }
}

/* 回転角 (0/90/180/270、Devicetree panel-common.yaml 準拠) に従い
 * 論理横向き座標 (lx, ly) を物理フレームバッファ座標 (px, py) へ写像する */
static inline void put_rot_pixel(int lx, int ly, uint16_t c565, uint32_t c32)
{
    int px, py;
    if (sfb_rot == 270U) {
        px = (int)sfb_phys_w - 1 - ly;
        py = lx;
    } else if (sfb_rot == 90U) {
        px = ly;
        py = (int)sfb_phys_h - 1 - lx;
    } else if (sfb_rot == 180U) {
        px = (int)sfb_phys_w - 1 - lx;
        py = (int)sfb_phys_h - 1 - ly;
    } else {
        px = lx;
        py = ly;
    }
    put_raw_pixel(px, py, c565, c32);
}

void display_probe(void)
{
    int sx, sy;
    uint32_t eff_w, eff_h;
    uint32_t y, x;

    sfb_ready = 0;
    if (boot_fb_pa == 0ULL || boot_fb_format == 0 ||
        boot_fb_w == 0U || boot_fb_h == 0U ||
        boot_fb_stride == 0U) {
        kputs("display: simplefb absent (krane)\n");
        if (boot_ramoops_console_pa != 0ULL) {
            krane_diag_paint_fb();
        }
        xhci_init();
        if (boot_ramoops_console_pa != 0ULL) {
            krane_diag_poll_and_reset();
        }
        return;
    }

    sfb_rot = boot_fb_rotation;
    eff_w = (sfb_rot == 90U || sfb_rot == 270U) ? boot_fb_h : boot_fb_w;
    eff_h = (sfb_rot == 90U || sfb_rot == 270U) ? boot_fb_w : boot_fb_h;
    if (eff_w < LOGIC_W || eff_h < LOGIC_H) {
        kputs("display: simplefb too small (krane)\n");
        xhci_init();
        return;
    }

    vm_map_fb(boot_fb_pa, boot_fb_size);

    sx = (int)(eff_w / LOGIC_W);
    sy = (int)(eff_h / LOGIC_H);
    sfb_scale = (sx < sy) ? sx : sy;
    if (sfb_scale < 1) {
        sfb_scale = 1;
    }
    sfb_ox = ((int)eff_w - LOGIC_W * sfb_scale) / 2;
    sfb_oy = ((int)eff_h - LOGIC_H * sfb_scale) / 2;
    sfb_base = (uint8_t *)(uintptr_t)boot_fb_pa;
    sfb_stride = boot_fb_stride;
    sfb_phys_w = boot_fb_w;
    sfb_phys_h = boot_fb_h;
    sfb_fmt = boot_fb_format;

    for (y = 0; y < boot_fb_h; y++) {
        uint8_t *row = sfb_base + (uint64_t)y * (uint64_t)sfb_stride;
        if (sfb_fmt == 3) {
            volatile uint16_t *p = (volatile uint16_t *)row;
            for (x = 0; x < boot_fb_w; x++) {
                p[x] = 0;
            }
        } else {
            volatile uint32_t *p = (volatile uint32_t *)row;
            for (x = 0; x < boot_fb_w; x++) {
                p[x] = 0;
            }
        }
    }

    sfb_ready = 1;
    /* 到達点 2 (MMU + vm_map_fb 完了、xHCI 初期化前): 黄色帯と起動メッセージを描く。
     * xHCI 初期化中にハングや例外が起きても画面が真っ黒のままにならないようにする。 */
    display_fill_rect(0, 0, LOGIC_W, 24, 0xCC00U); /* 暗い黄色帯 */
    display_draw_text_clip(6, 4, "KOSABAOS KRANE: VM+FB OK", 1, 0xFFFFU,
                           0, 0, LOGIC_W, 24);
    display_draw_text_clip(6, 14, "INIT XHCI...", 1, 0xFFE0U,
                           0, 0, LOGIC_W, 24);
    kputs("display: simplefb ");
    kput_dec(boot_fb_w);
    kputc('x');
    kput_dec(boot_fb_h);
    kputs(" rot=");
    kput_dec(sfb_rot);
    kputs(" (scale ");
    kput_dec((uint64_t)sfb_scale);
    kputs("x)\n");
    xhci_init();
    /* 到達点 3 (xHCI 初期化完了): 緑帯とキーボード有無を描く */
    display_fill_rect(0, 24, LOGIC_W, 20, 0x0400U); /* 暗い緑帯 */
    display_draw_text_clip(6, 30,
                           xhci_kbd_present() ? "XHCI OK (USB KBD READY)"
                                              : "XHCI DONE (NO USB KBD)",
                           1, 0xFFFFU, 0, 24, LOGIC_W, 20);
}

int display_probe_fault(uint64_t code, uint64_t stval)
{
    (void)code;
    (void)stval;
    return 0;
}

int display_present(void)
{
    return sfb_ready;
}

void display_fill_rect(int x, int y, int w, int h, uint16_t color)
{
    int x0 = x > 0 ? x : 0;
    int y0 = y > 0 ? y : 0;
    int x1 = x + w < LOGIC_W ? x + w : LOGIC_W;
    int y1 = y + h < LOGIC_H ? y + h : LOGIC_H;
    int px0, py0, px1, py1, px, py;
    uint32_t c32;

    if (!sfb_ready || x0 >= x1 || y0 >= y1) {
        return;
    }
    c32 = (sfb_fmt == 2) ? rgb565_to_x8b8g8r8(color) : rgb565_to_x8r8g8b8(color);
    px0 = sfb_ox + x0 * sfb_scale;
    py0 = sfb_oy + y0 * sfb_scale;
    px1 = sfb_ox + x1 * sfb_scale;
    py1 = sfb_oy + y1 * sfb_scale;
    if (sfb_rot == 0U) {
        for (py = py0; py < py1; py++) {
            uint8_t *row = sfb_base + (uint64_t)py * (uint64_t)sfb_stride;
            if (sfb_fmt == 3) {
                volatile uint16_t *p = (volatile uint16_t *)row;
                for (px = px0; px < px1; px++) {
                    p[px] = color;
                }
            } else {
                volatile uint32_t *p = (volatile uint32_t *)row;
                for (px = px0; px < px1; px++) {
                    p[px] = c32;
                }
            }
        }
    } else {
        for (py = py0; py < py1; py++) {
            for (px = px0; px < px1; px++) {
                put_rot_pixel(px, py, color, c32);
            }
        }
    }
}

void display_blit_row(int x, int y, int w, const uint16_t *pixels)
{
    int i, dx, dy;

    if (!sfb_ready || y < 0 || y >= LOGIC_H) {
        return;
    }
    if (x < 0) {
        pixels -= x;
        w += x;
        x = 0;
    }
    if (w > LOGIC_W - x) {
        w = LOGIC_W - x;
    }
    if (w <= 0) {
        return;
    }
    for (i = 0; i < w; i++) {
        uint16_t c565 = pixels[i];
        uint32_t c32 = (sfb_fmt == 2) ? rgb565_to_x8b8g8r8(c565)
                                      : rgb565_to_x8r8g8b8(c565);
        int bx = sfb_ox + (x + i) * sfb_scale;
        int by = sfb_oy + y * sfb_scale;
        for (dy = 0; dy < sfb_scale; dy++) {
            for (dx = 0; dx < sfb_scale; dx++) {
                put_rot_pixel(bx + dx, by + dy, c565, c32);
            }
        }
    }
}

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
    if (!sfb_ready) {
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

static void fmt_hex64(char *buf, uint64_t v)
{
    static const char hex[] = "0123456789abcdef";
    int i;
    buf[0] = '0';
    buf[1] = 'x';
    for (i = 0; i < 16; i++) {
        buf[2 + i] = hex[(v >> ((15 - i) * 4)) & 0xFU];
    }
    buf[18] = '\0';
}

void board_panic_display(uint64_t scause, uint64_t sepc, uint64_t stval)
{
    char h[20];
    kputs("\n=== KOSABAOS PANIC (krane) ===\nESR=");
    kput_hex(scause);
    kputs(" ELR=");
    kput_hex(sepc);
    kputs(" FAR=");
    kput_hex(stval);
    kputc('\n');
    if (!sfb_ready) {
        if (boot_ramoops_console_pa != 0ULL) {
            krane_psci_reset();
        }
        return;
    }
    display_fill_rect(0, 0, LOGIC_W, 48, 0x8000U); /* 暗い赤帯 */
    display_draw_text_clip(6, 4, "KOSABAOS PANIC (krane)", 1, 0xFFFFU,
                           0, 0, LOGIC_W, 48);
    fmt_hex64(h, scause);
    display_draw_text_clip(6, 14, "ESR:", 1, 0xFFE0U, 0, 0, LOGIC_W, 48);
    display_draw_text_clip(36, 14, h, 1, 0xFFFFU, 0, 0, LOGIC_W, 48);
    fmt_hex64(h, sepc);
    display_draw_text_clip(6, 24, "ELR:", 1, 0xFFE0U, 0, 0, LOGIC_W, 48);
    display_draw_text_clip(36, 24, h, 1, 0xFFFFU, 0, 0, LOGIC_W, 48);
    fmt_hex64(h, stval);
    display_draw_text_clip(6, 34, "FAR:", 1, 0xFFE0U, 0, 0, LOGIC_W, 48);
    display_draw_text_clip(36, 34, h, 1, 0xFFFFU, 0, 0, LOGIC_W, 48);
}

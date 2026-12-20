/* lcd.c (k210) -- Maix Dock の LCD (ST7789) ドライバ。
 *
 * spike-k210/step4-lcd で実機検証したドライバの本体移植版。
 * 配線・転送方式・落とし穴の詳細は doc/k210-lcd-driver.md。
 * 要点だけ再掲:
 *   - CS=IO36/SPI0_SS3、CLK=IO39、RST=IO37/GPIOHS30、DC=IO38/GPIOHS31
 *   - データ線は sysctl の spi0_dvp_data で DVP 側へ出す
 *   - 転送は SPI0 octal (コマンド=instruction フェーズ、
 *     データ=address フェーズ)
 *   - コマンドのパラメータは 8bit address フェーズでは届かない。
 *     16bit フェーズに 2 バイトずつ詰めて送る (st7789_params)
 *   - 画素は窓ごとに 1 本の連続ストリームで送る
 */

#include <stdint.h>
#include "lcd.h"
#include "time.h"
#include "klog.h"
#include "panic.h"
#include "splash_logo.h"
#include "font5x7.h"  /* 5x7 フォント表 (display.c と共有) */

#define REG32(addr) (*(volatile uint32_t *)(addr))

#define FPIOA_BASE 0x502B0000

static void delay_ms(uint32_t ms) {
    /* 390MHz でおよそ 1ms になる雑なビジーループ (初期化待ち用) */
    for (volatile uint32_t i = 0; i < ms * 130000u; i++) {
    }
}

/* ---- GPIOHS (RST / DC 用) ---- */
#define GPIOHS_OUTPUT_EN REG32(0x38001008)
#define GPIOHS_OUTPUT_VAL REG32(0x3800100C)
#define PIN_RST 30  /* GPIOHS30 = IO37 */
#define PIN_DC  31  /* GPIOHS31 = IO38 */

static void gpiohs_out(int pin, int val) {
    GPIOHS_OUTPUT_EN |= (1u << pin);
    if (val)
        GPIOHS_OUTPUT_VAL |= (1u << pin);
    else
        GPIOHS_OUTPUT_VAL &= ~(1u << pin);
}

/* ---- SPI0 (DesignWare SSI, 0x52000000) ---- */
#define SPI0 0x52000000
#define SPI_CTRLR0    REG32(SPI0 + 0x00)
#define SPI_SSIENR    REG32(SPI0 + 0x08)
#define SPI_SER       REG32(SPI0 + 0x10)
#define SPI_BAUDR     REG32(SPI0 + 0x14)
#define SPI_TXFLR     REG32(SPI0 + 0x20)
#define SPI_SR        REG32(SPI0 + 0x28)
#define SPI_IMR       REG32(SPI0 + 0x2C)
#define SPI_DMACR     REG32(SPI0 + 0x4C)
#define SPI_DMATDLR   REG32(SPI0 + 0x50)
#define SPI_DMARDLR   REG32(SPI0 + 0x54)
#define SPI_DR        REG32(SPI0 + 0x60)
/* 非標準転送 (octal) の制御レジスタ (SDK spi.h でオフセット 0xF4) */
#define SPI_XFER_CTRL REG32(SPI0 + 0xF4)

static void spi_init_octal(uint32_t data_bits) {
    if (SPI_BAUDR == 0) SPI_BAUDR = 0x14;
    SPI_IMR = 0;
    SPI_DMACR = 0;
    SPI_DMATDLR = 0x10;
    SPI_DMARDLR = 0;
    SPI_SER = 0;
    SPI_SSIENR = 0;
    /* mode0, FF_OCTAL=3 (frf 21), TMOD=1 (送信のみ), dfs (16) */
    SPI_CTRLR0 = (3u << 21) | (1u << 8) | ((data_bits - 1) << 16);
    SPI_XFER_CTRL = 0;
}

static void spi_non_standard(uint32_t inst_bits, uint32_t addr_bits) {
    uint32_t inst_l = (inst_bits == 8) ? 2 : 0;
    SPI_XFER_CTRL = (inst_l << 8) | ((addr_bits / 4) << 2) | 2u;
}

static void spi_send(const uint32_t *vals, uint32_t count) {
    SPI_SSIENR = 1;
    SPI_SER = 1u << 3; /* SS3 */
    uint32_t i = 0;
    while (i < count) {
        uint32_t room = 32 - SPI_TXFLR;
        while (room-- && i < count) {
            SPI_DR = vals[i++];
        }
    }
    while ((SPI_SR & 0x05) != 0x04) {
    }
    SPI_SER = 0;
    SPI_SSIENR = 0;
}

/* ---- ST7789 への送信 (変換はこの 2 つに閉じる) ---- */

static void st7789_cmd(uint32_t cmd) {
    gpiohs_out(PIN_DC, 0);
    spi_init_octal(8);
    spi_non_standard(8, 0);
    spi_send(&cmd, 1);
}

/* パラメータ列を 16bit address フェーズで送る。2 バイトを
 * 1 つの uint16 (上位が先) に詰め、奇数長は末尾 0x00
 * (パネル側では NOP として捨てられる) で偶数にする */
static void st7789_params(const uint8_t *d, uint32_t len) {
    uint32_t vals[4];
    uint32_t n = 0;
    for (uint32_t i = 0; i < len; i += 2) {
        uint32_t hi = d[i];
        uint32_t lo = (i + 1 < len) ? d[i + 1] : 0x00;
        vals[n++] = (hi << 8) | lo;
    }
    gpiohs_out(PIN_DC, 1);
    spi_init_octal(16);
    spi_non_standard(0, 16);
    spi_send(vals, n);
}

static void st7789_set_window(uint32_t x0, uint32_t y0, uint32_t x1, uint32_t y1) {
    uint8_t d[4];
    d[0] = (x0 >> 8) & 0xFF; d[1] = x0 & 0xFF; d[2] = (x1 >> 8) & 0xFF; d[3] = x1 & 0xFF;
    st7789_cmd(0x2A); /* CASET */
    st7789_params(d, 4);
    d[0] = (y0 >> 8) & 0xFF; d[1] = y0 & 0xFF; d[2] = (y1 >> 8) & 0xFF; d[3] = y1 & 0xFF;
    st7789_cmd(0x2B); /* RASET */
    st7789_params(d, 4);
    st7789_cmd(0x2C); /* RAMWR */
}

/* ---- 公開 API ---- */

void lcd_init(void) {
    REG32(FPIOA_BASE + 36 * 4) = 15 | 0x1F00;  /* SPI0_SS3 */
    REG32(FPIOA_BASE + 39 * 4) = 17 | 0x1F00;  /* SPI0_SCLK */
    REG32(FPIOA_BASE + 37 * 4) = 54 | 0x1F00;  /* GPIOHS30 (RST) */
    REG32(FPIOA_BASE + 38 * 4) = 55 | 0x1F00;  /* GPIOHS31 (DC) */

    REG32(0x50440028) |= (1u << 5);        /* clk_en_cent.apb2 */
    REG32(0x5044002C) |= (1u << 6);        /* clk_en_peri.spi0 */
    REG32(0x5044003C) &= ~0xFFu;           /* SPI0 threshold = 0 */
    REG32(0x50440054) |= (1u << 10);       /* misc.spi_dvp_data_enable */
    SPI_BAUDR = 26;                        /* 390MHz / 26 = 15MHz */

    gpiohs_out(PIN_DC, 1);
    gpiohs_out(PIN_RST, 1);
    gpiohs_out(PIN_RST, 0);
    spi_init_octal(8);
    delay_ms(50);
    gpiohs_out(PIN_RST, 1);
    delay_ms(50);

    st7789_cmd(0x01);         /* SWRESET */
    delay_ms(50);
    st7789_cmd(0x11);         /* SLPOUT */
    delay_ms(120);
    st7789_cmd(0x3A);         /* COLMOD: RGB565 */
    { uint8_t v = 0x55; st7789_params(&v, 1); }
    delay_ms(10);
    st7789_cmd(0x36);         /* MADCTL: DIR_YX_RLDU = 0xA0 (横向き) */
    { uint8_t v = 0xA0; st7789_params(&v, 1); }
    st7789_cmd(0x13);         /* NORON */
    delay_ms(10);
    st7789_cmd(0x29);         /* DISPON */
}

void lcd_fill_rect(uint32_t x, uint32_t y, uint32_t w, uint32_t h, uint16_t color) {
    if (w == 0 || h == 0) return;
    st7789_set_window(x, y, x + w - 1, y + h - 1);
    /* 窓の中を 1 本の連続ストリームで塗る */
    gpiohs_out(PIN_DC, 1);
    spi_init_octal(16);
    spi_non_standard(0, 16);
    SPI_SSIENR = 1;
    SPI_SER = 1u << 3;
    uint32_t n = w * h;
    uint32_t i = 0;
    while (i < n) {
        uint32_t room = 32 - SPI_TXFLR;
        while (room-- && i < n) {
            SPI_DR = color;
            i++;
        }
    }
    while ((SPI_SR & 0x05) != 0x04) {
    }
    SPI_SER = 0;
    SPI_SSIENR = 0;
}

void lcd_blit_rect(uint32_t x, uint32_t y, uint32_t w, uint32_t h,
                   const uint16_t *pixels) {
    if (w == 0 || h == 0) return;
    st7789_set_window(x, y, x + w - 1, y + h - 1);
    /* lcd_fill_rect と同じ連続ストリームで、画素列を
     * そのまま流す (SPI ポーリング。DMA 化は将来の余地) */
    gpiohs_out(PIN_DC, 1);
    spi_init_octal(16);
    spi_non_standard(0, 16);
    SPI_SSIENR = 1;
    SPI_SER = 1u << 3;
    uint32_t n = w * h;
    uint32_t i = 0;
    while (i < n) {
        uint32_t room = 32 - SPI_TXFLR;
        while (room-- && i < n) {
            SPI_DR = pixels[i];
            i++;
        }
    }
    while ((SPI_SR & 0x05) != 0x04) {
    }
    SPI_SER = 0;
    SPI_SSIENR = 0;
}

/* 5x7 フォント表は font5x7.h へ切り出した
 * (仮想ディスプレイ display.c と共有するため)。
 * 字形データは従来どおり ssd1315.c・dsfont.c と
 * バイト同一に保つ約束 */
static const uint8_t *glyph(char c)
{
    return font5x7_glyph(c);
}

void lcd_draw_text(uint32_t x, uint32_t y, const char *s, uint32_t scale, uint16_t color) {
    for (; *s; s++, x += 6 * scale) {
        const uint8_t *g = glyph(*s);
        for (int col = 0; col < 5; col++) {
            for (int row = 0; row < 7; row++) {
                /* 画面の最上行 (row=0) がテーブルの bit6 */
                if (g[col] & (1u << (6 - row))) {
                    lcd_fill_rect(x + col * scale, y + row * scale, scale, scale, color);
                }
            }
        }
    }
}

/* 矩形 (ax, ay, aw, ah) とクリップ領域 (cx, cy, cw, ch) の
 * 交わりを塗る。交わりが無ければ何もしない */
static void fill_intersect(uint32_t ax, uint32_t ay, uint32_t aw,
                           uint32_t ah, uint32_t cx, uint32_t cy,
                           uint32_t cw, uint32_t ch, uint16_t color) {
    uint32_t x0 = ax > cx ? ax : cx;
    uint32_t y0 = ay > cy ? ay : cy;
    uint32_t x1 = ax + aw < cx + cw ? ax + aw : cx + cw;
    uint32_t y1 = ay + ah < cy + ch ? ay + ah : cy + ch;
    if (x1 > x0 && y1 > y0) {
        lcd_fill_rect(x0, y0, x1 - x0, y1 - y0, color);
    }
}

/* lcd_draw_text と同じ描画を、クリップ領域 (cx, cy, cw, ch)
 * の内側だけで行う (画面表示の窓用、doc/gfx-design.md)。
 * 字形 1 ブロック (scale x scale) ごとに交わりを塗るので、
 * ブロックの一部だけが領域に掛かる場合もその分だけ出る */
void lcd_draw_text_clip(uint32_t x, uint32_t y, const char *s,
                        uint32_t scale, uint16_t color,
                        uint32_t cx, uint32_t cy, uint32_t cw,
                        uint32_t ch) {
    for (; *s; s++, x += 6 * scale) {
        const uint8_t *g = glyph(*s);
        for (int col = 0; col < 5; col++) {
            for (int row = 0; row < 7; row++) {
                if (g[col] & (1u << (6 - row))) {
                    fill_intersect(x + (uint32_t)col * scale,
                                   y + (uint32_t)row * scale,
                                   scale, scale, cx, cy, cw, ch,
                                   color);
                }
            }
        }
    }
}

uint32_t lcd_draw_u32(uint32_t x, uint32_t y, uint64_t v, uint32_t scale,
                      uint16_t color) {
    char buf[24];
    int n = 0;
    if (v == 0) {
        buf[n++] = '0';
    } else {
        char rev[24];
        int m = 0;
        while (v > 0) {
            rev[m++] = (char)('0' + (v % 10));
            v /= 10;
        }
        while (m > 0) buf[n++] = rev[--m];
    }
    buf[n] = '\0';
    lcd_draw_text(x, y, buf, scale, color);
    return (uint32_t)n * 6 * scale;
}


/* ---- スプラッシュのロゴ (ビットマップ) ----
 * 固定内容はフォントで描かず、生成済みビットマップ
 * (splash_logo.h、gen_splash_logo.py が作る) を blit する
 * (doc/userland-design.md 決定 2)。横方向のランごとに
 * 1 回の fill で送る */
void lcd_draw_logo(uint32_t x, uint32_t y, uint16_t color)
{
    uint32_t row, col;
    for (row = 0; row < SPLASH_LOGO_H; row++) {
        col = 0;
        while (col < SPLASH_LOGO_W) {
            uint32_t start;
            while (col < SPLASH_LOGO_W &&
                   !((splash_logo_bits[row * (SPLASH_LOGO_W / 8) +
                                       col / 8] >>
                      (7 - col % 8)) & 1)) {
                col++;
            }
            if (col >= SPLASH_LOGO_W) {
                break;
            }
            start = col;
            while (col < SPLASH_LOGO_W &&
                   ((splash_logo_bits[row * (SPLASH_LOGO_W / 8) +
                                      col / 8] >>
                     (7 - col % 8)) & 1)) {
                col++;
            }
            lcd_fill_rect(x + start, y + row, col - start, 1, color);
        }
    }
}

/* ---- クラッシュ表示専用の最小フォント ----
 * doc/userland-design.md 決定 3 の例外: 通常表示のフォントは
 * カーネルに置かないが、クラッシュ表示のためだけに、数字と
 * 大文字の一部 (PANIC / SCAUSE / SEPC / STVAL のラベルと
 * 16 進表示に要る字) だけの小さな表を 1 つ持つ。通常表示や
 * スプラッシュには使わない。字形は上の 5x7 表と同じ値 */
static const uint8_t *panic_glyph(char c)
{
    static const char chars[] = "0123456789ABCDEFILNPSTUV";
    static const uint8_t tab[][5] = {
        {0x3E, 0x45, 0x49, 0x51, 0x3E},  /* 0 */
        {0x00, 0x21, 0x7F, 0x01, 0x00},  /* 1 */
        {0x21, 0x43, 0x45, 0x49, 0x31},  /* 2 */
        {0x22, 0x41, 0x49, 0x49, 0x36},  /* 3 */
        {0x0C, 0x14, 0x24, 0x7F, 0x04},  /* 4 */
        {0x72, 0x51, 0x51, 0x51, 0x4E},  /* 5 */
        {0x3E, 0x49, 0x49, 0x49, 0x06},  /* 6 */
        {0x40, 0x40, 0x4F, 0x50, 0x60},  /* 7 */
        {0x36, 0x49, 0x49, 0x49, 0x36},  /* 8 */
        {0x30, 0x49, 0x49, 0x49, 0x3E},  /* 9 */
        {0x3F, 0x48, 0x48, 0x48, 0x3F},  /* A */
        {0x7F, 0x49, 0x49, 0x49, 0x36},  /* B */
        {0x3E, 0x41, 0x41, 0x41, 0x22},  /* C */
        {0x7F, 0x41, 0x41, 0x41, 0x3E},  /* D */
        {0x7F, 0x49, 0x49, 0x49, 0x41},  /* E */
        {0x7F, 0x48, 0x48, 0x48, 0x40},  /* F */
        {0x00, 0x41, 0x7F, 0x41, 0x00},  /* I */
        {0x7F, 0x01, 0x01, 0x01, 0x01},  /* L */
        {0x7F, 0x30, 0x08, 0x06, 0x7F},  /* N */
        {0x7F, 0x48, 0x48, 0x48, 0x30},  /* P */
        {0x31, 0x49, 0x49, 0x49, 0x46},  /* S */
        {0x40, 0x40, 0x7F, 0x40, 0x40},  /* T */
        {0x7E, 0x01, 0x01, 0x01, 0x7E},  /* U */
        {0x7C, 0x02, 0x01, 0x02, 0x7C},  /* V */
    };
    static const uint8_t blank[5] = {0, 0, 0, 0, 0};
    int i;
    for (i = 0; chars[i] != '\0'; i++) {
        if (chars[i] == c) {
            return tab[i];
        }
    }
    return blank;
}

static void panic_text(uint32_t x, uint32_t y, const char *s,
                       uint32_t scale, uint16_t color)
{
    for (; *s; s++, x += 6 * scale) {
        const uint8_t *g = panic_glyph(*s);
        int col, row;
        for (col = 0; col < 5; col++) {
            for (row = 0; row < 7; row++) {
                if (g[col] & (1u << (6 - row))) {
                    lcd_fill_rect(x + col * scale, y + row * scale,
                                  scale, scale, color);
                }
            }
        }
    }
}

static void panic_hex64(uint32_t x, uint32_t y, uint64_t v,
                        uint32_t scale, uint16_t color)
{
    char buf[17];
    int i;
    for (i = 0; i < 16; i++) {
        int d = (int)((v >> ((15 - i) * 4)) & 0xF);
        buf[i] = (char)(d < 10 ? '0' + d : 'A' + d - 10);
    }
    buf[16] = '\0';
    panic_text(x, y, buf, scale, color);
}

/* カーネルが例外で止まるときの画面 (panic.h の実体)。
 * シリアルの "trap: exception" 行と同じ 3 つの値を、
 * 暗赤色の画面に最小フォントで出す */
void board_panic_display(uint64_t scause, uint64_t sepc,
                         uint64_t stval)
{
    uint16_t fg = LCD_RGB(255, 150, 150);
    lcd_fill_rect(0, 0, LCD_WIDTH, LCD_HEIGHT, LCD_RGB(72, 10, 10));
    panic_text(28, 24, "PANIC", 5, fg);
    panic_text(28, 92, "SCAUSE", 2, fg);
    panic_hex64(28, 112, scause, 2, fg);
    panic_text(28, 142, "SEPC", 2, fg);
    panic_hex64(28, 162, sepc, 2, fg);
    panic_text(28, 192, "STVAL", 2, fg);
    panic_hex64(28, 212, stval, 2, fg);
}

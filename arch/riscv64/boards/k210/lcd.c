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

/* ---- 5x7 フォント ----
 * 列バイトの並び: 1 文字 = 5 バイト (左の列から)、各バイトの
 * bit0 が最下行、bit6 が最上行。表は行文字列から機械生成し、
 * ASCII アートへ再描画して全字形を検品済み (2026-11-03)。
 * 直すときは同じ手順で検品すること。 */
static const uint8_t *glyph(char c) {
    static const uint8_t blank[5] = {0, 0, 0, 0, 0};
    static const uint8_t gA[5] = {0x3F, 0x48, 0x48, 0x48, 0x3F};  /* A */
    static const uint8_t gB[5] = {0x7F, 0x49, 0x49, 0x49, 0x36};  /* B */
    static const uint8_t gC[5] = {0x3E, 0x41, 0x41, 0x41, 0x22};  /* C */
    static const uint8_t gD[5] = {0x7F, 0x41, 0x41, 0x41, 0x3E};  /* D */
    static const uint8_t gE[5] = {0x7F, 0x49, 0x49, 0x49, 0x41};  /* E */
    static const uint8_t gF[5] = {0x7F, 0x48, 0x48, 0x48, 0x40};  /* F */
    static const uint8_t gG[5] = {0x3E, 0x41, 0x49, 0x49, 0x2E};  /* G */
    static const uint8_t gH[5] = {0x7F, 0x08, 0x08, 0x08, 0x7F};  /* H */
    static const uint8_t gI[5] = {0x00, 0x41, 0x7F, 0x41, 0x00};  /* I */
    static const uint8_t gJ[5] = {0x02, 0x01, 0x41, 0x41, 0x7E};  /* J */
    static const uint8_t gK[5] = {0x7F, 0x08, 0x14, 0x22, 0x41};  /* K */
    static const uint8_t gL[5] = {0x7F, 0x01, 0x01, 0x01, 0x01};  /* L */
    static const uint8_t gM[5] = {0x7F, 0x20, 0x18, 0x20, 0x7F};  /* M */
    static const uint8_t gN[5] = {0x7F, 0x30, 0x08, 0x06, 0x7F};  /* N */
    static const uint8_t gO[5] = {0x3E, 0x41, 0x41, 0x41, 0x3E};  /* O */
    static const uint8_t gP[5] = {0x7F, 0x48, 0x48, 0x48, 0x30};  /* P */
    static const uint8_t gQ[5] = {0x3E, 0x41, 0x45, 0x42, 0x3D};  /* Q */
    static const uint8_t gR[5] = {0x7F, 0x48, 0x4C, 0x4A, 0x31};  /* R */
    static const uint8_t gS[5] = {0x31, 0x49, 0x49, 0x49, 0x46};  /* S */
    static const uint8_t gT[5] = {0x40, 0x40, 0x7F, 0x40, 0x40};  /* T */
    static const uint8_t gU[5] = {0x7E, 0x01, 0x01, 0x01, 0x7E};  /* U */
    static const uint8_t gV[5] = {0x7C, 0x02, 0x01, 0x02, 0x7C};  /* V */
    static const uint8_t gW[5] = {0x7F, 0x02, 0x0C, 0x02, 0x7F};  /* W */
    static const uint8_t gX[5] = {0x41, 0x22, 0x1C, 0x22, 0x41};  /* X */
    static const uint8_t gY[5] = {0x60, 0x10, 0x0F, 0x10, 0x60};  /* Y */
    static const uint8_t gZ[5] = {0x43, 0x45, 0x49, 0x51, 0x61};  /* Z */
    static const uint8_t g0[5] = {0x3E, 0x45, 0x49, 0x51, 0x3E};  /* 0 */
    static const uint8_t g1[5] = {0x00, 0x21, 0x7F, 0x01, 0x00};  /* 1 */
    static const uint8_t g2[5] = {0x21, 0x43, 0x45, 0x49, 0x31};  /* 2 */
    static const uint8_t g3[5] = {0x22, 0x41, 0x49, 0x49, 0x36};  /* 3 */
    static const uint8_t g4[5] = {0x0C, 0x14, 0x24, 0x7F, 0x04};  /* 4 */
    static const uint8_t g5[5] = {0x72, 0x51, 0x51, 0x51, 0x4E};  /* 5 */
    static const uint8_t g6[5] = {0x3E, 0x49, 0x49, 0x49, 0x06};  /* 6 */
    static const uint8_t g7[5] = {0x40, 0x40, 0x4F, 0x50, 0x60};  /* 7 */
    static const uint8_t g8[5] = {0x36, 0x49, 0x49, 0x49, 0x36};  /* 8 */
    static const uint8_t g9[5] = {0x30, 0x49, 0x49, 0x49, 0x3E};  /* 9 */
    static const uint8_t gEx[5] = {0x00, 0x00, 0x7D, 0x00, 0x00};  /* ! */
    static const uint8_t gPlus[5] = {0x00, 0x08, 0x3E, 0x08, 0x00};  /* + */
    static const uint8_t gMinus[5] = {0x00, 0x08, 0x08, 0x08, 0x00};  /* - */
    static const uint8_t gDot[5] = {0x00, 0x03, 0x03, 0x00, 0x00};  /* . */
    static const uint8_t gColon[5] = {0x00, 0x36, 0x36, 0x00, 0x00};  /* : */
    static const uint8_t gSlash[5] = {0x03, 0x04, 0x08, 0x10, 0x60};  /* / */
    static const uint8_t gGt[5] = {0x41, 0x22, 0x14, 0x08, 0x00};  /* > */
    /* 小文字と端末・C ソース向けの記号 (VT 週末版の
     * フォント拡張)。字形は ASCII アートから生成し、
     * ssd1315.c と libdashi の dsfont.c とバイト同一に
     * 保つ */
    static const uint8_t ga[5] = {0x02, 0x15, 0x15, 0x15, 0x0F};  /* a */
    static const uint8_t gb[5] = {0x7F, 0x11, 0x11, 0x11, 0x0E};  /* b */
    static const uint8_t gc[5] = {0x0E, 0x11, 0x11, 0x11, 0x0A};  /* c */
    static const uint8_t gd[5] = {0x0E, 0x11, 0x11, 0x11, 0x7F};  /* d */
    static const uint8_t ge[5] = {0x0E, 0x15, 0x15, 0x15, 0x0C};  /* e */
    static const uint8_t gf[5] = {0x08, 0x3F, 0x48, 0x40, 0x20};  /* f */
    static const uint8_t gg[5] = {0x18, 0x25, 0x25, 0x25, 0x3E};  /* g */
    static const uint8_t gh[5] = {0x7F, 0x08, 0x08, 0x08, 0x07};  /* h */
    static const uint8_t gi[5] = {0x00, 0x09, 0x2F, 0x01, 0x00};  /* i */
    static const uint8_t gj[5] = {0x02, 0x01, 0x11, 0x1E, 0x40};  /* j */
    static const uint8_t gk[5] = {0x7F, 0x04, 0x0A, 0x11, 0x00};  /* k */
    static const uint8_t gl[5] = {0x00, 0x41, 0x7F, 0x01, 0x00};  /* l */
    static const uint8_t gm[5] = {0x1F, 0x10, 0x0F, 0x10, 0x0F};  /* m */
    static const uint8_t gn[5] = {0x1F, 0x10, 0x10, 0x10, 0x0F};  /* n */
    static const uint8_t go[5] = {0x0E, 0x11, 0x11, 0x11, 0x0E};  /* o */
    static const uint8_t gp[5] = {0x1F, 0x12, 0x12, 0x12, 0x0C};  /* p */
    static const uint8_t gq[5] = {0x0C, 0x12, 0x12, 0x12, 0x1F};  /* q */
    static const uint8_t gr[5] = {0x1F, 0x08, 0x10, 0x10, 0x08};  /* r */
    static const uint8_t gs[5] = {0x09, 0x15, 0x15, 0x15, 0x12};  /* s */
    static const uint8_t gt[5] = {0x08, 0x3E, 0x09, 0x01, 0x02};  /* t */
    static const uint8_t gu[5] = {0x1E, 0x01, 0x01, 0x01, 0x1F};  /* u */
    static const uint8_t gv[5] = {0x1C, 0x02, 0x01, 0x02, 0x1C};  /* v */
    static const uint8_t gw[5] = {0x1E, 0x01, 0x0E, 0x01, 0x1E};  /* w */
    static const uint8_t gx[5] = {0x11, 0x0A, 0x04, 0x0A, 0x11};  /* x */
    static const uint8_t gy[5] = {0x1C, 0x03, 0x03, 0x02, 0x1E};  /* y */
    static const uint8_t gz[5] = {0x11, 0x13, 0x15, 0x19, 0x11};  /* z */
    static const uint8_t gComma[5] = {0x00, 0x07, 0x06, 0x00, 0x00};  /* , */
    static const uint8_t gSemi[5] = {0x00, 0x1B, 0x1A, 0x00, 0x00};  /* ; */
    static const uint8_t gDQuote[5] = {0x00, 0x70, 0x00, 0x70, 0x00};  /* " */
    static const uint8_t gSQuote[5] = {0x00, 0x10, 0x60, 0x00, 0x00};  /* ' */
    static const uint8_t gEqual[5] = {0x14, 0x14, 0x14, 0x14, 0x14};  /* = */
    static const uint8_t gStar[5] = {0x28, 0x10, 0x38, 0x10, 0x28};  /* * */
    static const uint8_t gUnder[5] = {0x01, 0x01, 0x01, 0x01, 0x01};  /* _ */
    static const uint8_t gHash[5] = {0x14, 0x7F, 0x14, 0x7F, 0x14};  /* # */
    static const uint8_t gLt[5] = {0x00, 0x08, 0x14, 0x22, 0x41};  /* < */
    static const uint8_t gPercent[5] = {0x32, 0x34, 0x08, 0x16, 0x26};  /* % */
    static const uint8_t gLParen[5] = {0x00, 0x00, 0x1C, 0x22, 0x41};  /* ( */
    static const uint8_t gRParen[5] = {0x41, 0x22, 0x1C, 0x00, 0x00};  /* ) */
    static const uint8_t gLBrack[5] = {0x00, 0x00, 0x7F, 0x41, 0x41};  /* [ */
    static const uint8_t gRBrack[5] = {0x41, 0x41, 0x7F, 0x00, 0x00};  /* ] */
    static const uint8_t gLBrace[5] = {0x08, 0x08, 0x36, 0x41, 0x41};  /* { */
    static const uint8_t gRBrace[5] = {0x41, 0x41, 0x36, 0x08, 0x08};  /* } */
    static const uint8_t gAmp[5] = {0x16, 0x29, 0x25, 0x12, 0x05};  /* & */
    static const uint8_t gBar[5] = {0x00, 0x00, 0x7F, 0x00, 0x00};  /* | */
    static const uint8_t gCaret[5] = {0x00, 0x20, 0x40, 0x20, 0x00};  /* ^ */
    static const uint8_t gTilde[5] = {0x08, 0x10, 0x10, 0x08, 0x10};  /* ~ */
    static const uint8_t gDollar[5] = {0x12, 0x2A, 0x7F, 0x2A, 0x24};  /* $ */
    static const uint8_t gAt[5] = {0x1E, 0x21, 0x2D, 0x29, 0x1C};  /* @ */
    static const uint8_t gBacktick[5] = {0x00, 0x40, 0x20, 0x00, 0x00};  /* ` */
    static const uint8_t gBackslash[5] = {0x60, 0x10, 0x08, 0x04, 0x03};  /* \ */
    static const uint8_t gQuestion[5] = {0x20, 0x40, 0x45, 0x48, 0x30};  /* ? */
    switch (c) {
        case 'A': return gA;
        case 'B': return gB;
        case 'C': return gC;
        case 'D': return gD;
        case 'E': return gE;
        case 'F': return gF;
        case 'G': return gG;
        case 'H': return gH;
        case 'I': return gI;
        case 'J': return gJ;
        case 'K': return gK;
        case 'L': return gL;
        case 'M': return gM;
        case 'N': return gN;
        case 'O': return gO;
        case 'P': return gP;
        case 'Q': return gQ;
        case 'R': return gR;
        case 'S': return gS;
        case 'T': return gT;
        case 'U': return gU;
        case 'V': return gV;
        case 'W': return gW;
        case 'X': return gX;
        case 'Y': return gY;
        case 'Z': return gZ;
        case '0': return g0;
        case '1': return g1;
        case '2': return g2;
        case '3': return g3;
        case '4': return g4;
        case '5': return g5;
        case '6': return g6;
        case '7': return g7;
        case '8': return g8;
        case '9': return g9;
        case '!': return gEx;
        case '+': return gPlus;
        case '-': return gMinus;
        case '.': return gDot;
        case ':': return gColon;
        case '/': return gSlash;
        case '>': return gGt;
        case 'a': return ga;
        case 'b': return gb;
        case 'c': return gc;
        case 'd': return gd;
        case 'e': return ge;
        case 'f': return gf;
        case 'g': return gg;
        case 'h': return gh;
        case 'i': return gi;
        case 'j': return gj;
        case 'k': return gk;
        case 'l': return gl;
        case 'm': return gm;
        case 'n': return gn;
        case 'o': return go;
        case 'p': return gp;
        case 'q': return gq;
        case 'r': return gr;
        case 's': return gs;
        case 't': return gt;
        case 'u': return gu;
        case 'v': return gv;
        case 'w': return gw;
        case 'x': return gx;
        case 'y': return gy;
        case 'z': return gz;
        case ',': return gComma;
        case ';': return gSemi;
        case '\"': return gDQuote;
        case '\'': return gSQuote;
        case '=': return gEqual;
        case '*': return gStar;
        case '_': return gUnder;
        case '#': return gHash;
        case '<': return gLt;
        case '%': return gPercent;
        case '(': return gLParen;
        case ')': return gRParen;
        case '[': return gLBrack;
        case ']': return gRBrack;
        case '{': return gLBrace;
        case '}': return gRBrace;
        case '&': return gAmp;
        case '|': return gBar;
        case '^': return gCaret;
        case '~': return gTilde;
        case '$': return gDollar;
        case '@': return gAt;
        case '`': return gBacktick;
        case '\\': return gBackslash;
        case '?': return gQuestion;
        default: return blank;
    }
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

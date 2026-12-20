#ifndef KOSABAOS_FONT5X7_H
#define KOSABAOS_FONT5X7_H

/* font5x7.h -- 5x7 フォント表の共通置き場
 *
 * もともと kernel/boards/k210/lcd.c の中にあった表を、仮想
 * ディスプレイ (display.c、doc/wasm-display-design.md)
 * と共有するために切り出したもの。字形データ自体は
 * ssd1315.c と libdashi の dsfont.c とバイト同一に保つ
 * 約束があるので、表を直すときはそちらも揃えること。
 * 1 文字 = 5 バイト (左の列から)、各バイトの bit0 が
 * 最下行、bit6 が最上行。対応する文字は大文字・小文字・
 * 数字と端末向けの記号で、他は空白になる。 */

#include <stdint.h>

/* ---- 5x7 フォント ----
 * 列バイトの並び: 1 文字 = 5 バイト (左の列から)、各バイトの
 * bit0 が最下行、bit6 が最上行。表は行文字列から機械生成し、
 * ASCII アートへ再描画して全字形を検品済み (2026-11-03)。
 * 直すときは同じ手順で検品すること。 */
static inline const uint8_t *font5x7_glyph(char c) {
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

#endif

/* mem.c -- カーネル共通の memcpy / memset / memmove
 *
 * 考え方は fs.c にあった copy_bytes / zero_bytes の一般化
 * (2026-12-13 にここへ集約)。両端の住所の下位 3 ビット
 * (8 で割った余り) が同じときは、先頭を 8 の倍数に揃えて
 * から 8 バイト単位 (uint64_t の読み書き = ld/sd) で写す。
 * 余りが違うとどちらか一方は必ず境界にそろわない読み書きに
 * なるので、K210 で例外にならないよう 1 バイトずつ写す。
 *
 * カーネルは最適化なし (-O0) ビルドなので、本体は 1 回の
 * 繰り返しで 64 バイト写す形に手で広げてある (アンロール)。
 * 起動時の ramdisk 写し (8MiB) のように大きなコピーが
 * エミュレータ上の起動時間を決めるため (Wasm デモ実測)。
 *
 * 注意: このファイル自身が memcpy 呼び出しに化けないこと。
 * -O0 ではループが呼び出しに置き換わることはないが、
 * 将来このファイルに最適化を掛けるときは自己再帰に注意。
 */

#include <stdint.h>
#include "mem.h"

/* 前向きコピーの中核。memcpy と、重なりが前向きで安全な
 * memmove が使う */
static void copy_forward(unsigned char *dst, const unsigned char *src,
                         uint64_t n)
{
    uint64_t i = 0;

    if (((uint64_t)dst ^ (uint64_t)src) & 7) {
        /* 整列の余りが違う: ワード単位では写せない */
        for (i = 0; i < n; i++) {
            dst[i] = src[i];
        }
        return;
    }
    /* 先頭を 8 の倍数に揃える */
    while (i < n && ((uint64_t)(dst + i) & 7)) {
        dst[i] = src[i];
        i++;
    }
    {
        uint64_t *d = (uint64_t *)(dst + i);
        const uint64_t *s = (const uint64_t *)(src + i);
        uint64_t words = (n - i) / 8;
        uint64_t octs = words / 8;  /* 64 バイトのかたまりの数 */
        uint64_t k;

        for (k = 0; k < octs; k++) {
            d[0] = s[0];
            d[1] = s[1];
            d[2] = s[2];
            d[3] = s[3];
            d[4] = s[4];
            d[5] = s[5];
            d[6] = s[6];
            d[7] = s[7];
            d += 8;
            s += 8;
        }
        for (k = octs * 8; k < words; k++) {
            d[0] = s[0];
            d++;
            s++;
        }
        i += words * 8;
    }
    for (; i < n; i++) {
        dst[i] = src[i];
    }
}

void *memcpy(void *dst, const void *src, uint64_t n)
{
    copy_forward((unsigned char *)dst, (const unsigned char *)src, n);
    return dst;
}

void *memset(void *dst, int c, uint64_t n)
{
    unsigned char *d = (unsigned char *)dst;
    unsigned char byte = (unsigned char)c;
    /* 同じバイトを 8 個並べたワードを作る (0 埋めなら 0) */
    uint64_t word = byte;
    uint64_t i = 0;

    word |= word << 8;
    word |= word << 16;
    word |= word << 32;

    while (i < n && ((uint64_t)(d + i) & 7)) {
        d[i] = byte;
        i++;
    }
    {
        uint64_t *w = (uint64_t *)(d + i);
        uint64_t words = (n - i) / 8;
        uint64_t octs = words / 8;
        uint64_t k;

        for (k = 0; k < octs; k++) {
            w[0] = word;
            w[1] = word;
            w[2] = word;
            w[3] = word;
            w[4] = word;
            w[5] = word;
            w[6] = word;
            w[7] = word;
            w += 8;
        }
        for (k = octs * 8; k < words; k++) {
            w[0] = word;
            w++;
        }
        i += words * 8;
    }
    for (; i < n; i++) {
        d[i] = byte;
    }
    return dst;
}

void *memmove(void *dst, const void *src, uint64_t n)
{
    unsigned char *d = (unsigned char *)dst;
    const unsigned char *s = (const unsigned char *)src;

    if (d == s || n == 0) {
        return dst;
    }
    if (d < s) {
        /* 写し先が前: 前から写せば重なっても壊れない */
        copy_forward(d, s, n);
        return dst;
    }
    /* 写し先が後ろで重なる可能性がある: 後ろから写す。
     * 整列の余りが同じときだけワード単位、それ以外は
     * バイト単位 (copy_forward と同じ約束) */
    if (((uint64_t)d ^ (uint64_t)s) & 7) {
        uint64_t i = n;
        while (i > 0) {
            i--;
            d[i] = s[i];
        }
        return dst;
    }
    {
        uint64_t i = n;

        /* 末尾を 8 の倍数に揃える */
        while (i > 0 && ((uint64_t)(d + i) & 7)) {
            i--;
            d[i] = s[i];
        }
        {
            uint64_t *dw = (uint64_t *)(d + i);
            const uint64_t *sw = (const uint64_t *)(s + i);
            uint64_t words = i / 8;
            uint64_t octs = words / 8;
            uint64_t k;

            for (k = 0; k < octs; k++) {
                dw -= 8;
                sw -= 8;
                dw[7] = sw[7];
                dw[6] = sw[6];
                dw[5] = sw[5];
                dw[4] = sw[4];
                dw[3] = sw[3];
                dw[2] = sw[2];
                dw[1] = sw[1];
                dw[0] = sw[0];
            }
            for (k = octs * 8; k < words; k++) {
                dw--;
                sw--;
                dw[0] = sw[0];
            }
            i -= words * 8;
        }
        while (i > 0) {
            i--;
            d[i] = s[i];
        }
    }
    return dst;
}

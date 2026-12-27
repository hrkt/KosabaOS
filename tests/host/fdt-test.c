/* tests/host/fdt-test.c -- kernel/common/fdt.c のホスト単体テスト
 *
 * 使い方:
 *   gcc -std=c11 -Wall -Wextra -Werror -I kernel/common \
 *       tests/host/fdt-test.c kernel/common/fdt.c -o /tmp/fdt-test && /tmp/fdt-test
 */

#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include "fdt.h"

static void put_be32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v >> 24);
    p[1] = (uint8_t)(v >> 16);
    p[2] = (uint8_t)(v >> 8);
    p[3] = (uint8_t)v;
}

int main(void)
{
    uint8_t buf[512];
    const char strings[] =
        "#address-cells\0"  /* 0 */
        "#size-cells\0"     /* 15 */
        "model\0"           /* 27 */
        "reg\0"             /* 33 */
        "compatible\0"      /* 37 */
        "method\0";         /* 48 */
    uint32_t off_struct = 64;
    uint32_t p = off_struct;
    uint32_t size_struct, off_strings, size_strings, totalsize;
    uint64_t addr = 0, size = 0;
    int root, mem, u1, u2, psci;

    memset(buf, 0, sizeof(buf));

    /* / { #address-cells=<2>; #size-cells=<2>; model="krane-test"; ... } */
    put_be32(buf + p, 1); p += 4;
    buf[p] = 0; p += 4;
    put_be32(buf + p, 3); put_be32(buf + p + 4, 4);
    put_be32(buf + p + 8, 0); put_be32(buf + p + 12, 2); p += 16;
    put_be32(buf + p, 3); put_be32(buf + p + 4, 4);
    put_be32(buf + p + 8, 15); put_be32(buf + p + 12, 2); p += 16;
    put_be32(buf + p, 3); put_be32(buf + p + 4, 11);
    put_be32(buf + p + 8, 27);
    memcpy(buf + p + 12, "krane-test", 11); p += 24;

    /* memory@40000000 */
    put_be32(buf + p, 1); p += 4;
    memcpy(buf + p, "memory@40000000", 16); p += 16;
    put_be32(buf + p, 3); put_be32(buf + p + 4, 16); put_be32(buf + p + 8, 33);
    put_be32(buf + p + 12, 0); put_be32(buf + p + 16, 0x40000000U);
    put_be32(buf + p + 20, 0); put_be32(buf + p + 24, 0x10000000U); p += 28;
    put_be32(buf + p, 2); p += 4;

    /* uart@11002000 */
    put_be32(buf + p, 1); p += 4;
    memcpy(buf + p, "uart@11002000", 14); p += 16;
    put_be32(buf + p, 3); put_be32(buf + p + 4, 31); put_be32(buf + p + 8, 37);
    memcpy(buf + p + 12, "mediatek,mt8183-uart\0ns16550a", 31); p += 44;
    put_be32(buf + p, 3); put_be32(buf + p + 4, 16); put_be32(buf + p + 8, 33);
    put_be32(buf + p + 12, 0); put_be32(buf + p + 16, 0x11002000U);
    put_be32(buf + p + 20, 0); put_be32(buf + p + 24, 0x1000U); p += 28;
    put_be32(buf + p, 2); p += 4;

    /* psci */
    put_be32(buf + p, 1); p += 4;
    memcpy(buf + p, "psci", 5); p += 8;
    put_be32(buf + p, 3); put_be32(buf + p + 4, 4); put_be32(buf + p + 8, 48);
    memcpy(buf + p + 12, "smc", 4); p += 16;
    put_be32(buf + p, 2); p += 4;

    /* end root + FDT_END */
    put_be32(buf + p, 2); p += 4;
    put_be32(buf + p, 9); p += 4;

    size_struct = p - off_struct;
    off_strings = p;
    size_strings = (uint32_t)sizeof(strings);
    memcpy(buf + off_strings, strings, size_strings);
    totalsize = off_strings + size_strings;

    put_be32(buf + 0, 0xD00DFEEDU);
    put_be32(buf + 4, totalsize);
    put_be32(buf + 8, off_struct);
    put_be32(buf + 12, off_strings);
    put_be32(buf + 16, 40);
    put_be32(buf + 20, 17);
    put_be32(buf + 24, 16);
    put_be32(buf + 32, size_strings);
    put_be32(buf + 36, size_struct);

    assert(fdt_check(buf) == 0);
    assert(fdt_totalsize(buf) == totalsize);
    root = fdt_find_node(buf, "/");
    assert(root == 0);
    assert(strcmp(fdt_get_string(buf, root, "model"), "krane-test") == 0);

    mem = fdt_find_node(buf, "/memory");
    assert(mem > 0);
    assert(fdt_find_node(buf, "/memory@40000000") == mem);
    assert(fdt_get_reg(buf, mem, 0, &addr, &size) == 0);
    assert(addr == 0x40000000ULL && size == 0x10000000ULL);
    assert(fdt_get_reg(buf, mem, 1, &addr, &size) == -1);

    u1 = fdt_find_compatible(buf, "mediatek,mt8183-uart");
    u2 = fdt_find_compatible(buf, "ns16550a");
    assert(u1 > 0 && u1 == u2);
    assert(fdt_get_reg(buf, u1, 0, &addr, &size) == 0);
    assert(addr == 0x11002000ULL && size == 0x1000ULL);

    psci = fdt_find_node(buf, "/psci");
    assert(psci > 0);
    assert(strcmp(fdt_get_string(buf, psci, "method"), "smc") == 0);

    assert(fdt_find_node(buf, "/nope") == -1);
    assert(fdt_find_compatible(buf, "none,such") == -1);

    /* 破損入力を安全に弾くこと */
    assert(fdt_check(NULL) == -1);
    buf[0] ^= 1;
    assert(fdt_check(buf) == -1);
    buf[0] ^= 1;
    put_be32(buf + 4, 20);
    assert(fdt_check(buf) == -1);

    printf("fdt-test: PASS\n");
    return 0;
}

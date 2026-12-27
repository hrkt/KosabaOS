/* tests/host/krane-fit-test.c -- krane 向け DTB / FIT (.itb) バイナリの独立検証
 *
 * make_krane_fit.py が生成した mt8183-kukui-krane-minimal.dtb と krane.itb を
 * KosabaOS 本体の FDT パーサ (kernel/common/fdt.c) で実際に読み取り、
 * Depthcharge / krane ブートに必要なノード・プロパティ・ARM64 Image ヘッダが
 * 正しく格納されていることを検証する。
 */

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "fdt.h"

static unsigned char *read_file(const char *path, size_t *out_len)
{
    FILE *fp = fopen(path, "rb");
    unsigned char *buf;
    long sz;
    if (!fp) {
        fprintf(stderr, "krane-fit-test: cannot open %s\n", path);
        return NULL;
    }
    fseek(fp, 0, SEEK_END);
    sz = ftell(fp);
    fseek(fp, 0, SEEK_SET);
    if (sz <= 0) {
        fclose(fp);
        return NULL;
    }
    buf = (unsigned char *)malloc((size_t)sz);
    if (!buf) {
        fclose(fp);
        return NULL;
    }
    if (fread(buf, 1, (size_t)sz, fp) != (size_t)sz) {
        free(buf);
        fclose(fp);
        return NULL;
    }
    fclose(fp);
    *out_len = (size_t)sz;
    return buf;
}

static int check_dtb(const void *dtb)
{
    int node;
    uint64_t addr = 0, size = 0, raddr = 0, rsize = 0;
    const char *s;

    if (fdt_check(dtb) != 0) {
        fprintf(stderr, "krane-fit-test: dtb fdt_check failed\n");
        return 1;
    }
    if (fdt_find_compatible(dtb, "google,krane") < 0 ||
        fdt_find_compatible(dtb, "mediatek,mt8183") < 0) {
        fprintf(stderr, "krane-fit-test: krane/mt8183 compatible missing\n");
        return 1;
    }
    node = fdt_find_compatible(dtb, "arm,gic-v3");
    if (node < 0 ||
        fdt_get_reg(dtb, node, 0, &addr, &size) != 0 || addr != 0x0C000000ULL ||
        fdt_get_reg(dtb, node, 1, &raddr, &rsize) != 0 || raddr != 0x0C100000ULL) {
        fprintf(stderr, "krane-fit-test: gic-v3 reg mismatch (0x%llx / 0x%llx)\n",
                (unsigned long long)addr, (unsigned long long)raddr);
        return 1;
    }
    node = fdt_find_compatible(dtb, "mediatek,mt8183-uart");
    if (node < 0 || fdt_get_reg(dtb, node, 0, &addr, &size) != 0 ||
        addr != 0x11002000ULL) {
        fprintf(stderr, "krane-fit-test: mt8183 uart0 mismatch (0x%llx)\n",
                (unsigned long long)addr);
        return 1;
    }
    node = fdt_find_node(dtb, "/psci");
    if (node < 0) {
        fprintf(stderr, "krane-fit-test: /psci missing\n");
        return 1;
    }
    s = fdt_get_string(dtb, node, "method");
    if (!s || strcmp(s, "smc") != 0) {
        fprintf(stderr, "krane-fit-test: /psci method != smc\n");
        return 1;
    }
    node = fdt_find_node(dtb, "/memory");
    if (node < 0 || fdt_get_reg(dtb, node, 0, &addr, &size) != 0 ||
        addr != 0x40000000ULL) {
        fprintf(stderr, "krane-fit-test: /memory base != 0x40000000\n");
        return 1;
    }
    return 0;
}

static int check_fit(const void *fit)
{
    int node;
    const void *data;
    int len = 0;
    const char *s;
    const unsigned char *k;
    uint32_t magic;

    if (fdt_check(fit) != 0) {
        fprintf(stderr, "krane-fit-test: fit fdt_check failed\n");
        return 1;
    }
    node = fdt_find_node(fit, "/images/kernel-1");
    if (node < 0) {
        fprintf(stderr, "krane-fit-test: /images/kernel-1 missing\n");
        return 1;
    }
    s = fdt_get_string(fit, node, "arch");
    if (!s || strcmp(s, "arm64") != 0) {
        fprintf(stderr, "krane-fit-test: kernel-1 arch != arm64\n");
        return 1;
    }
    data = fdt_get_prop(fit, node, "data", &len);
    if (!data || len < 64) {
        fprintf(stderr, "krane-fit-test: kernel-1 data missing/too small\n");
        return 1;
    }
    k = (const unsigned char *)data;
    magic = (uint32_t)k[0x38] | ((uint32_t)k[0x39] << 8) |
            ((uint32_t)k[0x3A] << 16) | ((uint32_t)k[0x3B] << 24);
    if (magic != 0x644D5241U) {
        fprintf(stderr, "krane-fit-test: kernel-1 ARM64 magic mismatch: 0x%x\n", magic);
        return 1;
    }

    node = fdt_find_node(fit, "/images/ramdisk-1");
    if (node < 0) {
        fprintf(stderr, "krane-fit-test: /images/ramdisk-1 missing\n");
        return 1;
    }
    data = fdt_get_prop(fit, node, "data", &len);
    if (!data || len < 1024 * 1024) {
        fprintf(stderr, "krane-fit-test: ramdisk-1 data too small (%d)\n", len);
        return 1;
    }

    node = fdt_find_node(fit, "/images/fdt-1");
    if (node < 0) {
        fprintf(stderr, "krane-fit-test: /images/fdt-1 missing\n");
        return 1;
    }
    data = fdt_get_prop(fit, node, "data", &len);
    if (!data || len < 40 || check_dtb(data) != 0) {
        fprintf(stderr, "krane-fit-test: embedded fdt-1 invalid\n");
        return 1;
    }

    node = fdt_find_node(fit, "/configurations/conf-1");
    if (node < 0) {
        fprintf(stderr, "krane-fit-test: /configurations/conf-1 missing\n");
        return 1;
    }
    s = fdt_get_string(fit, node, "kernel");
    if (!s || strcmp(s, "kernel-1") != 0) {
        fprintf(stderr, "krane-fit-test: conf-1 kernel != kernel-1\n");
        return 1;
    }
    return 0;
}

int main(int argc, char **argv)
{
    unsigned char *dtb_buf, *fit_buf;
    size_t dtb_len = 0, fit_len = 0;

    if (argc != 3) {
        fprintf(stderr, "usage: %s <krane.dtb> <krane.itb>\n", argv[0]);
        return 2;
    }
    dtb_buf = read_file(argv[1], &dtb_len);
    fit_buf = read_file(argv[2], &fit_len);
    if (!dtb_buf || !fit_buf) {
        return 1;
    }
    if (check_dtb(dtb_buf) != 0 || check_fit(fit_buf) != 0) {
        free(dtb_buf);
        free(fit_buf);
        return 1;
    }
    printf("krane-fit-test: PASS (dtb=%zu bytes, fit=%zu bytes)\n", dtb_len, fit_len);
    free(dtb_buf);
    free(fit_buf);
    return 0;
}

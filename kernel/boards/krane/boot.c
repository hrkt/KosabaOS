/* kernel/boards/krane/boot.c -- krane (MT8183) 起動時 DTB 読み取り
 *
 * Depthcharge が渡す DTB (x0) から、MT8183 の GICv3・UART0・PSCI・
 * SimpleFB・initrd の物理アドレスと属性を MMU 有効化前に読み取る。
 */

#include <stdint.h>
#include "board.h"
#include "fdt.h"
#include "klog.h"
#include "version.h"
#include "vm.h"

uint64_t boot_dtb_pa;
uint64_t boot_initial_el;
uint64_t boot_gicd_base;
uint64_t boot_gicr_base;
uint64_t boot_uart_base;
int boot_has_uart;
int boot_uart_is_pl011;
int boot_psci_use_smc;

/* DTB /reserved-memory/ramoops (実機シリアル無し環境での永続ログ回収用) */
uint64_t boot_ramoops_pa;
uint64_t boot_ramoops_size;
uint64_t boot_ramoops_console_pa;
uint32_t boot_ramoops_console_size;

/* DTB から読み取った xHCI / PCIe ECAM 情報 (xhci.c 用) */
uint64_t boot_xhci_base;
uint64_t boot_pci_ecam_base;
uint64_t boot_pci_mmio_base;

/* DTB /chosen/framebuffer (simple-framebuffer) または
 * coreboot table (LB_TAG_FRAMEBUFFER) の引き継ぎ情報 */
uint64_t boot_fb_pa;
uint64_t boot_fb_size;
uint32_t boot_fb_w;
uint32_t boot_fb_h;
uint32_t boot_fb_stride;
int boot_fb_format; /* 0 = なし, 1 = x8r8g8b8, 2 = x8b8g8r8, 3 = r5g6b5 */
uint32_t boot_fb_rotation; /* 0, 90, 180, 270 (パネル物理回転角) */

/* DTB /chosen linux,initrd-start / linux,initrd-end の引き継ぎ情報 */
uint64_t boot_initrd_start;
uint64_t boot_initrd_end;

static int str_eq(const char *a, const char *b)
{
    while (*a != '\0' && *b != '\0') {
        if (*a != *b) {
            return 0;
        }
        a++;
        b++;
    }
    return *a == '\0' && *b == '\0';
}

static void boot_memmove(unsigned char *dst, const unsigned char *src,
                         uint64_t len)
{
    uint64_t i;
    if (dst == src || len == 0ULL) {
        return;
    }
    if (dst < src) {
        for (i = 0; i < len; i++) {
            dst[i] = src[i];
        }
    } else {
        for (i = len; i > 0; i--) {
            dst[i - 1] = src[i - 1];
        }
    }
}

static uint32_t rd_le32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static uint64_t rd_le64(const uint8_t *p)
{
    return (uint64_t)rd_le32(p) | ((uint64_t)rd_le32(p + 4) << 32);
}

static uint64_t rd_be64(const uint8_t *p)
{
    return ((uint64_t)p[0] << 56) | ((uint64_t)p[1] << 48) |
           ((uint64_t)p[2] << 40) | ((uint64_t)p[3] << 32) |
           ((uint64_t)p[4] << 24) | ((uint64_t)p[5] << 16) |
           ((uint64_t)p[6] << 8)  | (uint64_t)p[7];
}

/* coreboot Table Specification (LBIO / LB_TAG_FORWARD=0x11 / LB_TAG_FRAMEBUFFER=0x12)
 * Depthcharge が /firmware/coreboot の reg[0] に渡すコアブート表から
 * フレームバッファの物理アドレス・解像度・ピクセル形式・向きを読み取る。 */
static void parse_coreboot_fb(uint64_t cb_pa)
{
    int hop;
    for (hop = 0; hop < 2 && cb_pa != 0ULL; hop++) {
        const uint8_t *hdr = (const uint8_t *)(uintptr_t)cb_pa;
        uint32_t hdr_bytes, tbl_bytes, tbl_entries, off, i;
        uint64_t next_pa = 0ULL;

        /* "LBIO" = 0x4F49424C (LE) */
        if (rd_le32(hdr) != 0x4F49424CU) {
            return;
        }
        hdr_bytes = rd_le32(hdr + 4);
        tbl_bytes = rd_le32(hdr + 12);
        tbl_entries = rd_le32(hdr + 20);
        if (hdr_bytes < 24U || tbl_bytes > 0x100000U) {
            return;
        }
        off = 0U;
        for (i = 0U; i < tbl_entries && off + 8U <= tbl_bytes; i++) {
            const uint8_t *rec = hdr + hdr_bytes + off;
            uint32_t tag = rd_le32(rec);
            uint32_t rsz = rd_le32(rec + 4);
            if (rsz < 8U || off + rsz > tbl_bytes) {
                break;
            }
            if (tag == 0x0011U && rsz >= 16U) { /* LB_TAG_FORWARD */
                next_pa = rd_le64(rec + 8);
            } else if (tag == 0x0012U && rsz >= 0x25U) { /* LB_TAG_FRAMEBUFFER */
                uint64_t pa = rd_le64(rec + 8);
                uint32_t w = rd_le32(rec + 16);
                uint32_t h = rd_le32(rec + 20);
                uint32_t stride = rd_le32(rec + 24);
                uint8_t bpp = rec[28];
                uint8_t rpos = rec[29];
                int fcode = 0;

                if (bpp == 32U) {
                    fcode = (rpos == 0U) ? 2 : 1; /* 1=x8r8g8b8, 2=x8b8g8r8 */
                } else if (bpp == 16U) {
                    fcode = 3; /* r5g6b5 */
                }
                kputs("coreboot: fb pa=");
                kput_hex(pa);
                kputs(" ");
                kput_dec(w);
                kputc('x');
                kput_dec(h);
                kputs(" stride=");
                kput_dec(stride);
                kputs(" bpp=");
                kput_dec(bpp);
                kputs(" rpos=");
                kput_dec(rpos);
                if (rsz >= 0x26U) {
                    kputs(" ori=");
                    kput_dec(rec[37]);
                }
                kputc('\n');
                if (pa != 0ULL && fcode != 0 && w > 0U && h > 0U && stride >= w * (bpp / 8U)) {
                    boot_fb_pa = pa;
                    boot_fb_w = w;
                    boot_fb_h = h;
                    boot_fb_stride = stride;
                    boot_fb_size = (uint64_t)stride * (uint64_t)h;
                    boot_fb_format = fcode;
                    if (rsz >= 0x26U) {
                        uint8_t ori = rec[37];
                        if (ori == 1U) {
                            boot_fb_rotation = 180U;
                        } else if (ori == 2U) {
                            boot_fb_rotation = 90U;
                        } else if (ori == 3U) {
                            boot_fb_rotation = 270U;
                        }
                    }
                    return;
                }
            }
            off += rsz;
        }
        cb_pa = next_pa;
    }
}

/* MMU 有効化前に実機 FB へ直接カラー帯を描き、起動到達点を可視化する (シリアル無し切り分け用) */
static void early_fb_stripe(uint32_t row_start, uint32_t row_count, uint32_t argb)
{
    uint32_t y, x, c32;
    uint16_t c16;

    if (boot_fb_pa == 0ULL || boot_fb_w == 0U || boot_fb_h == 0U || boot_fb_stride == 0U) {
        return;
    }
    if (boot_fb_format == 2) {
        uint32_t r = (argb >> 16) & 0xFFU;
        uint32_t g = (argb >> 8) & 0xFFU;
        uint32_t b = argb & 0xFFU;
        c32 = (b << 16) | (g << 8) | r;
    } else {
        c32 = argb;
    }
    c16 = (uint16_t)((((argb >> 19) & 0x1FU) << 11) |
                     (((argb >> 10) & 0x3FU) << 5) |
                     ((argb >> 3) & 0x1FU));
    for (y = row_start; y < row_start + row_count && y < boot_fb_h; y++) {
        uint8_t *row = (uint8_t *)(uintptr_t)(boot_fb_pa + (uint64_t)y * (uint64_t)boot_fb_stride);
        if (boot_fb_format == 3) {
            volatile uint16_t *p = (volatile uint16_t *)row;
            for (x = 0; x < boot_fb_w; x++) {
                p[x] = c16;
            }
        } else {
            volatile uint32_t *p = (volatile uint32_t *)row;
            for (x = 0; x < boot_fb_w; x++) {
                p[x] = c32;
            }
        }
    }
    __asm__ volatile("dsb sy" ::: "memory");
}

/* MMU 有効化直前フック (vm.c から呼ばれる): ramoops 領域を NC マップ */
void board_vm_hook(void)
{
    if (boot_ramoops_pa != 0ULL && boot_ramoops_size != 0ULL) {
        vm_map_fb(boot_ramoops_pa, boot_ramoops_size);
    }
}

/* ARM PSCI v1.0 SYSTEM_RESET (ARM DEN 0022D §5.1.11, Function ID 0x84000009) */
void krane_psci_reset(void)
{
    register uint64_t x0 __asm__("x0") = 0x84000009ULL;
    __asm__ volatile("dsb sy" ::: "memory");
    if (boot_psci_use_smc) {
        __asm__ volatile("smc #0" : "+r"(x0) :: "memory");
    } else {
        __asm__ volatile("hvc #0" : "+r"(x0) :: "memory");
    }
    for (;;) {
        __asm__ volatile("wfi");
    }
}

void board_early_init(void)
{
    const void *fdt;
    int root, node, chosen;
    uint64_t addr, size;
    const char *s;

    /* krane 既定値: TF-A (EL3) 配下の PSCI SMC、UART は未確定状態で開始 */
    boot_psci_use_smc = 1;
    boot_gicd_base = BOARD_GICD_BASE;
    boot_gicr_base = BOARD_GICR_BASE;
    boot_uart_base = BOARD_UART_BASE;
    boot_has_uart = 0;
    boot_uart_is_pl011 = 0;
    boot_ramoops_pa = 0;
    boot_ramoops_size = 0;
    boot_ramoops_console_pa = 0;
    boot_ramoops_console_size = 0;
    boot_xhci_base = 0;
    boot_pci_ecam_base = 0;
    boot_pci_mmio_base = 0;
    boot_fb_pa = 0;
    boot_fb_size = 0;
    boot_fb_w = 0;
    boot_fb_h = 0;
    boot_fb_stride = 0;
    boot_fb_format = 0;
    boot_fb_rotation = 0;
    boot_initrd_start = 0;
    boot_initrd_end = 0;

    fdt = (const void *)(uintptr_t)boot_dtb_pa;
    if (boot_dtb_pa == 0ULL || fdt_check(fdt) != 0) {
        return;
    }

    /* 実機 /reserved-memory/ramoops の console 領域を最優先で検出し、
     * 以降の全 kputs() を永続 RAM コンソールへ記録する (ChromeOS 再起動後に
     * /sys/fs/pstore/console-ramoops-0 で読み出せる)。 */
    node = fdt_find_compatible(fdt, "ramoops");
    if (node >= 0 && fdt_get_reg(fdt, node, 0, &addr, &size) == 0 && size >= 0x40000ULL) {
        uint32_t con_sz = 0U, ftr_sz = 0U, pmsg_sz = 0U;
        (void)fdt_get_u32(fdt, node, "console-size", &con_sz);
        (void)fdt_get_u32(fdt, node, "ftrace-size", &ftr_sz);
        (void)fdt_get_u32(fdt, node, "pmsg-size", &pmsg_sz);
        if (con_sz >= 4096U && (uint64_t)con_sz + (uint64_t)ftr_sz + (uint64_t)pmsg_sz <= size) {
            uint64_t cpa = addr + size - (uint64_t)pmsg_sz - (uint64_t)ftr_sz - (uint64_t)con_sz;
            volatile uint32_t *hdr = (volatile uint32_t *)(uintptr_t)cpa;
            boot_ramoops_pa = addr;
            boot_ramoops_size = size;
            boot_ramoops_console_pa = cpa;
            boot_ramoops_console_size = con_sz;
            hdr[0] = 0x43474244U; /* "DBGC" */
            hdr[1] = 0U;
            hdr[2] = 0U;
            __asm__ volatile("dsb sy" ::: "memory");
            kputs("=== KosabaOS krane ramoops boot log (" KERNEL_VERSION_STRING ") ===\n");
            kputs("ramoops: console=");
            kput_hex(cpa);
            kputs(" size=");
            kput_hex(con_sz);
            kputc('\n');
        }
    }

    /* 最優先でフレームバッファ (simple-framebuffer または coreboot table) を検出する。
     * 市販 Chromebook 実機では UART0 (0x11002000) のクロックが止まっている場合があり、
     * UART へ先に触るとハング・SError の原因になるため FB を先に確定させる (自前判断)。 */
    node = fdt_find_compatible(fdt, "simple-framebuffer");
    if (node >= 0 && fdt_get_reg(fdt, node, 0, &addr, &size) == 0) {
        uint32_t w = 0, h = 0, st = 0;
        const char *fmt = fdt_get_string(fdt, node, "format");
        if (fdt_get_u32(fdt, node, "width", &w) == 0 &&
            fdt_get_u32(fdt, node, "height", &h) == 0 &&
            fdt_get_u32(fdt, node, "stride", &st) == 0 &&
            fmt != 0) {
            int fcode = 0;
            if (str_eq(fmt, "x8r8g8b8") || str_eq(fmt, "a8r8g8b8")) {
                fcode = 1;
            } else if (str_eq(fmt, "x8b8g8r8") || str_eq(fmt, "a8b8g8r8")) {
                fcode = 2;
            } else if (str_eq(fmt, "r5g6b5")) {
                fcode = 3;
            }
            if (fcode != 0 && size >= (uint64_t)st * (uint64_t)h) {
                boot_fb_pa = addr;
                boot_fb_size = size;
                boot_fb_w = w;
                boot_fb_h = h;
                boot_fb_stride = st;
                boot_fb_format = fcode;
            }
        }
    }

    if (boot_fb_pa == 0ULL) {
        node = fdt_find_compatible(fdt, "coreboot");
        if (node >= 0) {
            int rlen = 0;
            const uint8_t *rp = (const uint8_t *)fdt_get_prop(fdt, node, "reg", &rlen);
            if (rp != 0 && rlen >= 8) {
                uint64_t cb_pa = (rlen >= 16) ? rd_be64(rp)
                                              : (((uint64_t)rp[0] << 24) |
                                                 ((uint64_t)rp[1] << 16) |
                                                 ((uint64_t)rp[2] << 8) |
                                                 (uint64_t)rp[3]);
                parse_coreboot_fb(cb_pa);
            }
        }
    }

    /* パネル回転角: coreboot orientation 未指定時は DTB のパネル rotation を参照
     * (実機 krane: boe,tv101wum-nl6 で rotation = 270) */
    if (boot_fb_rotation == 0U) {
        uint32_t rot = 0U;
        node = fdt_find_compatible(fdt, "boe,tv101wum-nl6");
        if (node >= 0 && fdt_get_u32(fdt, node, "rotation", &rot) == 0 &&
            (rot == 90U || rot == 180U || rot == 270U)) {
            boot_fb_rotation = rot;
        }
    }
    if (boot_fb_rotation == 0U && boot_fb_h > boot_fb_w) {
        /* 縦長パネルを横向きタブレットとして使う場合の既定フォールバック (自前判断) */
        boot_fb_rotation = 270U;
    }

    /* 到達点 1 (MMU 有効化前): 赤帯を FB 先頭に描く */
    if (boot_fb_pa != 0ULL) {
        early_fb_stripe(0U, 80U, 0x00CC2222U);
    }

    /* UART 検出: QEMU virt の PL011 は常に有効。
     * 実機 MT8183 UART0 (0x11002000) は市販 Chromebook でクロック停止の恐れがあるため、
     * 実機 FB が取れている場合は触らない (自前判断)。 */
    node = fdt_find_compatible(fdt, "arm,pl011");
    if (node >= 0 && fdt_get_reg(fdt, node, 0, &addr, &size) == 0) {
        const char *st = fdt_get_string(fdt, node, "status");
        if (st == 0 || str_eq(st, "okay") || str_eq(st, "ok")) {
            boot_uart_base = addr;
            boot_has_uart = 1;
            boot_uart_is_pl011 = 1;
        }
    }
    if (!boot_has_uart && boot_fb_pa == 0ULL && boot_ramoops_console_pa == 0ULL) {
        node = fdt_find_compatible(fdt, "mediatek,mt8183-uart");
        if (node < 0) {
            node = fdt_find_compatible(fdt, "mediatek,mt6577-uart");
        }
        if (node >= 0 && fdt_get_reg(fdt, node, 0, &addr, &size) == 0) {
            const char *st = fdt_get_string(fdt, node, "status");
            if (st == 0 || str_eq(st, "okay") || str_eq(st, "ok")) {
                boot_uart_base = addr;
                boot_has_uart = 1;
            }
        }
    }

    if (boot_initial_el == 2ULL) {
        kputs("boot: EL2 -> EL1\n");
    } else {
        kputs("boot: EL1\n");
    }

    kputs("dtb: ");
    kput_hex(boot_dtb_pa);
    kputs(" (size ");
    kput_dec(fdt_totalsize(fdt));
    root = fdt_find_node(fdt, "/");
    if (root >= 0) {
        s = fdt_get_string(fdt, root, "model");
        if (s == 0) {
            s = fdt_get_string(fdt, root, "compatible");
        }
        if (s != 0) {
            kputs(", ");
            kputs(s);
        }
    }
    kputs(")\n");

    node = fdt_find_node(fdt, "/memory");
    if (node >= 0 && fdt_get_reg(fdt, node, 0, &addr, &size) == 0) {
        kputs("dtb: memory ");
        kput_hex(addr);
        kputs(" size ");
        kput_hex(size);
        kputc('\n');
    }

    node = fdt_find_compatible(fdt, "arm,gic-v3");
    if (node >= 0 && fdt_get_reg(fdt, node, 0, &addr, &size) == 0) {
        uint64_t raddr = 0, rsize = 0;
        boot_gicd_base = addr;
        kputs("dtb: gic ");
        kput_hex(addr);
        if (fdt_get_reg(fdt, node, 1, &raddr, &rsize) == 0) {
            boot_gicr_base = raddr;
            kputs(" / ");
            kput_hex(raddr);
        }
        kputc('\n');
    }

    if (boot_has_uart) {
        kputs("dtb: uart ");
        kput_hex(boot_uart_base);
        kputs(boot_uart_is_pl011 ? " (pl011)\n" : " (mt8183)\n");
    }

    node = fdt_find_node(fdt, "/psci");
    if (node >= 0) {
        s = fdt_get_string(fdt, node, "method");
        if (s != 0) {
            if (str_eq(s, "smc")) {
                boot_psci_use_smc = 1;
            } else if (str_eq(s, "hvc")) {
                boot_psci_use_smc = 0;
            }
            kputs("dtb: psci ");
            kputs(s);
            kputc('\n');
        }
    }

    if (boot_fb_pa != 0ULL) {
        kputs("dtb: fb ");
        kput_hex(boot_fb_pa);
        kputs(" ");
        kput_dec(boot_fb_w);
        kputc('x');
        kput_dec(boot_fb_h);
        kputs(" rot=");
        kput_dec(boot_fb_rotation);
        kputc('\n');
    }

    /* プラットフォーム xHCI (実機 MT8183 / generic-xhci) の検出 */
    {
        const char *matched_compat = 0;
        node = fdt_find_compatible(fdt, "generic-xhci");
        if (node >= 0) {
            matched_compat = "generic-xhci";
        }
        if (node < 0) {
            node = fdt_find_compatible(fdt, "usb-xhci");
            if (node >= 0) {
                matched_compat = "usb-xhci";
            }
        }
        if (node < 0) {
            node = fdt_find_compatible(fdt, "mediatek,mt8183-xhci");
            if (node >= 0) {
                matched_compat = "mediatek,mt8183-xhci";
            }
        }
        if (node < 0) {
            node = fdt_find_compatible(fdt, "mediatek,mtk-xhci");
            if (node >= 0) {
                matched_compat = "mediatek,mtk-xhci";
            }
        }
        if (node >= 0 && fdt_get_reg(fdt, node, 0, &addr, &size) == 0) {
            const char *st = fdt_get_string(fdt, node, "status");
            if (st == 0 || str_eq(st, "okay") || str_eq(st, "ok")) {
                boot_xhci_base = addr;
                kputs("dtb: xhci ");
                kput_hex(addr);
                kputs(" (");
                kputs(matched_compat);
                kputs(")\n");
            }
        } else if (boot_ramoops_console_pa != 0ULL) {
            /* 実機 google,krane-sku176 の /sys/firmware/fdt・cbmem -c 実測値 (0x11200000)。
             * Depthcharge 再生成 DTB での走査失敗原因もログへ出す。 */
            const uint8_t *fb = (const uint8_t *)fdt;
            uint32_t off_s = ((uint32_t)fb[8] << 24) | ((uint32_t)fb[9] << 16) |
                             ((uint32_t)fb[10] << 8) | (uint32_t)fb[11];
            uint32_t sz_s = ((uint32_t)fb[36] << 24) | ((uint32_t)fb[37] << 16) |
                            ((uint32_t)fb[38] << 8) | (uint32_t)fb[39];
            uint32_t pos = 0U, bad_tok = 0U;
            while (pos + 4U <= sz_s) {
                uint32_t tok = ((uint32_t)fb[off_s + pos] << 24) |
                               ((uint32_t)fb[off_s + pos + 1U] << 16) |
                               ((uint32_t)fb[off_s + pos + 2U] << 8) |
                               (uint32_t)fb[off_s + pos + 3U];
                if (tok == 1U) {
                    uint32_t p2 = pos + 4U;
                    while (p2 < sz_s && fb[off_s + p2] != 0U) {
                        p2++;
                    }
                    pos = (p2 + 4U) & ~3U;
                } else if (tok == 2U || tok == 4U) {
                    pos += 4U;
                } else if (tok == 3U) {
                    uint32_t pl = ((uint32_t)fb[off_s + pos + 4U] << 24) |
                                  ((uint32_t)fb[off_s + pos + 5U] << 16) |
                                  ((uint32_t)fb[off_s + pos + 6U] << 8) |
                                  (uint32_t)fb[off_s + pos + 7U];
                    pos += 12U + ((pl + 3U) & ~3U);
                } else if (tok == 9U) {
                    bad_tok = 9U;
                    break;
                } else {
                    bad_tok = tok;
                    break;
                }
            }
            kputs("dtb: xhci not found (node=");
            kput_dec((uint64_t)(node < 0 ? 999999 : node));
            kputs(" off_s=");
            kput_hex(off_s);
            kputs(" sz_s=");
            kput_hex(sz_s);
            kputs(" stop=");
            kput_hex(pos);
            kputs(" tok=");
            kput_hex(bad_tok);
            kputs("), fallback 0x11200000\n");
            boot_xhci_base = 0x11200000ULL;
        }
    }

    /* PCIe ECAM (QEMU virt の qemu-xhci 検証用、Devicetree v0.4 §2.3.8) */
    if (boot_xhci_base == 0ULL) {
        node = fdt_find_compatible(fdt, "pci-host-ecam-generic");
        if (node >= 0 && fdt_get_reg(fdt, node, 0, &addr, &size) == 0) {
            int rlen = 0;
            const uint8_t *rp = (const uint8_t *)fdt_get_prop(fdt, node, "ranges", &rlen);
            boot_pci_ecam_base = addr;
            if (rp != 0 && rlen >= 28) {
                int off;
                for (off = 0; off + 28 <= rlen; off += 28) {
                    uint32_t phys_hi = ((uint32_t)rp[off] << 24) |
                                       ((uint32_t)rp[off + 1] << 16) |
                                       ((uint32_t)rp[off + 2] << 8) |
                                       (uint32_t)rp[off + 3];
                    uint32_t space = (phys_hi >> 24) & 3U;
                    if (space == 2U) { /* 32-bit MMIO space */
                        uint64_t cpu_hi = ((uint64_t)rp[off + 12] << 24) |
                                          ((uint64_t)rp[off + 13] << 16) |
                                          ((uint64_t)rp[off + 14] << 8) |
                                          (uint64_t)rp[off + 15];
                        uint64_t cpu_lo = ((uint64_t)rp[off + 16] << 24) |
                                          ((uint64_t)rp[off + 17] << 16) |
                                          ((uint64_t)rp[off + 18] << 8) |
                                          (uint64_t)rp[off + 19];
                        boot_pci_mmio_base = (cpu_hi << 32) | cpu_lo;
                        break;
                    }
                }
            }
            kputs("dtb: pcie ecam ");
            kput_hex(boot_pci_ecam_base);
            kputs(" mmio ");
            kput_hex(boot_pci_mmio_base);
            kputc('\n');
        }
    }

    /* /chosen の initrd (Depthcharge FIT の ramdisk@1) */
    chosen = fdt_find_node(fdt, "/chosen");
    if (chosen >= 0) {
        uint64_t istart = 0, iend = 0;
        if (fdt_get_u64(fdt, chosen, "linux,initrd-start", &istart) == 0 &&
            fdt_get_u64(fdt, chosen, "linux,initrd-end", &iend) == 0 &&
            iend > istart) {
            uint64_t ilen = iend - istart;
            /* ページプール [0x44000000, 0x4A000000) と重なる場合のみ 0x4A000000 へ退避。
             * 0x50000000 以降は MT8183 の SCP 予約領域があるため safe_limit を 0x50000000 に抑える */
            if (istart < BOARD_PAGE_POOL_END && iend > BOARD_PAGE_POOL_BASE) {
                uint64_t safe_base = BOARD_PAGE_POOL_END;
                uint64_t safe_limit = 0x50000000ULL;
                if (boot_fb_pa >= safe_base && boot_fb_pa < safe_limit) {
                    safe_limit = boot_fb_pa;
                }
                if (boot_dtb_pa >= safe_base && boot_dtb_pa < safe_limit) {
                    safe_limit = boot_dtb_pa;
                }
                if (safe_base + ilen <= safe_limit) {
                    boot_memmove((unsigned char *)(uintptr_t)safe_base,
                                 (const unsigned char *)(uintptr_t)istart,
                                 ilen);
                    istart = safe_base;
                    iend = safe_base + ilen;
                }
            }
            boot_initrd_start = istart;
            boot_initrd_end = iend;
            kputs("dtb: initrd ");
            kput_hex(istart);
            kputs(" size ");
            kput_dec(ilen);
            kputc('\n');
        } else {
            kputs("dtb: initrd absent in /chosen\n");
        }
    }
}

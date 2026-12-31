/* kernel/boards/krane/diag.c -- krane (MT8183) 対話ボード調査モニタ (~help 等)
 *
 * 参照仕様 (doc/clean-room.md 準拠):
 *   - ARMv8-A Architecture Reference Manual (System Registers, Generic Timer)
 *   - ARM GICv3/v4 Architecture Specification (§12.9 Distributor / Redistributor)
 *   - ARM PSCI v1.0 (ARM DEN 0022D: PSCI_VERSION 0x84000000,
 *                    AFFINITY_INFO 0xC4000004, SYSTEM_RESET 0x84000009)
 *   - Devicetree Specification v0.4 (§5.2 Header, §5.4 Structure Block)
 *   - coreboot Table Specification (LBIO / LB_TAG_FORWARD=0x11)
 *   - Intel xHCI Specification Rev 1.2 (§5–§7)
 *   - RFC 4648 §4 (Base64 データ符号化: ~put / ~get ファイル転送)
 *   - IEEE 802.3 CRC32 (多項式 0xEDB88320: 転送整合性検証)
 *
 * 設計上の自前判断:
 *   - 共通層 (syscall.c / nish.c) を汚さず、krane/uart.c の行頭 '~' エスケープから
 *     呼び出すボード固有モニタ。~peek はマップ済み安全範囲の読み取り専用に限定する。
 */

#include <stdint.h>
#include "board.h"
#include "fs.h"
#include "klog.h"
#include "uart.h"
#include "xhci.h"

extern uint64_t boot_dtb_pa;
extern uint64_t boot_initial_el;
extern uint64_t boot_gicd_base;
extern uint64_t boot_gicr_base;
extern uint64_t boot_uart_base;
extern int boot_has_uart;
extern int boot_psci_use_smc;
extern uint64_t boot_ramoops_pa;
extern uint64_t boot_ramoops_size;
extern uint64_t boot_ramoops_console_pa;
extern uint32_t boot_ramoops_console_size;
extern uint64_t boot_xhci_base;
extern uint64_t boot_fb_pa;
extern uint32_t boot_fb_w;
extern uint32_t boot_fb_h;
extern uint32_t boot_fb_stride;
extern uint32_t boot_fb_rotation;
extern uint64_t boot_initrd_start;
extern uint64_t boot_initrd_end;

extern void krane_psci_reset(void);
extern int krane_uart_raw_try_getc(void);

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

static int str_has(const char *hay, const char *needle)
{
    int i, j;
    if (needle[0] == '\0') {
        return 1;
    }
    for (i = 0; hay[i] != '\0'; i++) {
        for (j = 0; needle[j] != '\0' && hay[i + j] == needle[j]; j++) {
        }
        if (needle[j] == '\0') {
            return 1;
        }
    }
    return 0;
}

static uint32_t rd_be32(const uint8_t *p)
{
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
           ((uint32_t)p[2] << 8)  | (uint32_t)p[3];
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

static void put_hex32(uint32_t v)
{
    static const char hex[] = "0123456789abcdef";
    int i;
    for (i = 7; i >= 0; i--) {
        kputc(hex[(v >> (i * 4)) & 0xFU]);
    }
}

static int parse_hex64(const char *s, uint64_t *out)
{
    uint64_t v = 0ULL;
    int any = 0;
    if (s[0] == '0' && (s[1] == 'x' || s[1] == 'X')) {
        s += 2;
    }
    while (*s != '\0' && *s != ' ') {
        char c = *s++;
        uint64_t d;
        if (c >= '0' && c <= '9') {
            d = (uint64_t)(c - '0');
        } else if (c >= 'a' && c <= 'f') {
            d = (uint64_t)(c - 'a' + 10);
        } else if (c >= 'A' && c <= 'F') {
            d = (uint64_t)(c - 'A' + 10);
        } else {
            return -1;
        }
        v = (v << 4) | d;
        any = 1;
    }
    if (!any) {
        return -1;
    }
    *out = v;
    return 0;
}

static uint64_t psci_call(uint64_t fid, uint64_t a1, uint64_t a2)
{
    register uint64_t x0 __asm__("x0") = fid;
    register uint64_t x1 __asm__("x1") = a1;
    register uint64_t x2 __asm__("x2") = a2;
    if (boot_psci_use_smc) {
        __asm__ volatile("smc #0" : "+r"(x0) : "r"(x1), "r"(x2) : "memory");
    } else {
        __asm__ volatile("hvc #0" : "+r"(x0) : "r"(x1), "r"(x2) : "memory");
    }
    return x0;
}

static void cmd_help(void)
{
    kputs("krane-mon commands (prefix with ~ from nish>, or use ~mon):\n");
    kputs("  ~help              : this list\n");
    kputs("  ~cpu               : ARMv8 regs + PSCI version & 8-core status\n");
    kputs("  ~mem               : boot memory map + coreboot LBIO tags\n");
    kputs("  ~dtb [filter]      : walk live DTB nodes & check stop offset\n");
    kputs("  ~gic               : GICv3 Distributor / Redistributor status\n");
    kputs("  ~xhci              : xHCI caps/ops/MFINDEX/xECP/slots/EPs\n");
    kputs("  ~usb               : live Hub port status + HID/CDC summary\n");
    kputs("  ~kbd [proto1]      : Hammer EP5 live 3s debug (+ optional Report proto)\n");
    kputs("  ~peek <hex> [n]    : safe read-only 32-bit dump (n<=64)\n");
    kputs("  ~put <path> [x]    : receive Base64 file into RAM FS (x=chmod +x)\n");
    kputs("  ~get <path>        : send RAM FS file as Base64 + CRC32\n");
    kputs("  ~reboot            : PSCI SYSTEM_RESET back to ChromeOS\n");
    kputs("  ~mon               : interactive krane-mon> prompt (q to exit)\n");
}

static void cmd_cpu(void)
{
    uint64_t el, midr, mpidr, cnt, frq, sctlr, tcr, daif, vbar, ctr;
    uint64_t pver;
    static const uint64_t affs[8] = {
        0x000, 0x001, 0x002, 0x003,
        0x100, 0x101, 0x102, 0x103
    };
    int i;

    __asm__ volatile("mrs %0, CurrentEL" : "=r"(el));
    __asm__ volatile("mrs %0, midr_el1" : "=r"(midr));
    __asm__ volatile("mrs %0, mpidr_el1" : "=r"(mpidr));
    __asm__ volatile("mrs %0, cntpct_el0" : "=r"(cnt));
    __asm__ volatile("mrs %0, cntfrq_el0" : "=r"(frq));
    __asm__ volatile("mrs %0, sctlr_el1" : "=r"(sctlr));
    __asm__ volatile("mrs %0, tcr_el1" : "=r"(tcr));
    __asm__ volatile("mrs %0, daif" : "=r"(daif));
    __asm__ volatile("mrs %0, vbar_el1" : "=r"(vbar));
    __asm__ volatile("mrs %0, ctr_el0" : "=r"(ctr));

    kputs("cpu: EL="); kput_dec((el >> 2) & 3ULL);
    kputs(" (init EL="); kput_dec(boot_initial_el);
    kputs(") MIDR="); kput_hex(midr);
    kputs(" MPIDR="); kput_hex(mpidr);
    kputc('\n');
    kputs("  CNTPCT="); kput_dec(cnt);
    kputs(" CNTFRQ="); kput_dec(frq);
    kputs(" DAIF="); kput_hex(daif);
    kputc('\n');
    kputs("  SCTLR="); kput_hex(sctlr);
    kputs(" TCR="); kput_hex(tcr);
    kputs(" VBAR="); kput_hex(vbar);
    kputc('\n');
    kputs("  CTR="); kput_hex(ctr);
    kputs(" dline="); kput_dec(4ULL << ((ctr >> 16) & 0xFULL));
    kputc('\n');

    pver = psci_call(0x84000000ULL, 0ULL, 0ULL);
    kputs("  PSCI ver="); kput_dec((pver >> 16) & 0xFFFFULL);
    kputc('.'); kput_dec(pver & 0xFFFFULL);
    kputs(" cores:");
    for (i = 0; i < 8; i++) {
        uint64_t st = psci_call(0xC4000004ULL, affs[i], 0ULL);
        kputc(' ');
        kput_hex(affs[i]);
        kputc('=');
        kput_dec(st & 0xFFULL);
    }
    kputc('\n');
}

static void dump_coreboot_tags(uint64_t cb_pa)
{
    int hop;
    for (hop = 0; hop < 2 && cb_pa != 0ULL; hop++) {
        const uint8_t *hdr = (const uint8_t *)(uintptr_t)cb_pa;
        uint32_t hdr_bytes, tbl_bytes, tbl_entries, off, i;
        uint64_t next_pa = 0ULL;
        if (rd_le32(hdr) != 0x4F49424CU) {
            return;
        }
        hdr_bytes = rd_le32(hdr + 4);
        tbl_bytes = rd_le32(hdr + 12);
        tbl_entries = rd_le32(hdr + 20);
        kputs("coreboot: LBIO@"); kput_hex(cb_pa);
        kputs(" entries="); kput_dec(tbl_entries);
        kputs(" bytes="); kput_dec(tbl_bytes);
        kputc('\n');
        off = 0U;
        for (i = 0U; i < tbl_entries && off + 8U <= tbl_bytes; i++) {
            const uint8_t *rec = hdr + hdr_bytes + off;
            uint32_t tag = rd_le32(rec);
            uint32_t sz = rd_le32(rec + 4);
            if (sz < 8U || off + sz > tbl_bytes) {
                break;
            }
            kputs("  tag=0x"); put_hex32(tag);
            kputs(" sz="); kput_dec(sz);
            if (tag == 0x11U && sz >= 16U) {
                next_pa = rd_le64(rec + 8);
                kputs(" forward="); kput_hex(next_pa);
            } else if (tag == 0x12U && sz >= 40U) {
                kputs(" fb_pa="); kput_hex(rd_le64(rec + 8));
                kputs(" "); kput_dec(rd_le32(rec + 16));
                kputc('x'); kput_dec(rd_le32(rec + 20));
            }
            kputc('\n');
            off += sz;
        }
        cb_pa = next_pa;
    }
}

static void cmd_mem(void)
{
    kputs("mem: dtb="); kput_hex(boot_dtb_pa);
    kputs(" initrd="); kput_hex(boot_initrd_start);
    kputs(".."); kput_hex(boot_initrd_end);
    kputc('\n');
    kputs("  ramoops="); kput_hex(boot_ramoops_pa);
    kputs(" sz="); kput_hex(boot_ramoops_size);
    kputs(" con="); kput_hex(boot_ramoops_console_pa);
    kputc('\n');
    kputs("  gicd="); kput_hex(boot_gicd_base);
    kputs(" gicr="); kput_hex(boot_gicr_base);
    kputs(" xhci="); kput_hex(boot_xhci_base);
    kputs(" uart="); kput_hex(boot_uart_base);
    kputs(" (en="); kput_dec((uint64_t)boot_has_uart);
    kputs(")\n");
    kputs("  fb pa="); kput_hex(boot_fb_pa);
    kputs(" "); kput_dec(boot_fb_w);
    kputc('x'); kput_dec(boot_fb_h);
    kputs(" stride="); kput_dec(boot_fb_stride);
    kputs(" rot="); kput_dec(boot_fb_rotation);
    kputc('\n');
    if (boot_ramoops_pa >= 0xFFE00000ULL) {
        dump_coreboot_tags(0xFFED9000ULL);
    }
}

static void cmd_dtb(const char *filter)
{
    const uint8_t *fb;
    uint32_t magic, total, off_s, sz_s, off_str, pos;
    int depth = 0, shown = 0;

    if (boot_dtb_pa == 0ULL) {
        kputs("dtb: absent\n");
        return;
    }
    fb = (const uint8_t *)(uintptr_t)boot_dtb_pa;
    magic = rd_be32(fb + 0);
    total = rd_be32(fb + 4);
    off_s = rd_be32(fb + 8);
    off_str = rd_be32(fb + 12);
    sz_s = rd_be32(fb + 36);
    kputs("dtb: pa="); kput_hex(boot_dtb_pa);
    kputs(" magic="); kput_hex(magic);
    kputs(" total="); kput_dec(total);
    kputs(" off_s="); kput_hex(off_s);
    kputs(" sz_s="); kput_hex(sz_s);
    kputs(" off_str="); kput_hex(off_str);
    kputc('\n');
    if (magic != 0xD00DFEEDU) {
        return;
    }

    pos = 0U;
    while (pos + 4U <= sz_s) {
        uint32_t tok = rd_be32(fb + off_s + pos);
        if (tok == 1U) { /* FDT_BEGIN_NODE */
            const char *name = (const char *)(fb + off_s + pos + 4U);
            uint32_t nl = 0U;
            while (pos + 4U + nl < sz_s && name[nl] != '\0') {
                nl++;
            }
            if ((filter[0] != '\0' && str_has(name, filter)) ||
                (filter[0] == '\0' && depth <= 2)) {
                if (shown < 48) {
                    int d;
                    kputs("  ");
                    for (d = 0; d < depth; d++) {
                        kputs("  ");
                    }
                    kputs(name[0] ? name : "/");
                    kputs(" @"); kput_hex(pos);
                    kputc('\n');
                    shown++;
                }
            }
            depth++;
            pos += 4U + ((nl + 1U + 3U) & ~3U);
        } else if (tok == 2U) { /* FDT_END_NODE */
            depth--;
            pos += 4U;
        } else if (tok == 3U) { /* FDT_PROP */
            uint32_t pl;
            if (pos + 12U > sz_s) {
                break;
            }
            pl = rd_be32(fb + off_s + pos + 4U);
            pos += 12U + ((pl + 3U) & ~3U);
        } else if (tok == 4U) { /* FDT_NOP */
            pos += 4U;
        } else if (tok == 9U) { /* FDT_END */
            kputs("dtb: clean FDT_END at "); kput_hex(pos); kputc('\n');
            return;
        } else {
            uint32_t base_off = (pos >= 16U) ? (pos - 16U) : 0U;
            uint32_t j;
            kputs("dtb: BAD tok="); kput_hex(tok);
            kputs(" at struct+"); kput_hex(pos);
            kputs(" (pa="); kput_hex(boot_dtb_pa + off_s + pos);
            kputs(")\n  hex around stop:");
            for (j = 0U; j < 48U && base_off + j + 4U <= sz_s; j += 4U) {
                if ((j & 15U) == 0U) {
                    kputs("\n   ");
                    put_hex32(base_off + j);
                    kputs(": ");
                }
                put_hex32(rd_be32(fb + off_s + base_off + j));
                kputc(' ');
            }
            kputc('\n');
            return;
        }
    }
    kputs("dtb: reached end pos="); kput_hex(pos); kputc('\n');
}

static void cmd_gic(void)
{
    uint64_t gicd = boot_gicd_base != 0ULL ? boot_gicd_base : BOARD_GICD_BASE;
    uint64_t gicr = boot_gicr_base != 0ULL ? boot_gicr_base : BOARD_GICR_BASE;
    uint64_t sgi = gicr + 0x10000ULL;
    uint32_t ctlr = *(volatile uint32_t *)(uintptr_t)(gicd + 0x0000ULL);
    uint32_t typer = *(volatile uint32_t *)(uintptr_t)(gicd + 0x0004ULL);
    uint32_t max_it = ((typer & 0x1FU) + 1U) * 32U;
    uint32_t n;

    if (max_it > 1020U) {
        max_it = 1020U;
    }
    kputs("gic: GICD@"); kput_hex(gicd);
    kputs(" CTLR="); kput_hex(ctlr);
    kputs(" TYPER="); kput_hex(typer);
    kputs(" max_it="); kput_dec(max_it);
    kputc('\n');
    kputs("  GICD enabled/pending SPIs:");
    for (n = 1U; n * 32U < max_it; n++) {
        uint32_t en = *(volatile uint32_t *)(uintptr_t)(gicd + 0x0100ULL + (uint64_t)n * 4ULL);
        uint32_t pe = *(volatile uint32_t *)(uintptr_t)(gicd + 0x0200ULL + (uint64_t)n * 4ULL);
        if (en != 0U || pe != 0U) {
            kputs(" ["); kput_dec(n * 32U);
            kputs(":en="); put_hex32(en);
            kputs(",pe="); put_hex32(pe);
            kputs("]");
        }
    }
    kputc('\n');
    kputs("  GICR@"); kput_hex(gicr);
    kputs(" WAKER="); kput_hex(*(volatile uint32_t *)(uintptr_t)(gicr + 0x0014ULL));
    kputs(" SGI/PPI en="); put_hex32(*(volatile uint32_t *)(uintptr_t)(sgi + 0x0100ULL));
    kputs(" pe="); put_hex32(*(volatile uint32_t *)(uintptr_t)(sgi + 0x0200ULL));
    kputc('\n');
}

static int peek_addr_safe(uint64_t addr, uint64_t len)
{
    uint64_t end = addr + len;
    if (end < addr) {
        return 0;
    }
    /* マップ済み安全領域のみ許可 (MMIO <1GB, RAM 1..2GB, CBMEM/ramoops 末尾2MB) */
    if (end <= 0x40000000ULL) {
        return 1;
    }
    if (addr >= 0x40000000ULL && end <= 0x80000000ULL) {
        return 1;
    }
    if (boot_ramoops_pa >= 0xFFE00000ULL &&
        addr >= 0xFFE00000ULL && end <= 0x100000000ULL) {
        return 1;
    }
    return 0;
}

static void cmd_peek(const char *arg)
{
    uint64_t addr = 0ULL;
    uint64_t cnt = 16ULL;
    const char *p = arg;
    uint64_t i;

    while (*p == ' ') {
        p++;
    }
    if (parse_hex64(p, &addr) != 0) {
        kputs("usage: ~peek <hex_addr> [words<=64]\n");
        return;
    }
    while (*p != '\0' && *p != ' ') {
        p++;
    }
    while (*p == ' ') {
        p++;
    }
    if (*p != '\0') {
        uint64_t c = 0ULL;
        while (*p >= '0' && *p <= '9') {
            c = c * 10ULL + (uint64_t)(*p - '0');
            p++;
        }
        if (c > 0ULL) {
            cnt = c;
        }
    }
    if (cnt > 64ULL) {
        cnt = 64ULL; /* 自前判断: 1 回のダンプ上限 64 語 (256B) */
    }
    addr &= ~3ULL;
    if (!peek_addr_safe(addr, cnt * 4ULL)) {
        kputs("peek: address outside safe mapped range\n");
        return;
    }
    for (i = 0ULL; i < cnt; i++) {
        uint32_t v;
        if ((i & 3ULL) == 0ULL) {
            kput_hex(addr + i * 4ULL);
            kputs(": ");
        }
        v = *(volatile uint32_t *)(uintptr_t)(addr + i * 4ULL);
        __asm__ volatile("dsb ld" ::: "memory");
        put_hex32(v);
        kputc(((i & 3ULL) == 3ULL || i + 1ULL == cnt) ? '\n' : ' ');
    }
}

static void diag_readline(char *buf, int cap);

/* IEEE 802.3 CRC32 (多項式 0xEDB88320) */
static uint32_t diag_crc32_step(uint32_t crc, const uint8_t *p, uint32_t n)
{
    uint32_t i;
    int b;
    for (i = 0U; i < n; i++) {
        crc ^= (uint32_t)p[i];
        for (b = 0; b < 8; b++) {
            if (crc & 1U) {
                crc = (crc >> 1) ^ 0xEDB88320U;
            } else {
                crc >>= 1;
            }
        }
    }
    return crc;
}

/* RFC 4648 §4 Base64 1 文字デコード (不正文字は -1, '=' は -2) */
static int b64_val(char c)
{
    if (c >= 'A' && c <= 'Z') {
        return c - 'A';
    }
    if (c >= 'a' && c <= 'z') {
        return c - 'a' + 26;
    }
    if (c >= '0' && c <= '9') {
        return c - '0' + 52;
    }
    if (c == '+') {
        return 62;
    }
    if (c == '/') {
        return 63;
    }
    if (c == '=') {
        return -2;
    }
    return -1;
}

/* ~put <path> [x]: RFC 4648 Base64 行単位受信 + 各行 OK 応答 (フロー制御) + CRC32 */
static void cmd_put(const char *arg)
{
    char path[FS_NAME_MAX];
    char line[128];
    uint8_t raw[96];
    const char *p = arg;
    int plen = 0;
    int exec_flag = 0;
    struct fs_file *f;
    uint64_t total = 0ULL;
    uint32_t crc = 0xFFFFFFFFU;

    while (*p == ' ' || *p == '/') {
        p++;
    }
    while (*p != '\0' && *p != ' ' && plen < FS_NAME_MAX - 1) {
        path[plen++] = *p++;
    }
    path[plen] = '\0';
    while (*p == ' ') {
        p++;
    }
    if (*p == 'x' || (*p == '+' && p[1] == 'x')) {
        exec_flag = 1;
    }
    if (plen == 0) {
        kputs("PUT_ERR usage: ~put <path> [x]\n");
        return;
    }
    f = fs_create(path, 0);
    if (f == 0) {
        kputs("PUT_ERR cannot create ");
        kputs(path);
        kputc('\n');
        return;
    }
    if (exec_flag) {
        f->mode = FS_MODE_EXEC;
    }
    kputs("PUT_READY\n");
    xhci_cdc_flush();

    for (;;) {
        int i = 0;
        uint32_t out_n = 0U;
        diag_readline(line, (int)sizeof(line));
        if (line[0] == '\0' || (line[0] == '.' && line[1] == '\0')) {
            break;
        }
        while (line[i] != '\0') {
            int vals[4];
            int k = 0;
            while (k < 4 && line[i] != '\0') {
                int v = b64_val(line[i++]);
                if (v == -1) {
                    continue;
                }
                vals[k++] = v;
            }
            if (k < 4) {
                break;
            }
            if (vals[0] < 0 || vals[1] < 0) {
                break;
            }
            if (out_n + 3U > sizeof(raw)) {
                break;
            }
            raw[out_n++] = (uint8_t)((vals[0] << 2) | (vals[1] >> 4));
            if (vals[2] >= 0) {
                raw[out_n++] = (uint8_t)(((vals[1] & 0xF) << 4) | (vals[2] >> 2));
                if (vals[3] >= 0) {
                    raw[out_n++] = (uint8_t)(((vals[2] & 0x3) << 6) | vals[3]);
                }
            }
        }
        if (out_n > 0U) {
            uint64_t w = fs_write_data(f, raw, out_n);
            if (w != (uint64_t)out_n) {
                kputs("PUT_ERR no space\n");
                xhci_cdc_flush();
                return;
            }
            crc = diag_crc32_step(crc, raw, out_n);
            total += w;
        }
        kputs("OK\n");
        xhci_cdc_flush();
    }
    kputs("PUT_DONE bytes=");
    kput_dec(total);
    kputs(" crc=");
    put_hex32(crc ^ 0xFFFFFFFFU);
    kputs(" exec=");
    kput_dec((uint64_t)exec_flag);
    kputc('\n');
}

/* ~get <path>: RAM FS ファイルを RFC 4648 Base64 + CRC32 で送信 */
static void cmd_get(const char *arg)
{
    static const char b64[] =
        "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    char path[FS_NAME_MAX];
    const char *p = arg;
    int plen = 0;
    struct fs_file *f;
    uint8_t buf[48];
    uint64_t pos = 0ULL;
    uint32_t crc = 0xFFFFFFFFU;

    while (*p == ' ' || *p == '/') {
        p++;
    }
    while (*p != '\0' && *p != ' ' && plen < FS_NAME_MAX - 1) {
        path[plen++] = *p++;
    }
    path[plen] = '\0';
    if (plen == 0) {
        kputs("GET_ERR usage: ~get <path>\n");
        return;
    }
    f = fs_find(path);
    if (f == 0 || f->is_dir) {
        kputs("GET_ERR not found: ");
        kputs(path);
        kputc('\n');
        return;
    }
    kputs("GET_BEGIN bytes=");
    kput_dec(f->size);
    kputc('\n');
    while (pos < f->size) {
        uint64_t chunk = f->size - pos;
        uint64_t got, i;
        if (chunk > sizeof(buf)) {
            chunk = sizeof(buf);
        }
        got = fs_read_at(f, pos, buf, chunk);
        if (got == 0ULL) {
            break;
        }
        crc = diag_crc32_step(crc, buf, (uint32_t)got);
        for (i = 0ULL; i < got; i += 3ULL) {
            uint32_t b0 = buf[i];
            uint32_t b1 = (i + 1ULL < got) ? buf[i + 1ULL] : 0U;
            uint32_t b2 = (i + 2ULL < got) ? buf[i + 2ULL] : 0U;
            kputc(b64[(b0 >> 2) & 0x3FU]);
            kputc(b64[((b0 & 3U) << 4) | ((b1 >> 4) & 0xFU)]);
            kputc((i + 1ULL < got) ? b64[((b1 & 0xFU) << 2) | ((b2 >> 6) & 3U)] : '=');
            kputc((i + 2ULL < got) ? b64[b2 & 0x3FU] : '=');
        }
        kputc('\n');
        xhci_cdc_flush();
        pos += got;
    }
    kputs("GET_END crc=");
    put_hex32(crc ^ 0xFFFFFFFFU);
    kputc('\n');
}

static int diag_exec_line(const char *line)
{
    char cmd[24];
    const char *p = line;
    const char *arg;
    int len = 0;

    while (*p == ' ' || *p == '~') {
        p++;
    }
    if (*p == '\0') {
        cmd_help();
        return 0;
    }
    while (*p != '\0' && *p != ' ' && len < (int)sizeof(cmd) - 1) {
        cmd[len++] = *p++;
    }
    cmd[len] = '\0';
    while (*p == ' ') {
        p++;
    }
    arg = p;

    if (str_eq(cmd, "q") || str_eq(cmd, "quit") || str_eq(cmd, "exit")) {
        return 1;
    }
    if (str_eq(cmd, "help") || str_eq(cmd, "?")) {
        cmd_help();
    } else if (str_eq(cmd, "cpu")) {
        cmd_cpu();
    } else if (str_eq(cmd, "mem")) {
        cmd_mem();
    } else if (str_eq(cmd, "dtb")) {
        cmd_dtb(arg);
    } else if (str_eq(cmd, "gic")) {
        cmd_gic();
    } else if (str_eq(cmd, "xhci")) {
        xhci_diag_full();
    } else if (str_eq(cmd, "usb")) {
        xhci_diag_usb();
    } else if (str_eq(cmd, "kbd")) {
        xhci_diag_kbd(str_eq(arg, "proto1"));
    } else if (str_eq(cmd, "peek")) {
        cmd_peek(arg);
    } else if (str_eq(cmd, "put")) {
        cmd_put(arg);
    } else if (str_eq(cmd, "get")) {
        cmd_get(arg);
    } else if (str_eq(cmd, "reboot")) {
        kputs("krane: invoking PSCI SYSTEM_RESET...\n");
        xhci_cdc_flush();
        krane_psci_reset();
    } else if (str_eq(cmd, "mon")) {
        return 2;
    } else {
        kputs("krane-mon: unknown command '");
        kputs(cmd);
        kputs("' (try ~help)\n");
    }
    xhci_cdc_flush();
    return 0;
}

static void diag_readline(char *buf, int cap)
{
    int len = 0;
    for (;;) {
        int c = krane_uart_raw_try_getc();
        if (c < 0) {
            continue;
        }
        if (c == '\r' || c == '\n') {
            buf[len] = '\0';
            return;
        }
        if ((c == 0x08 || c == 0x7F) && len > 0) {
            len--;
            continue;
        }
        if (c >= 0x20 && c < 0x7F && len < cap - 1) {
            buf[len++] = (char)c;
        }
    }
}

void krane_mon_from_tilde(void)
{
    char line[96];
    int rc;

    diag_readline(line, (int)sizeof(line));
    kputc('\n');
    rc = diag_exec_line(line);
    if (rc == 2) {
        kputs("krane-mon: interactive mode (type 'help' or 'q' to return to nish>)\n");
        for (;;) {
            kputs("krane-mon> ");
            xhci_cdc_flush();
            diag_readline(line, (int)sizeof(line));
            kputc('\n');
            if (diag_exec_line(line) == 1) {
                break;
            }
        }
    }
    xhci_cdc_flush();
}

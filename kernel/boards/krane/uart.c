/* uart.c -- 32-bit 境界配置 (reg-shift=2) NS16550A / 8250 互換 UART ドライバ (krane)
 *
 * 参照仕様:
 *   - National Semiconductor PC16550D / NS16550A データシート
 *     (+0x00 RBR/THR、レジスタ番号 5 = LSR: bit0 = DR 受信あり、bit5 = THRE 送信空き)
 *   - Devicetree Specification v0.4 (serial ノードの reg / status / reg-shift=2)
 *     32-bit 境界配置のためレジスタ番号 5 (LSR) のオフセットは 5 * 4 = 0x14。
 *
 * ケーブル未接続の Chromebook 実機では UART0 のクロックが止まっている
 * 場合があるため、DTB で status="okay" のときだけアクセスし、送信待ちにも
 * 上限を設けて起動ハングを防ぐ (自前判断)。
 */

#include <stdint.h>
#include "board.h"
#include "uart.h"
#include "xhci.h"

extern uint64_t boot_uart_base;
extern int boot_has_uart;
extern int boot_uart_is_pl011;
extern uint64_t boot_ramoops_console_pa;
extern uint32_t boot_ramoops_console_size;
extern void krane_mon_from_tilde(void);

/* Linux pstore / ramoops persistent_ram_buffer ABI (公開仕様: Documentation/admin-guide/ramoops.rst)
 * 先頭 12 バイト: sig ("DBGC" = 0x43474244), start, size、以降にログ本文を追記する。 */
#define RAMOOPS_SIG 0x43474244U
static uint32_t ramoops_pos;

static void ramoops_putc(char c)
{
    volatile uint32_t *hdr;
    volatile uint8_t *buf;
    uint32_t cap;

    if (boot_ramoops_console_pa == 0ULL || boot_ramoops_console_size <= 16U) {
        return;
    }
    cap = boot_ramoops_console_size - 16U;
    if (ramoops_pos >= cap) {
        return;
    }
    hdr = (volatile uint32_t *)(uintptr_t)boot_ramoops_console_pa;
    buf = (volatile uint8_t *)(uintptr_t)(boot_ramoops_console_pa + 12ULL);
    if (hdr[0] != RAMOOPS_SIG) {
        hdr[0] = RAMOOPS_SIG;
        ramoops_pos = 0U;
    }
    buf[ramoops_pos++] = (uint8_t)c;
    hdr[1] = ramoops_pos;
    hdr[2] = ramoops_pos;
    __asm__ volatile("dsb sy" ::: "memory");
}

#define MTK_UART_RBR_THR  0x00ULL
#define MTK_UART_LSR      0x14ULL
#define MTK_LSR_DR        (1U << 0)
#define MTK_LSR_THRE      (1U << 5)

/* ARM PL011 (ARM DDI 0183G, QEMU virt 検証時のみ) */
#define PL011_DR          0x00ULL
#define PL011_FR          0x18ULL
#define PL011_FR_RXFE     (1U << 4)
#define PL011_FR_TXFF     (1U << 5)

static inline volatile uint32_t *uart_reg(uint64_t off)
{
    uint64_t base = boot_uart_base != 0ULL ? boot_uart_base : BOARD_UART_BASE;
    return (volatile uint32_t *)(uintptr_t)(base + off);
}

void uart_init(void)
{
    /* coreboot / Depthcharge による既定初期化を引き継ぐ (未有効時は触らない) */
}

void uart_replay_ramoops_to_cdc(void)
{
    volatile uint32_t *hdr;
    volatile uint8_t *buf;
    uint32_t i, n;

    if (!xhci_cdc_present() || boot_ramoops_console_pa == 0ULL) {
        return;
    }
    hdr = (volatile uint32_t *)(uintptr_t)boot_ramoops_console_pa;
    buf = (volatile uint8_t *)(uintptr_t)(boot_ramoops_console_pa + 12ULL);
    if (hdr[0] != RAMOOPS_SIG) {
        return;
    }
    n = ramoops_pos;
    if (n > boot_ramoops_console_size - 16U) {
        n = boot_ramoops_console_size - 16U;
    }
    for (i = 0U; i < n; i++) {
        xhci_cdc_putc((char)buf[i]);
    }
    xhci_cdc_flush();
}

void uart_putc(char c)
{
    uint32_t spin;
    ramoops_putc(c);
    if (xhci_cdc_present()) {
        xhci_cdc_putc(c);
    }
    if (!boot_has_uart) {
        return;
    }
    if (boot_uart_is_pl011) {
        for (spin = 0; spin < 100000U; spin++) {
            if ((*uart_reg(PL011_FR) & PL011_FR_TXFF) == 0U) {
                *uart_reg(PL011_DR) = (uint32_t)(unsigned char)c;
                return;
            }
        }
        return;
    }
    for (spin = 0; spin < 100000U; spin++) {
        if ((*uart_reg(MTK_UART_LSR) & MTK_LSR_THRE) != 0U) {
            *uart_reg(MTK_UART_RBR_THR) = (uint32_t)(unsigned char)c;
            return;
        }
    }
}

static int uart_at_bol = 1;

int krane_uart_raw_try_getc(void)
{
    int kc = xhci_cdc_try_getc();
    if (kc >= 0) {
        return kc;
    }
    kc = xhci_kbd_try_getc();
    if (kc >= 0) {
        return kc;
    }
    if (!boot_has_uart) {
        return -1;
    }
    if (boot_uart_is_pl011) {
        if ((*uart_reg(PL011_FR) & PL011_FR_RXFE) != 0U) {
            return -1;
        }
        return (int)(*uart_reg(PL011_DR) & 0xFFU);
    }
    if ((*uart_reg(MTK_UART_LSR) & MTK_LSR_DR) == 0U) {
        return -1;
    }
    return (int)(*uart_reg(MTK_UART_RBR_THR) & 0xFFU);
}

int uart_try_getc(void)
{
    int c = krane_uart_raw_try_getc();
    if (c < 0) {
        return -1;
    }
    if (uart_at_bol && c == '~') {
        krane_mon_from_tilde();
        uart_at_bol = 1;
        return '\n';
    }
    uart_at_bol = (c == '\n' || c == '\r');
    return c;
}

char uart_getc(void)
{
    for (;;) {
        int c = uart_try_getc();
        if (c >= 0) {
            return (char)c;
        }
        if (!boot_has_uart && !xhci_kbd_present() && !xhci_cdc_present()) {
            __asm__ volatile("wfi");
        }
    }
}

void uart_puts(const char *s)
{
    while (*s != '\0') {
        uart_putc(*s);
        s++;
    }
}

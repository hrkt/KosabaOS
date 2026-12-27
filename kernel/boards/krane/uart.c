/* uart.c -- MediaTek MT8183 (mt6577-uart / 8250 互換) UART ドライバ (krane)
 *
 * 仕様の根拠: Linux drivers/tty/serial/8250/8250_mtk.c および mt8183.dtsi
 *   - 基底アドレス: 0x11002000 (DTB の reg があればそちらを使用)
 *   - +0x00 RBR/THR (送受信 1 バイト)
 *   - +0x14 LSR (bit0 = DR 受信あり、bit5 = THRE 送信空き)
 *
 * ケーブル未接続の Chromebook 実機では UART0 のクロックが止まっている
 * 場合があるため、DTB で status="okay" のときだけアクセスし、送信待ちにも
 * 上限を設けて起動ハングを防ぐ。
 */

#include <stdint.h>
#include "board.h"
#include "uart.h"

extern uint64_t boot_uart_base;
extern int boot_has_uart;

#define MTK_UART_RBR_THR  0x00ULL
#define MTK_UART_LSR      0x14ULL
#define MTK_LSR_DR        (1U << 0)
#define MTK_LSR_THRE      (1U << 5)

static inline volatile uint32_t *uart_reg(uint64_t off)
{
    uint64_t base = boot_uart_base != 0ULL ? boot_uart_base : BOARD_UART_BASE;
    return (volatile uint32_t *)(uintptr_t)(base + off);
}

void uart_init(void)
{
    /* coreboot / Depthcharge による既定初期化を引き継ぐ (未有効時は触らない) */
}

void uart_putc(char c)
{
    uint32_t spin;
    if (!boot_has_uart) {
        return;
    }
    for (spin = 0; spin < 100000U; spin++) {
        if ((*uart_reg(MTK_UART_LSR) & MTK_LSR_THRE) != 0U) {
            *uart_reg(MTK_UART_RBR_THR) = (uint32_t)(unsigned char)c;
            return;
        }
    }
}

char uart_getc(void)
{
    if (!boot_has_uart) {
        for (;;) {
            __asm__ volatile("wfi");
        }
    }
    while ((*uart_reg(MTK_UART_LSR) & MTK_LSR_DR) == 0U) {
    }
    return (char)(*uart_reg(MTK_UART_RBR_THR) & 0xFFU);
}

int uart_try_getc(void)
{
    if (!boot_has_uart) {
        return -1;
    }
    if ((*uart_reg(MTK_UART_LSR) & MTK_LSR_DR) == 0U) {
        return -1;
    }
    return (int)(*uart_reg(MTK_UART_RBR_THR) & 0xFFU);
}

void uart_puts(const char *s)
{
    while (*s != '\0') {
        uart_putc(*s);
        s++;
    }
}

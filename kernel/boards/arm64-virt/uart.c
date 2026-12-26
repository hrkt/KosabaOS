/* uart.c -- ARM PL011 UART ドライバ (arm64-virt)
 *
 * QEMU aarch64 virt の PL011 UART0 は 0x09000000 に配置される。
 *   +0x000  UARTDR    データレジスタ (送受信 1 バイト)
 *   +0x018  UARTFR    フラグレジスタ (bit4 = RXFE 受信空、bit5 = TXFF 送信満杯)
 *   +0x02C  UARTLCR_H ライン制御 (0x70 = 8N1 + FIFO 有効)
 *   +0x030  UARTCR    制御レジスタ (0x301 = UARTEN | TXE | RXE)
 */

#include <stdint.h>
#include "uart.h"

#define PL011_BASE  0x09000000ULL
#define REG32(off)  (*(volatile uint32_t *)(PL011_BASE + (off)))

#define UARTDR      0x000
#define UARTFR      0x018
#define UARTLCR_H   0x02C
#define UARTCR      0x030
#define UARTIMSC    0x038

#define FR_RXFE     (1U << 4)
#define FR_TXFF     (1U << 5)

void uart_init(void)
{
    REG32(UARTCR) = 0;          /* 一旦停止 */
    REG32(UARTIMSC) = 0;        /* 割り込みマスク (ポーリング駆動) */
    REG32(UARTLCR_H) = 0x70;    /* 8N1 + FIFO 有効 */
    REG32(UARTCR) = 0x301;      /* UARTEN | TXE | RXE */
}

void uart_putc(char c)
{
    while (REG32(UARTFR) & FR_TXFF) {
    }
    REG32(UARTDR) = (uint32_t)(unsigned char)c;
}

char uart_getc(void)
{
    while (REG32(UARTFR) & FR_RXFE) {
    }
    return (char)(REG32(UARTDR) & 0xFF);
}

int uart_try_getc(void)
{
    if (REG32(UARTFR) & FR_RXFE) {
        return -1;
    }
    return (int)(REG32(UARTDR) & 0xFF);
}

void uart_puts(const char *s)
{
    while (*s != '\0') {
        uart_putc(*s);
        s++;
    }
}

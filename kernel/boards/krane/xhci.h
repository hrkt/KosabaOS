/* kernel/boards/krane/xhci.h -- Intel xHCI 1.2 + USB HID Keyboard / CDC-ACM Serial (krane)
 *
 * 参照仕様:
 *   - Intel eXtensible Host Controller Interface (xHCI) Specification Rev 1.2
 *   - USB 2.0 Specification (§9 Device Framework, §11 Hub Specification)
 *   - USB Device Class Definition for HID v1.11 (Appendix B.1 Boot Keyboard)
 *   - USB HID Usage Tables v1.12 (§10 Keyboard/Keypad Page 0x07)
 *   - USB Class Definitions for Communication Devices (CDC) Rev 1.2 / PSTN 1.2 (ACM)
 */

#ifndef KOSABAOS_KRANE_XHCI_H
#define KOSABAOS_KRANE_XHCI_H

/* MMU / タイマ有効化後に呼び出し、xHCI コントローラと USB HID / CDC-ACM を初期化する */
void xhci_init(void);

/* 非ブロッキングで USB キーボードから 1 バイト取得する (無ければ -1) */
int xhci_kbd_try_getc(void);

/* 初期化済みの USB HID キーボードが 1 台以上あるか */
int xhci_kbd_present(void);

/* USB CDC-ACM (ESP32-C3 / RP2040 Pico 等の仮想シリアル) コンソール */
int xhci_cdc_present(void);
void xhci_cdc_putc(char c);
void xhci_cdc_flush(void);
int xhci_cdc_try_getc(void);

/* 対話モニタ (diag.c) 向け xHCI / USB ライブ調査 */
void xhci_diag_full(void);
void xhci_diag_usb(void);
void xhci_diag_kbd(int set_proto1);

#endif

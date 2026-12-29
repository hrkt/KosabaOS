/* kernel/boards/krane/xhci.h -- Intel xHCI 1.2 + USB HID Boot Keyboard (krane)
 *
 * 参照仕様:
 *   - Intel eXtensible Host Controller Interface (xHCI) Specification Rev 1.2
 *   - USB 2.0 Specification (§9 Device Framework, §11 Hub Specification)
 *   - USB Device Class Definition for HID v1.11 (Appendix B.1 Boot Keyboard)
 *   - USB HID Usage Tables v1.12 (§10 Keyboard/Keypad Page 0x07)
 */

#ifndef KOSABAOS_KRANE_XHCI_H
#define KOSABAOS_KRANE_XHCI_H

/* MMU / タイマ有効化後に呼び出し、xHCI コントローラと USB HID キーボードを初期化する */
void xhci_init(void);

/* 非ブロッキングで USB キーボードから 1 バイト取得する (無ければ -1) */
int xhci_kbd_try_getc(void);

/* 初期化済みの USB HID キーボードが 1 台以上あるか */
int xhci_kbd_present(void);

#endif

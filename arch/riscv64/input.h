/* input.h -- 入力の振り分けとポインタイベント
 * (doc/wm-design.md 段1)
 *
 * UART のバイト列にはキーボード文字とデバイスフレームが
 * 混ざる。0x80 以上のバイトは文字ではなくフレームの
 * 先行バイトで、0x80 = マウス (続く 3 バイトがボタン、
 * dx、dy)。input_try_getc はフレームを横取りして
 * ポインタイベントのキューへ入れ、文字だけを返す。
 * イベントは syscall 57 (input_event) で読む。
 */
#ifndef INPUT_H
#define INPUT_H

/* キーボード文字を 1 つ返す。無ければ -1。
 * 途中まで来たフレームは状態として持ち、続きが来たら
 * 完成させる (文字は返さない) */
int input_try_getc(void);

/* イベントを 1 つ取り出す。out = {種類、x、y、ボタン}。
 * 種類 1 = 移動、2 = ボタン。1 = 取り出した、0 = 空 */
int input_read_event(int out[4]);

#endif

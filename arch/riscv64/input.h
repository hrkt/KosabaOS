/* input.h -- 入力の振り分けとポインタイベント
 * (doc/wm-design.md 段1)
 *
 * UART のバイト列にはキーボード文字とデバイスフレームが
 * 混ざる。フレームの先行バイトは UTF-8 に現れない
 * 0xF5〜0xFF の帯で、0xFF = マウス (続く 3 バイトが
 * ボタン、dx、dy)、0xF5〜0xFE は将来用に予約。
 * それ以外 (ASCII と UTF-8 のバイト列) は文字。
 * input_try_getc はフレームを横取りしてポインタ
 * イベントのキューへ入れ、文字だけを返す。
 * イベントは syscall 57 (input_event) で読む。
 */
#ifndef INPUT_H
#define INPUT_H

/* キーボード文字を 1 つ返す。無ければ -1。
 * 途中まで来たフレームは状態として持ち、続きが来たら
 * 完成させる (文字は返さない) */
int input_try_getc(void);

/* 読んだ文字を 1 つだけ押し戻す (syscall 58)。次の
 * input_try_getc が最初にその文字を返す。埋まって
 * いれば -1。セーバーのような「起こすために読んだが
 * 自分の文字ではない」プログラムが、文字を本来の
 * 読み手へ返すための口 */
int input_ungetc(int c);

/* イベントを 1 つ取り出す。out = {種類、x、y、ボタン}。
 * 種類 1 = 移動、2 = ボタン。1 = 取り出した、0 = 空 */
int input_read_event(int out[4]);

#endif

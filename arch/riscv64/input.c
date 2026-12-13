/* input.c -- 入力の振り分けとポインタイベント
 * (doc/wm-design.md 段1、ヘッダは input.h)
 *
 * 振り分けは読み取りの入口 (uart_try_getc のラッパ) で
 * 行う。いまの OS の入力はポーリングで、文字を取りに
 * 来たついでにフレームも回収する形。前面プログラムが
 * getc で待っている間は待ちループが回し続けるので
 * フレームは溜まらない。誰も入力待ちでない間のフレームは
 * UART の FIFO に残り、溢れた分は落ちる (割り込み受けの
 * リング化は realtime-audio-design 段4 の本筋で扱う)。
 *
 * フレームの先行バイトは 0xFF (マウス)。かつては 0x80 で
 * 「ASCII の範囲外だから文字と衝突しない」つもりだったが、
 * UTF-8 の日本語は 0x80 以上のバイト列なので、入力した
 * 日本語がフレームとして食われて Nish に届かなかった
 * (2026-12-13、uux の日本語検索語で発覚)。UTF-8 は
 * 0xF5〜0xFF を決して含まない (先行バイトは最大 0xF4、
 * 継続バイトは 0x80〜0xBF) ので、先行バイトをその帯へ
 * 移せば文字と衝突しない。0xFF = マウス、0xF5〜0xFE は
 * 将来のデバイス用に予約する。キーボード経路の ESC
 * シーケンスや制御文字は 0x20 未満と 0x7F で、こちらとも
 * 衝突しない。
 */

#include <stdint.h>
#include "uart.h"
#include "gfx.h"     /* gfx_screen_w / gfx_screen_h */
#include "input.h"

#define FRAME_LEAD_MOUSE 0xFF
#define FRAME_LEAD_MIN 0xF5  /* ここから上はフレームの帯
                              * (UTF-8 に現れない範囲) */
#define FRAME_LEN 3        /* 先行バイトの後ろ (ボタン、dx、dy) */

#define EV_MOVE 1
#define EV_BUTTON 2
#define EV_QUEUE_SIZE 32

static int ptr_x = -1;     /* 初期化前は -1 (画面中央に置く) */
static int ptr_y;
static int ptr_buttons;

static int frame_have;     /* 集めたフレームバイト数 (0 = 待ち) */
static unsigned char frame_buf[FRAME_LEN];

static int ev_queue[EV_QUEUE_SIZE][4];
static int ev_head, ev_tail;
static int ev_dropped;     /* 満杯で落とした数 (帳簿) */

static void ev_push(int type, int x, int y, int buttons)
{
    int next = ev_head + 1;
    if (next >= EV_QUEUE_SIZE)
        next = 0;
    if (next == ev_tail) {
        ev_dropped++;
        return;
    }
    ev_queue[ev_head][0] = type;
    ev_queue[ev_head][1] = x;
    ev_queue[ev_head][2] = y;
    ev_queue[ev_head][3] = buttons;
    ev_head = next;
}

static void frame_complete(void)
{
    int buttons = frame_buf[0];
    int dx = (int)(signed char)frame_buf[1];
    int dy = (int)(signed char)frame_buf[2];
    int w = gfx_screen_w();
    int h = gfx_screen_h();

    if (ptr_x < 0) {
        ptr_x = w / 2;
        ptr_y = h / 2;
    }
    if (dx != 0 || dy != 0) {
        ptr_x += dx;
        ptr_y += dy;
        if (ptr_x < 0)
            ptr_x = 0;
        if (ptr_x >= w)
            ptr_x = w - 1;
        if (ptr_y < 0)
            ptr_y = 0;
        if (ptr_y >= h)
            ptr_y = h - 1;
        ev_push(EV_MOVE, ptr_x, ptr_y, buttons);
    }
    if (buttons != ptr_buttons) {
        ptr_buttons = buttons;
        ev_push(EV_BUTTON, ptr_x, ptr_y, buttons);
    }
}

/* 押し戻された文字 (1 つだけ)。-1 = 空 */
static int ungetc_slot = -1;

int input_ungetc(int c)
{
    if (ungetc_slot >= 0) {
        return -1;
    }
    ungetc_slot = c;
    return 0;
}

int input_try_getc(void)
{
    if (ungetc_slot >= 0) {
        int c = ungetc_slot;
        ungetc_slot = -1;
        return c;
    }
    for (;;) {
        int c = uart_try_getc();
        if (c < 0)
            return -1;
        if (frame_have > 0) {
            frame_buf[frame_have - 1] = (unsigned char)c;
            frame_have++;
            if (frame_have > FRAME_LEN) {
                frame_have = 0;
                frame_complete();
            }
            continue;
        }
        if (c == FRAME_LEAD_MOUSE) {
            frame_have = 1;
            continue;
        }
        if (c >= FRAME_LEAD_MIN) {
            /* 予約帯の未知のフレーム先行バイト。長さが
             * 分からないので、その 1 バイトだけ落として
             * 文字の流れに戻る (将来のデバイスで長さ表を
             * 持つ) */
            continue;
        }
        /* ここへ来るのは ASCII と UTF-8 のバイト列
         * (0x80〜0xF4)。文字としてそのまま返す */
        return c;
    }
}

int input_read_event(int out[4])
{
    int i;
    if (ev_tail == ev_head)
        return 0;
    for (i = 0; i < 4; i++)
        out[i] = ev_queue[ev_tail][i];
    ev_tail++;
    if (ev_tail >= EV_QUEUE_SIZE)
        ev_tail = 0;
    return 1;
}

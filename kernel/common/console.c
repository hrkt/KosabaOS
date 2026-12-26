/* console.c -- コンソール入出力・raw/cooked モード・セッション出力先
 *
 * 将来の VT 複数化を見据えて、シグナル層 (signal.c) や走者層
 * (uproc.c) から切り離して独立に持つ。
 */

#include <stdint.h>
#include "console.h"
#include "signal.h"
#include "syscall.h"
#include "fd.h"
#include "arch_trap.h"
#include "uaccess.h"
#include "uart.h"
#include "input.h"
#include "saver.h"
#include "proc.h"

/* 走者層との連携口 (uproc.c 分離後にヘッダ化) */
extern int uproc_cur_runner(void);
extern int uproc_cur_level(void);
extern void uproc_charge_runner(void);
extern void uproc_stop_current_for_console(struct arch_trap_frame *frame,
                                           int owner);
extern int uproc_yield_to_job(struct arch_trap_frame *frame);

int console_owner = 0;      /* コンソールの持ち主の走者番号 (0 = 前面) */
int console_raw = 0;        /* 1 = raw モード */
int console_raw_level = -1; /* raw にした段 (-1 = なし) */
int fg_getc_wait = 0;       /* 前面が SYS_GETC 待ち中か */

static uint64_t fg_getc_until = 0; /* getc タイムアウトの期限 (0 = 無限) */

/* セッションの putc の行き先 (VT 週末版 W1)。
 * 0 = UART、1 = LCD キュー、2 = 両方。既定 0。
 * カーネル自身の kputs は従来どおり UART 固定 */
static int session_out_mode = 0;

/* LCD 行きの putc を溜めるリング (vtcon が 55 で drain する)。
 * 作り手を止めないため、満杯なら捨てて数えるだけにする */
#define LCD_CON_RING_SIZE 4096
static char lcd_con_ring[LCD_CON_RING_SIZE];
static int lcd_con_head = 0;
static int lcd_con_tail = 0;
static uint64_t lcd_con_dropped = 0;

static void lcd_con_put(char c)
{
    int next = lcd_con_head + 1;
    if (next >= LCD_CON_RING_SIZE) {
        next = 0;
    }
    if (next == lcd_con_tail) {
        lcd_con_dropped++;  /* 満杯: 捨てる */
        return;
    }
    lcd_con_ring[lcd_con_head] = c;
    lcd_con_head = next;
}

void console_putc(char c)
{
    if (session_out_mode != 1) {
        uart_putc(c);
    }
    if (session_out_mode != 0) {
        lcd_con_put(c);
    }
}

void console_level_cleanup(int level)
{
    if (console_raw_level == level) {
        console_raw = 0;
        console_raw_level = -1;
    }
}

void console_cancel_fg_wait(void)
{
    fg_getc_wait = 0;
    fg_getc_until = 0;
}

void console_reset_session(void)
{
    console_owner = 0;
    console_raw = 0;
    console_raw_level = -1;
    fg_getc_wait = 0;
    fg_getc_until = 0;
}

int do_console_read(struct arch_trap_frame *frame, int is_read,
                    uint64_t iov_total)
{
    if (sig_take_pending_cur()) {
        arch_tf_set_ret(frame, (uint64_t)SIG_EINTR);
        return 0;
    }
    /* コンソール仲裁: 文字は持ち主にだけ配る */
    if (uproc_cur_runner() != console_owner) {
        uproc_stop_current_for_console(frame, console_owner);
        return 1;
    }
    uproc_charge_runner();  /* 待ちに入る前に走っていた分を精算 */
    fg_getc_wait = 1;
    if (!is_read && arch_tf_arg(frame, 1) != 0 && fg_getc_until == 0) {
        fg_getc_until = arch_time_raw() +
            arch_tf_arg(frame, 1) * (arch_time_freq() / 1000);
    }
    for (;;) {
        int c;
        if (signal_poll_input(frame)) {
            fg_getc_wait = 0;
            fg_getc_until = 0;
            return 1;
        }
        if (sig_take_pending_cur()) {
            fg_getc_wait = 0;
            fg_getc_until = 0;
            arch_tf_set_ret(frame, (uint64_t)SIG_EINTR);
            return 0;
        }
        c = input_try_getc();
        if (c >= 0) {
            uproc_charge_runner();
            fg_getc_wait = 0;
            fg_getc_until = 0;
            saver_note_activity();
            if (!is_read) {
                arch_tf_set_ret(frame, (uint64_t)(unsigned char)c);
            } else {
                unsigned char buf[256];
                uint64_t max = iov_total > 0 ? iov_total
                                             : arch_tf_arg(frame, 2);
                uint64_t n = 0;
                int copy_failed;
                buf[n++] = (unsigned char)c;
                while (n < max && n < sizeof(buf)) {
                    int c2 = input_try_getc();
                    if (c2 < 0) {
                        break;
                    }
                    buf[n++] = (unsigned char)c2;
                }
                if (iov_total > 0) {
                    struct iov_iter it;
                    iov_iter_init(&it, frame);
                    copy_failed = iov_scatter(&it, buf, n) != 0;
                } else {
                    copy_failed =
                        uaccess_copy_to_user(arch_tf_arg(frame, 1), buf, n) != 0;
                }
                if (copy_failed) {
                    arch_tf_set_ret(frame, (uint64_t)-1);
                } else {
                    arch_tf_set_ret(frame, n);
                }
            }
            return 0;
        }
        if (!is_read && fg_getc_until != 0 &&
            arch_time_raw() >= fg_getc_until) {
            uproc_charge_runner();
            fg_getc_wait = 0;
            fg_getc_until = 0;
            arch_tf_set_ret(frame, (uint64_t)-1);
            return 0;
        }
        if (uproc_yield_to_job(frame)) {
            return 1;
        }
        trap_poll_priority();
        sched_poll();
    }
}

void console_sys_mode(struct arch_trap_frame *frame)
{
    int v = (int)arch_tf_arg(frame, 0);
    if (v < 0) {
        arch_tf_set_ret(frame, (uint64_t)console_raw);
    } else if (v > 1 || uproc_cur_runner() != console_owner) {
        arch_tf_set_ret(frame, (uint64_t)-1);
    } else {
        console_raw = v;
        console_raw_level = v ? uproc_cur_level() : -1;
        arch_tf_set_ret(frame, (uint64_t)console_raw);
    }
}

void console_sys_set_out(struct arch_trap_frame *frame)
{
    int64_t v = (int64_t)arch_tf_arg(frame, 0);
    if (v < 0) {
        arch_tf_set_ret(frame, (uint64_t)session_out_mode);
    } else if (uproc_cur_runner() != 0) {
        arch_tf_set_ret(frame, (uint64_t)-1);
    } else if (v > 2) {
        arch_tf_set_ret(frame, (uint64_t)-1);
    } else {
        session_out_mode = (int)v;
        arch_tf_set_ret(frame, (uint64_t)session_out_mode);
    }
}

void console_sys_read(struct arch_trap_frame *frame)
{
    int max = (int)arch_tf_arg(frame, 1);
    int n = 0;
    char buf[256];
    if (max < 0 || max > 256) {
        arch_tf_set_ret(frame, (uint64_t)-1);
        return;
    }
    while (n < max && lcd_con_tail != lcd_con_head) {
        buf[n] = lcd_con_ring[lcd_con_tail];
        lcd_con_tail++;
        if (lcd_con_tail >= LCD_CON_RING_SIZE) {
            lcd_con_tail = 0;
        }
        n++;
    }
    if (n == 0) {
        arch_tf_set_ret(frame, 0);
    } else if (uaccess_copy_to_user(arch_tf_arg(frame, 0),
                            (const unsigned char *)buf, (uint64_t)n) != 0) {
        arch_tf_set_ret(frame, (uint64_t)-1);
    } else {
        arch_tf_set_ret(frame, (uint64_t)n);
    }
}

void console_sys_ungetc(struct arch_trap_frame *frame)
{
    if (uproc_cur_runner() != console_owner) {
        arch_tf_set_ret(frame, (uint64_t)-1);
    } else {
        arch_tf_set_ret(frame, (uint64_t)input_ungetc(
            (int)(arch_tf_arg(frame, 0) & 0xFF)));
    }
}

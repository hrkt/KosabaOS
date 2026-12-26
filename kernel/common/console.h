#ifndef KOSABAOS_CONSOLE_H
#define KOSABAOS_CONSOLE_H

#include <stdint.h>

struct arch_trap_frame;

/* console.h -- コンソール入出力・raw/cooked モード・セッション出力先
 *
 * 将来の VT 複数化を見据えて、シグナル層 (signal.c) から分離して
 * 独立ドメインとして持つ。
 */

extern int console_owner;     /* コンソールの持ち主の走者番号 (0 = 前面) */
extern int console_raw;       /* 1 = raw モード、0 = cooked モード */
extern int console_raw_level; /* raw にした段 (-1 = なし) */
extern int fg_getc_wait;      /* 前面がコンソール入力待ち中か */

/* セッション出力 (UART / LCD キュー / 両方) へ 1 文字送る */
void console_putc(char c);

/* 段の終了時後始末: その段が raw モードにしていたら cooked へ戻す */
void console_level_cleanup(int level);

/* セッション終了時のリセット (jobs_kill_all から呼ぶ) */
void console_reset_session(void);

/* 前面のコンソール入力待ち状態・タイムアウト期限を消す (シグナル終了時) */
void console_cancel_fg_wait(void);

/* コンソール入力読み (getc / read / readv の共通経路)。
 * 戻り値: 1 = 走者を切り替えた、0 = 完了 (戻り値設定済み) */
int do_console_read(struct arch_trap_frame *frame, int is_read,
                    uint64_t iov_total);

/* コンソール関連 syscall (29, 54, 55, 58) の本体 */
void console_sys_mode(struct arch_trap_frame *frame);
void console_sys_set_out(struct arch_trap_frame *frame);
void console_sys_read(struct arch_trap_frame *frame);
void console_sys_ungetc(struct arch_trap_frame *frame);

#endif

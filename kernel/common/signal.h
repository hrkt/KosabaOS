#ifndef KOSABAOS_SIGNAL_H
#define KOSABAOS_SIGNAL_H

#include <stdint.h>

struct arch_trap_frame;

/* signal.h -- シグナル動作・保留・マスク・配送 (doc/signal-design.md)
 *
 * SIGINT (2) / SIGKILL (9) / SIGTERM (15) を vm の段ごとに管理する。
 * 将来のプロセス表 (uproc.c) と並ぶ共通ドメインとして配置する。
 */

#define SIG_INT 2
#define SIG_KILL 9
#define SIG_TERM 15
#define SIG_ACT_DFL 0
#define SIG_ACT_IGN 1
#define SIG_ACT_CATCH 2
#define SIG_EINTR (-4)  /* 待ちの打ち切り戻り値 (EINTR 相当) */

/* 段ごとの後始末と継承 */
void sig_level_cleanup(int level, int runner);
void sig_inherit(int dst_level, int src_level);

/* 現在の走者に捕捉済みの保留シグナルがあれば消して 1 を返す */
int sig_take_pending_cur(void);

/* 現在の走者にマスクされていない保留シグナルがあるか (消さない) */
int sig_has_pending_cur(void);

/* 入力を回収し、cooked モードで Ctrl-C が来ていれば持ち主へ SIGINT。
 * 戻り値: 1 = 走者切り替え済み、0 = 続行可 */
int signal_poll_input(struct arch_trap_frame *frame);

/* 走者へシグナルを送る。戻り値: 1 = 走者切り替え済み、0 = そのまま */
int send_signal(struct arch_trap_frame *frame, int runner, int sig);

/* ジョブ / PID 宛てのシグナル送信 (syscall 23 / 84) */
void do_job_kill(struct arch_trap_frame *frame);
int do_kill_pid(struct arch_trap_frame *frame);

/* シグナル関連 syscall (28, 85) の本体 */
void signal_sys_disposition(struct arch_trap_frame *frame);
int signal_sys_mask(struct arch_trap_frame *frame);

#endif

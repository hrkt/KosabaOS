#ifndef KOSABAOS_UPROC_H
#define KOSABAOS_UPROC_H

#include <stdint.h>

struct arch_trap_frame;

/* uproc.h -- ユーザープロセス・exec 多段・ジョブ・PID 層 (将来のプロセス表の土台)
 *
 * カーネルタスクのスケジューラ (proc.c) とは別に、ユーザー空間の
 * 実行単位 (前面の exec の積み重ね + バックグラウンドジョブ) と
 * PID・CPU 時間・待ち状態 (sleep / pipe / flock / job_wait) を管理する。
 * 将来の fork / プロセス表 (doc/fork-design.md) はここを母体に育てる。
 */

/* --- 現在の走者・段・PID 照会 ---------------------------------------- */
int uproc_cur_runner(void);
int uproc_cur_level(void);
int uproc_level_of_runner(int runner);
int uproc_cur_pid(void);
int uproc_cur_ppid(void);
int uproc_is_level_stuck(int level);
int uproc_find_pid(int pid, int *is_ancestor_out);

/* --- CPU 精算・タスク一覧 -------------------------------------------- */
void uproc_charge_runner(void);
int uproc_tasks_append_runners(char *buf, int pos, int max);

/* --- 待ちブロックと起床・譲り (fd / console / signal / bridge 用) ---- */
int uproc_pipe_wait_block(struct arch_trap_frame *frame, int idx, int is_write);
int uproc_lock_wait_block(struct arch_trap_frame *frame, int ent_index);
void pipe_wake(int idx, int for_write);
void lock_wake_entity(int ent_index);
void uproc_stop_current_for_console(struct arch_trap_frame *frame, int owner);
int uproc_yield_to_job(struct arch_trap_frame *frame);
int uproc_yield_to_any(struct arch_trap_frame *frame);

/* --- シグナル連携 (signal.c から呼ぶプロセス表操作) ------------------- */
void uproc_wake_job_for_signal(int runner);
int uproc_kill_runner_default(struct arch_trap_frame *frame,
                              int runner, uint64_t status);
int uproc_job_is_free(int jobno);
int uproc_job_is_done(int jobno);
void uproc_reap_done_job(int jobno);
void uproc_force_kill_job_from_fg(int jobno);

/* --- syscall 本体 (exec / job / exit / sleep_ms) ---------------------- */
int uproc_do_exec(struct arch_trap_frame *frame, int argv_form);
void uproc_do_job_run(struct arch_trap_frame *frame, int argv_form);
void uproc_do_job_list(struct arch_trap_frame *frame);
int uproc_do_job_wait(struct arch_trap_frame *frame);
int uproc_sys_exit(struct arch_trap_frame *frame);
int uproc_sys_sleep_ms(struct arch_trap_frame *frame);

/* --- arch トラップハンドラからのコールバック -------------------------- */

/* ユーザーモードからのタイマ割り込み (100ms 刻み): Ctrl-C 判定と
 * ジョブのラウンドロビンを行う */
void uproc_on_timer_tick(struct arch_trap_frame *frame);

/* ユーザーモードの回復不能フォルト (保護違反など): ジョブならその
 * ジョブだけ終了、exec の子なら親へ -2 で戻し、根ならセッション終了。
 * is_from_user_mode: 本当にユーザー特権から来たか (ジョブ分離判定用) */
void uproc_on_user_fault(struct arch_trap_frame *frame, int is_from_user_mode);

#endif

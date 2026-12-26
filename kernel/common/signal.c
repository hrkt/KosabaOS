/* signal.c -- シグナル動作・保留・マスク・配送 (doc/signal-design.md)
 *
 * SIGINT (2) / SIGKILL (9) / SIGTERM (15) を vm の段ごとに管理する。
 * プロセス/ジョブの実体操作は uproc 側の口へ委譲し、ここはシグナルの
 * 状態と規則 (無視・捕捉・マスク・Ctrl-C 検出) に専念する。
 */

#include <stdint.h>
#include "signal.h"
#include "console.h"
#include "audio.h"
#include "arch_trap.h"
#include "vm.h"
#include "input.h"
#include "saver.h"

/* 走者層・ホストブリッジとの連携口 (uproc.c / syscall.c 分離後にヘッダ化) */
extern int uproc_cur_runner(void);
extern int uproc_cur_level(void);
extern int uproc_level_of_runner(int runner);
extern void uproc_wake_job_for_signal(int runner);
extern int uproc_kill_runner_default(struct arch_trap_frame *frame,
                                     int runner, uint64_t status);
extern int uproc_job_is_free(int jobno);
extern int uproc_job_is_done(int jobno);
extern void uproc_reap_done_job(int jobno);
extern void uproc_force_kill_job_from_fg(int jobno);
extern int uproc_find_pid(int pid, int *is_ancestor_out);
extern void bridge_reset_owner(int runner);

static int sig_disp[VM_LEVELS][2];     /* [段][0=INT, 1=TERM] */
static int sig_pending[VM_LEVELS];     /* ビット 0=INT、1=TERM */
static int sig_mask[VM_LEVELS];        /* ビット 0=INT、1=TERM */

static int sig_index(int sig)
{
    return sig == SIG_INT ? 0 : sig == SIG_TERM ? 1 : -1;
}

#define SIG_MASK_BIT(sig) (1ULL << (sig))

static int sig_mask_from_user(uint64_t bits)
{
    int m = 0;
    if (bits & SIG_MASK_BIT(SIG_INT)) {
        m |= 1 << 0;
    }
    if (bits & SIG_MASK_BIT(SIG_TERM)) {
        m |= 1 << 1;
    }
    return m;
}

static uint64_t sig_mask_to_user(int m)
{
    uint64_t bits = 0;
    if (m & (1 << 0)) {
        bits |= SIG_MASK_BIT(SIG_INT);
    }
    if (m & (1 << 1)) {
        bits |= SIG_MASK_BIT(SIG_TERM);
    }
    return bits;
}

void sig_level_cleanup(int level, int runner)
{
    sig_disp[level][0] = SIG_ACT_DFL;
    sig_disp[level][1] = SIG_ACT_DFL;
    sig_pending[level] = 0;
    sig_mask[level] = 0;
    console_level_cleanup(level);
    audio_force_close_level(level);
    bridge_reset_owner(runner);
}

void sig_inherit(int dst_level, int src_level)
{
    int i;
    for (i = 0; i < 2; i++) {
        sig_disp[dst_level][i] =
            sig_disp[src_level][i] == SIG_ACT_IGN
                ? SIG_ACT_IGN : SIG_ACT_DFL;
    }
    sig_pending[dst_level] = 0;
    sig_mask[dst_level] = sig_mask[src_level];
}

int sig_take_pending_cur(void)
{
    int level = uproc_cur_level();
    int ready = sig_pending[level] & ~sig_mask[level];
    if (ready != 0) {
        sig_pending[level] &= ~ready;
        return 1;
    }
    return 0;
}

int sig_has_pending_cur(void)
{
    int level = uproc_cur_level();
    return (sig_pending[level] & ~sig_mask[level]) != 0;
}

int send_signal(struct arch_trap_frame *frame, int runner, int sig)
{
    int level = uproc_level_of_runner(runner);
    int idx = sig_index(sig);
    uint64_t status = (uint64_t)(-(100 + sig));

    if (sig != SIG_KILL && idx >= 0) {
        int disp = sig_disp[level][idx];
        if (disp == SIG_ACT_IGN) {
            return 0;
        }
        if (sig_mask[level] & (1 << idx)) {
            sig_pending[level] |= (1 << idx);
            return 0;
        }
        if (disp == SIG_ACT_CATCH) {
            sig_pending[level] |= (1 << idx);
            if (runner != 0) {
                uproc_wake_job_for_signal(runner);
            }
            return 0;
        }
    }
    return uproc_kill_runner_default(frame, runner, status);
}

int signal_poll_input(struct arch_trap_frame *frame)
{
    int target, level;
    input_poll();
    if (console_raw || !input_queue_has(0x03)) {
        return 0;
    }
    target = console_owner;
    level = uproc_level_of_runner(target);
    input_queue_flush();
    if (sig_disp[level][0] == SIG_ACT_IGN) {
        return 0;
    }
    console_putc('^');
    console_putc('C');
    console_putc('\n');
    saver_note_activity();
    return send_signal(frame, target, SIG_INT);
}

static int kill_job(struct arch_trap_frame *frame, int num, int sig)
{
    if (uproc_job_is_free(num)) {
        arch_tf_set_ret(frame, (uint64_t)-1);
        return 0;
    }
    if (uproc_job_is_done(num)) {
        if (sig != SIG_KILL) {
            arch_tf_set_ret(frame, (uint64_t)-1);
            return 0;
        }
        uproc_reap_done_job(num);
        arch_tf_set_ret(frame, 0);
        return 0;
    }
    if (sig != SIG_KILL) {
        if (!send_signal(frame, num, sig)) {
            arch_tf_set_ret(frame, 0);
            return 0;
        }
        return 1;
    }
    if (uproc_cur_runner() != 0) {
        return uproc_kill_runner_default(frame, num, (uint64_t)-109);
    }
    uproc_force_kill_job_from_fg(num);
    arch_tf_set_ret(frame, 0);
    return 0;
}

void do_job_kill(struct arch_trap_frame *frame)
{
    uint64_t num = arch_tf_arg(frame, 0);
    uint64_t sig = arch_tf_arg(frame, 1);

    if (sig == 0) {
        sig = SIG_KILL;
    }
    if (num < 1 || num > JOB_MAX ||
        (sig != SIG_INT && sig != SIG_KILL && sig != SIG_TERM)) {
        arch_tf_set_ret(frame, (uint64_t)-1);
        return;
    }
    kill_job(frame, (int)num, (int)sig);
}

int do_kill_pid(struct arch_trap_frame *frame)
{
    int pid = (int)arch_tf_arg(frame, 0);
    int sig = (int)arch_tf_arg(frame, 1);
    int is_ancestor = 0;
    int runner;

    if (pid <= 0 ||
        (sig != 0 && sig != SIG_INT && sig != SIG_KILL &&
         sig != SIG_TERM)) {
        arch_tf_set_ret(frame, (uint64_t)-1);
        return 0;
    }
    runner = uproc_find_pid(pid, &is_ancestor);
    if (runner < 0) {
        arch_tf_set_ret(frame, (uint64_t)-1);
        return 0;
    }
    if (sig == 0) {
        arch_tf_set_ret(frame, 0);
        return 0;
    }
    if (runner > 0) {
        return kill_job(frame, runner, sig);
    }
    if (is_ancestor) {
        arch_tf_set_ret(frame, (uint64_t)-1);
        return 0;
    }
    if (!send_signal(frame, 0, sig)) {
        arch_tf_set_ret(frame, 0);
        return 0;
    }
    return 1;
}

void signal_sys_disposition(struct arch_trap_frame *frame)
{
    int sig = (int)arch_tf_arg(frame, 0);
    int act = (int)arch_tf_arg(frame, 1);
    int idx = sig_index(sig);
    int level = uproc_cur_level();
    if (sig == SIG_KILL) {
        arch_tf_set_ret(frame, act == -1 ? SIG_ACT_DFL : (uint64_t)-1);
    } else if (idx < 0) {
        arch_tf_set_ret(frame, (uint64_t)-1);
    } else if (act == -1) {
        arch_tf_set_ret(frame, (uint64_t)sig_disp[level][idx]);
    } else if (act == 3) {
        if (sig_mask[level] & (1 << idx)) {
            arch_tf_set_ret(frame, 0);
        } else {
            arch_tf_set_ret(frame, (sig_pending[level] & (1 << idx)) ? 1 : 0);
            sig_pending[level] &= ~(1 << idx);
        }
    } else if (act >= 0 && act <= 2) {
        arch_tf_set_ret(frame, (uint64_t)sig_disp[level][idx]);
        sig_disp[level][idx] = act;
        if (act == SIG_ACT_IGN) {
            sig_pending[level] &= ~(1 << idx);
        } else if (act != SIG_ACT_CATCH &&
                   !(sig_mask[level] & (1 << idx))) {
            sig_pending[level] &= ~(1 << idx);
        }
    } else {
        arch_tf_set_ret(frame, (uint64_t)-1);
    }
}

int signal_sys_mask(struct arch_trap_frame *frame)
{
    int how = (int)arch_tf_arg(frame, 0);
    int level = uproc_cur_level();
    int old = sig_mask[level];
    int want = sig_mask_from_user(arch_tf_arg(frame, 1));
    int now, deliver, i;
    if (how == -1) {
        arch_tf_set_ret(frame, sig_mask_to_user(old));
        return 0;
    }
    if (how == 0) {
        now = old | want;
    } else if (how == 1) {
        now = old & ~want;
    } else if (how == 2) {
        now = want;
    } else {
        arch_tf_set_ret(frame, (uint64_t)-1);
        return 0;
    }
    sig_mask[level] = now;
    arch_tf_set_ret(frame, sig_mask_to_user(old));
    deliver = sig_pending[level] & old & ~now;
    for (i = 0; i < 2; i++) {
        int sig;
        if (!(deliver & (1 << i))) {
            continue;
        }
        sig_pending[level] &= ~(1 << i);
        if (sig_disp[level][i] == SIG_ACT_IGN) {
            continue;
        }
        if (sig_disp[level][i] == SIG_ACT_CATCH) {
            sig_pending[level] |= (1 << i);
            continue;
        }
        sig = i == 0 ? SIG_INT : SIG_TERM;
        if (send_signal(frame, uproc_cur_runner(), sig)) {
            return 1;
        }
    }
    return 0;
}

#ifndef KOSABAOS_ARCH_TRAP_H
#define KOSABAOS_ARCH_TRAP_H

#include <stdint.h>

/* arch_trap.h -- トラップフレーム・ユーザー文脈・時刻のアーキ境界 (arm64)
 *
 * ARMv8-A (AArch64) 向けの実装。
 * 共通コード (kernel/common/) はこのヘッダのアクセサだけを通して
 * ユーザーレジスタや文脈を操作する (doc/porting.md)。
 */

/* trap.S がスタック上に退避したレジスタ一式 (34 × 8 = 272 バイト、16B 整列)。
 * 共通コードからは不透明型として扱い、メンバへ直接触らないこと */
struct arch_trap_frame {
    uint64_t x[31];    /* x0..x30 (x30 = lr) */
    uint64_t sp_el0;   /* ユーザースタックポインタ */
    uint64_t elr_el1;  /* 例外復帰先 PC */
    uint64_t spsr_el1; /* 保存された PSTATE */
};

/* 走者・exec 親の退避文脈 */
struct arch_user_ctx {
    uint64_t x[31];
    uint64_t sp_el0;
    uint64_t elr_el1;
    uint64_t spsr_el1;
};

/* --- トラップフレームのアクセサ (syscall 引数・戻り値・PC) ------------ */

/* 呼び出されたシステムコール番号を読む (arm64: x8) */
uint64_t arch_tf_syscall_num(const struct arch_trap_frame *tf);

/* システムコールの第 idx 引数 (0〜4) を読む (arm64: x0〜x4) */
uint64_t arch_tf_arg(const struct arch_trap_frame *tf, int idx);

/* システムコールの戻り値を書き込む (arm64: x0) */
void arch_tf_set_ret(struct arch_trap_frame *tf, uint64_t val);

/* システムコール命令の次へ再開 PC を進める。
 * AArch64 の SVC は例外進入時点で ELR_EL1 が既に svc #0 の次命令を
 * 指しているため、ここは no-op */
void arch_tf_advance_syscall(struct arch_trap_frame *tf);

/* 現在のトラップフレームを新しいユーザープログラムの入口状態に初期化する */
void arch_tf_setup_entry(struct arch_trap_frame *tf, uint64_t entry,
                         uint64_t sp, uint64_t argc,
                         uint64_t argv, uint64_t envp);

/* --- ユーザー文脈 (arch_user_ctx) の退避・復元・初期化 ---------------- */

/* 割り込みで中断した現在位置をそのまま退避する (ラウンドロビン用) */
void arch_user_ctx_save(struct arch_user_ctx *dst,
                        const struct arch_trap_frame *tf);

/* ブロック待ち中のシステムコールを再実行する位置で退避する。
 * AArch64 では ELR_EL1 が svc #0 の次を指すため、elr_el1 - 4 を保存する */
void arch_user_ctx_save_syscall_retry(struct arch_user_ctx *dst,
                                      const struct arch_trap_frame *tf);

/* システムコールの次の命令から再開する位置で退避する (exec 親退避用)。
 * AArch64 では ELR_EL1 が既に次命令なのでそのまま保存する */
void arch_user_ctx_save_syscall_next(struct arch_user_ctx *dst,
                                     const struct arch_trap_frame *tf);

/* 割り込み・syscall 待ちのどちらの途中からでも続行できる位置で退避する */
void arch_user_ctx_save_preempt(struct arch_user_ctx *dst,
                                const struct arch_trap_frame *tf);

/* 退避したユーザー文脈を現在のトラップフレームへ復元する */
void arch_user_ctx_restore(struct arch_trap_frame *tf,
                           const struct arch_user_ctx *src);

/* 退避済み文脈の戻り値を設定する */
void arch_user_ctx_set_ret(struct arch_user_ctx *ctx, uint64_t val);

/* syscall 再実行位置で退避していた文脈 (job_wait 待ちの前面等) に対し、
 * 戻り値を書き込んで svc #0 の次命令へ進める (elr_el1 += 4) */
void arch_user_ctx_finish_syscall(struct arch_user_ctx *ctx, uint64_t ret);

/* 新規ジョブ起動用に退避文脈を入口状態 (argc/argv/envp, entry, sp) で初期化する */
void arch_user_ctx_init_entry(struct arch_user_ctx *ctx, uint64_t entry,
                              uint64_t sp, uint64_t argc,
                              uint64_t argv, uint64_t envp);

/* 根のユーザープログラム (exec_depth == 0) を終了し、user_launch の
 * 呼び出し元 (カーネル文脈) へ復帰する。
 *
 * 約束:
 *   - この関数は呼び出し元へ戻らない (noreturn)。
 *   - カーネルスタックと割り込み状態をカーネル側へ戻す責務も arch 側が担う。
 *   - 呼び出し側は事前に fd・ページ台帳・ジョブ・シグナル等の後始末を
 *     済ませておくこと。 */
void arch_user_exit_jump(void);

/* --- 時刻・タイマ・性能カウンタ --------------------------------------- */

/* 単調増加する生の時刻カウンタ (CNTPCT_EL0) を返す */
uint64_t arch_time_raw(void);

/* arch_time_raw() の 1 秒あたりの刻み数 (CNTFRQ_EL0, Hz) を返す */
uint64_t arch_time_freq(void);

/* ハードウェア性能カウンタを読む (kind: 0 = サイクル数、1 = 命令数)。
 * 未対応または不正な kind は (uint64_t)-1 */
uint64_t arch_perf_read(uint64_t kind);

/* 次のタイマ割り込みを指定時刻 (arch_time_raw 基準) で張り直す */
void arch_timer_rearm(uint64_t deadline);

/* 現在の 100ms 本刻みの次回予定時刻 (arch_time_raw 基準) を返す */
uint64_t arch_timer_next_deadline(void);

/* --- ELF ローダ・カーネルタスク切り替え用のアーキ定数・境界 ----------- */

/* 受け入れる ELF e_machine 値 (EM_AARCH64 = 183 = 0xB7) */
#define ARCH_ELF_MACHINE 0xB7

/* カーネルタスクの実行文脈 (switch.S と並びを一致させること) */
struct context {
    uint64_t lr;    /* x30 */
    uint64_t sp;    /* SP_EL1 */
    uint64_t x19, x20, x21, x22, x23, x24, x25, x26, x27, x28, fp;
};

static inline void arch_context_init(struct context *ctx,
                                     uint64_t entry, uint64_t sp)
{
    ctx->lr = entry;
    ctx->sp = sp;
    ctx->fp = 0;
}

/* ユーザーコード書き込み後の命令キャッシュ同期 (D-cache PoU 清掃 + I-cache 無効化) */
void arch_icache_sync_all(void);

/* カーネル通常文脈のときだけ IRQ を許可する (proc.c の yield 用) */
void arch_irq_enable_if_kernel(void);

#endif

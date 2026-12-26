#ifndef KOSABAOS_ARCH_TRAP_H
#define KOSABAOS_ARCH_TRAP_H

#include <stdint.h>

/* arch_trap.h -- トラップフレーム・ユーザー文脈・時刻のアーキ境界 (riscv64)
 *
 * kernel/common/ の共通コードは、このヘッダが提供する不透明型と
 * 薄いアクセサだけを通してユーザーレジスタや文脈を操作する。
 * CSR 名・例外番号・レジスタ配列の添字・特権モードの語彙は
 * arch/<arch>/ の内側に閉じ込め、共通コードへ漏らさない
 * (doc/porting.md の 5 つの番どころ)。
 */

/* trap.S がスタック上に退避したレジスタ一式。
 * 共通コードからは不透明型としてポインタ経由でのみ扱い、
 * メンバへ直接触らないこと */
struct arch_trap_frame {
    uint64_t regs[32];
};

/* 走者・exec 親の退避文脈。構造体サイズを共通コード側で配列
 * 確保できるよう型定義はここに置くが、中身は不透明として
 * arch_user_ctx_* API 経由でのみ操作すること */
struct arch_user_ctx {
    uint64_t regs[32];
    uint64_t sepc;
    uint64_t sp;
};

/* --- トラップフレームのアクセサ (syscall 引数・戻り値・PC) ------------ */

/* 呼び出されたシステムコール番号を読む (riscv64: a7) */
uint64_t arch_tf_syscall_num(const struct arch_trap_frame *tf);

/* システムコールの第 idx 引数 (0〜4) を読む (riscv64: a0〜a4) */
uint64_t arch_tf_arg(const struct arch_trap_frame *tf, int idx);

/* システムコールの戻り値を書き込む (riscv64: a0) */
void arch_tf_set_ret(struct arch_trap_frame *tf, uint64_t val);

/* システムコール命令の次へ再開 PC を進める。
 * riscv64 では sepc += 4 (ecall は自身を指すため)。
 * arm64 では ELR_EL1 が既に svc の次を指すため何もしない */
void arch_tf_advance_syscall(struct arch_trap_frame *tf);

/* 現在のトラップフレームを新しいユーザープログラムの入口状態に
 * 初期化する (exec 用): 汎用レジスタを 0 クリアし、入口 ABI
 * (argc / argv / envp)・PC・ユーザー sp・FPU 初期状態を整える */
void arch_tf_setup_entry(struct arch_trap_frame *tf, uint64_t entry,
                         uint64_t sp, uint64_t argc,
                         uint64_t argv, uint64_t envp);

/* --- ユーザー文脈 (arch_user_ctx) の退避・復元・初期化 ---------------- */

/* 割り込みで中断した現在位置をそのまま退避する (ラウンドロビン用) */
void arch_user_ctx_save(struct arch_user_ctx *dst,
                        const struct arch_trap_frame *tf);

/* ブロック待ち中のシステムコールを再実行する位置で退避する
 * (getc / sleep_ms / pipe / flock / job_wait / host_bridge 用)。
 * riscv64: sepc そのまま、arm64: ELR_EL1 - 4 */
void arch_user_ctx_save_syscall_retry(struct arch_user_ctx *dst,
                                      const struct arch_trap_frame *tf);

/* システムコールの次の命令から再開する位置で退避する (exec 親退避用)。
 * riscv64: sepc + 4、arm64: ELR_EL1 そのまま */
void arch_user_ctx_save_syscall_next(struct arch_user_ctx *dst,
                                     const struct arch_trap_frame *tf);

/* 割り込み・syscall 待ちのどちらの途中からでも、再開時に現在の処理を
 * そのまま続行できる位置で退避する (他走者の終了/シグナル割り込み用) */
void arch_user_ctx_save_preempt(struct arch_user_ctx *dst,
                                const struct arch_trap_frame *tf);

/* 退避したユーザー文脈を現在のトラップフレームと CPU 状態へ復元する */
void arch_user_ctx_restore(struct arch_trap_frame *tf,
                           const struct arch_user_ctx *src);

/* 退避済み文脈の戻り値を設定する (resume_parent 等) */
void arch_user_ctx_set_ret(struct arch_user_ctx *ctx, uint64_t val);

/* syscall 再実行位置で退避していた文脈 (job_wait 待ちの前面等) に対し、
 * 戻り値を書き込んで syscall 命令の次へ進める */
void arch_user_ctx_finish_syscall(struct arch_user_ctx *ctx, uint64_t ret);

/* 新規ジョブ起動用に退避文脈を入口状態 (argc/argv/envp, entry, sp) で
 * 初期化する */
void arch_user_ctx_init_entry(struct arch_user_ctx *ctx, uint64_t entry,
                              uint64_t sp, uint64_t argc,
                              uint64_t argv, uint64_t envp);

/* 根のユーザープログラム (exec_depth == 0) を終了し、user_launch の
 * 呼び出し元 (カーネル文脈) へ復帰する。
 *
 * 約束:
 *   - この関数は呼び出し元へ戻らない (noreturn)。
 *   - トラップ入口をユーザー用からカーネル用へ戻す責務も arch 側が担う。
 *   - 呼び出し側は事前に fd・ページ台帳・ジョブ・シグナル等の後始末を
 *     済ませておくこと。 */
void arch_user_exit_jump(void);

/* --- 時刻・タイマ・性能カウンタ --------------------------------------- */

/* 単調増加する生の時刻カウンタ (arch_time_freq() 単位) を返す */
uint64_t arch_time_raw(void);

/* arch_time_raw() の 1 秒あたりの刻み数 (Hz) を返す */
uint64_t arch_time_freq(void);

/* ハードウェア性能カウンタを読む (kind: 0 = サイクル数、1 = 命令数)。
 * 未対応または不正な kind は (uint64_t)-1 */
uint64_t arch_perf_read(uint64_t kind);

/* 次のタイマ割り込みを指定時刻 (arch_time_raw 基準) で張り直す
 * (BOARD_FEATURE_AUDIO の高速フィード刻み用) */
void arch_timer_rearm(uint64_t deadline);

/* 現在の 100ms 本刻みの次回予定時刻 (arch_time_raw 基準) を返す */
uint64_t arch_timer_next_deadline(void);

/* --- ELF ローダ・カーネルタスク切り替え用のアーキ定数・境界 ----------- */

/* 受け入れる ELF e_machine 値 (EM_RISCV = 0xF3) */
#define ARCH_ELF_MACHINE 0xF3

/* カーネルタスクの実行文脈 (switch.S と並びを一致させること) */
struct context {
    uint64_t ra;
    uint64_t sp;
    uint64_t s0, s1, s2, s3, s4, s5, s6, s7, s8, s9, s10, s11;
};

/* カーネルタスク開始用の文脈初期化 (entry へ着地し sp で動く) */
static inline void arch_context_init(struct context *ctx,
                                     uint64_t entry, uint64_t sp)
{
    ctx->ra = entry;
    ctx->sp = sp;
}

/* ユーザーコード書き込み後の命令キャッシュ同期 (ELF ローダ末尾) */
void arch_icache_sync_all(void);

/* カーネル通常文脈のときだけ割り込みを許可する (proc.c の yield 用)。
 * ユーザートラップ中 (stvec == trap_entry_user) は許可しない */
void arch_irq_enable_if_kernel(void);

#endif

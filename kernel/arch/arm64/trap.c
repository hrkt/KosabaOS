/* trap.c -- 例外・割り込み処理 (GICv3 + ARM Generic Timer, arm64)
 *
 * 仕様の根拠:
 *   - ARMv8-A Architecture Reference Manual (D1.10 例外, D11 Generic Timer, D7 PMU)
 *   - ARM GICv3/v4 Architecture Specification (Distributor / Redistributor / ICC)
 */

#include <stdint.h>
#include "trap.h"
#include "arch_trap.h"
#include "board.h"
#include "klog.h"
#include "proc.h"
#include "vm.h"
#include "fd.h"
#include "uproc.h"
#include "syscall.h"
#include "gfx.h"
#include "audio.h"
#include "traplog.h"
#include "panic.h"

/* --- GICv3 レジスタ定義 (Distributor / Redistributor) ---------------- */
extern uint64_t boot_gicd_base;
extern uint64_t boot_gicr_base;

#define GICR_STRIDE     0x20000ULL

static uint64_t gicv3_find_gicr(uint64_t gicr_base)
{
    uint64_t mpidr, aff;
    uint64_t cur = gicr_base;
    int i;

    __asm__ volatile("mrs %0, mpidr_el1" : "=r"(mpidr));
    /* Affinity: Aff3[39:32] | Aff2[23:16] | Aff1[15:8] | Aff0[7:0] */
    aff = ((mpidr & 0x00FFFFFFULL) | ((mpidr >> 8) & 0xFF000000ULL));

    for (i = 0; i < 64; i++) {
        uint64_t typer = *(volatile uint64_t *)(uintptr_t)(cur + 0x0008ULL);
        uint64_t r_aff = (typer >> 32) & 0xFFFFFFFFULL;
        if (r_aff == aff) {
            return cur;
        }
        if (typer & (1ULL << 4)) { /* GICR_TYPER.Last */
            break;
        }
        cur += GICR_STRIDE;
    }
    return gicr_base;
}

static inline uint64_t r_cntpct(void)
{
    uint64_t x;
    __asm__ volatile("isb; mrs %0, cntpct_el0" : "=r"(x));
    return x;
}

static inline uint64_t r_cntfrq(void)
{
    uint64_t x;
    __asm__ volatile("mrs %0, cntfrq_el0" : "=r"(x));
    return x;
}

static inline void w_cntp_cval(uint64_t v)
{
    __asm__ volatile("msr cntp_cval_el0, %0; isb" : : "r"(v));
}

static inline void w_cntp_ctl(uint64_t v)
{
    __asm__ volatile("msr cntp_ctl_el0, %0; isb" : : "r"(v));
}

static inline uint64_t r_esr_el1(void)
{
    uint64_t x;
    __asm__ volatile("mrs %0, esr_el1" : "=r"(x));
    return x;
}

static inline uint64_t r_far_el1(void)
{
    uint64_t x;
    __asm__ volatile("mrs %0, far_el1" : "=r"(x));
    return x;
}

static inline uint32_t gic_read_iar1(void)
{
    uint64_t x;
    __asm__ volatile("mrs %0, S3_0_C12_C12_0" : "=r"(x));
    return (uint32_t)x;
}

static inline void gic_write_eoir1(uint32_t intid)
{
    __asm__ volatile("msr S3_0_C12_C12_1, %0; isb" : : "r"((uint64_t)intid));
}

static uint64_t gicr_cpu_base;

static void gic_wait_rwp(uint64_t ctlr_addr, uint32_t rwp_mask)
{
    uint32_t spin;
    for (spin = 0; spin < 1000000U; spin++) {
        if ((*(volatile uint32_t *)(uintptr_t)ctlr_addr & rwp_mask) == 0U) {
            return;
        }
    }
}

static void gicv3_init(void)
{
    uint64_t gicd = boot_gicd_base != 0ULL ? boot_gicd_base : BOARD_GICD_BASE;
    uint64_t gicr_root = boot_gicr_base != 0ULL ? boot_gicr_base : BOARD_GICR_BASE;
    uint64_t gicr = gicv3_find_gicr(gicr_root);
    uint64_t sgi = gicr + 0x10000ULL;
    uint64_t sre;

    gicr_cpu_base = gicr;

    /* CPU 側システムレジスタインターフェースを有効化 (ICC_SRE_EL1.SRE = 1) */
    __asm__ volatile("mrs %0, S3_0_C12_C12_5" : "=r"(sre));
    sre |= 1ULL;
    __asm__ volatile("msr S3_0_C12_C12_5, %0; isb" : : "r"(sre));

    /* Distributor: 一旦 Group 1 NS 配信を止め、全 SPI (INTID 32..1019) の
     * Enable / Pending / Active をクリアしてから再有効化する (ARM GICv3 §12.9)。
     * ファームウェア (Depthcharge 等) が残したレベルトリガ SPI による無限割り込み嵐を防ぐ */
    *(volatile uint32_t *)(uintptr_t)(gicd + 0x0000ULL) = (1U << 4); /* ARE_NS, EnableGrp1NS=0 */
    gic_wait_rwp(gicd + 0x0000ULL, (1U << 31));
    {
        uint32_t typer = *(volatile uint32_t *)(uintptr_t)(gicd + 0x0004ULL);
        uint32_t max_it = ((typer & 0x1FU) + 1U) * 32U;
        uint32_t n;
        if (max_it > 1020U) {
            max_it = 1020U;
        }
        for (n = 1U; n * 32U < max_it; n++) {
            *(volatile uint32_t *)(uintptr_t)(gicd + 0x0180ULL + (uint64_t)n * 4ULL) = 0xFFFFFFFFU;
            *(volatile uint32_t *)(uintptr_t)(gicd + 0x0280ULL + (uint64_t)n * 4ULL) = 0xFFFFFFFFU;
            *(volatile uint32_t *)(uintptr_t)(gicd + 0x0380ULL + (uint64_t)n * 4ULL) = 0xFFFFFFFFU;
        }
    }
    gic_wait_rwp(gicd + 0x0000ULL, (1U << 31));

    /* Distributor: ARE_NS (bit4) | EnableGrp1NS (bit1) */
    *(volatile uint32_t *)(uintptr_t)(gicd + 0x0000ULL) = (1U << 4) | (1U << 1);
    gic_wait_rwp(gicd + 0x0000ULL, (1U << 31));

    /* Redistributor を起床させる (ProcessorSleep = 0 → ChildrenAsleep == 0 待ち) */
    *(volatile uint32_t *)(uintptr_t)(gicr + 0x0014ULL) &= ~(1U << 1);
    gic_wait_rwp(gicr + 0x0014ULL, (1U << 2));

    /* 全 SGI/PPI (INTID 0..31) の Enable / Pending / Active をクリアしてから
     * Non-secure Physical Timer PPI (INTID 30) のみ有効化 */
    *(volatile uint32_t *)(uintptr_t)(sgi + 0x0180ULL) = 0xFFFFFFFFU;
    *(volatile uint32_t *)(uintptr_t)(sgi + 0x0280ULL) = 0xFFFFFFFFU;
    *(volatile uint32_t *)(uintptr_t)(sgi + 0x0380ULL) = 0xFFFFFFFFU;
    gic_wait_rwp(gicr + 0x0000ULL, (1U << 3));
    *(volatile uint32_t *)(uintptr_t)(sgi + 0x0080ULL) |= (1U << BOARD_TIMER_IRQ);
    ((volatile uint8_t *)(uintptr_t)(sgi + 0x0400ULL))[BOARD_TIMER_IRQ] = 0x80;
    *(volatile uint32_t *)(uintptr_t)(sgi + 0x0100ULL) = (1U << BOARD_TIMER_IRQ);
    gic_wait_rwp(gicr + 0x0000ULL, (1U << 3));

    /* CPU インタフェース: 優先度マスク 0xFF、Group 1 割り込み有効 */
    __asm__ volatile("msr S3_0_C4_C6_0, %0" : : "r"(0xFFULL)); /* ICC_PMR_EL1 */
    __asm__ volatile("msr S3_0_C12_C12_3, %0" : : "r"(0ULL));  /* ICC_BPR1_EL1 */
    __asm__ volatile("msr S3_0_C12_C12_7, %0; isb" : : "r"(1ULL)); /* ICC_IGRPEN1_EL1 */
}

static int pmu_present;
static int pmu_has_instret;

static void pmu_init(void)
{
    /* ID_AA64DFR0_EL1.PMUVer (bits[11:8]): 0 または 0xF は PMU 未実装 */
    uint64_t dfr0, pmuver, pmcr, ceid0, i0, i1;
    volatile int k;

    __asm__ volatile("mrs %0, id_aa64dfr0_el1" : "=r"(dfr0));
    pmuver = (dfr0 >> 8) & 0xFULL;
    if (pmuver == 0ULL || pmuver == 0xFULL) {
        pmu_present = 0;
        pmu_has_instret = 0;
        return;
    }
    pmu_present = 1;

    /* PMU: サイクルカウンタ (PMCCNTR_EL0) と命令数カウンタ 0 (INST_RETIRED = 0x08) を起動 */

    __asm__ volatile("mrs %0, pmcr_el0" : "=r"(pmcr));
    pmcr |= (1ULL << 0) | (1ULL << 1) | (1ULL << 2); /* E | P | C */
    __asm__ volatile("msr pmcr_el0, %0" : : "r"(pmcr));
    __asm__ volatile("msr pmevtyper0_el0, %0" : : "r"(0x08ULL));
    __asm__ volatile("msr pmcntenset_el0, %0; isb" : : "r"((1ULL << 31) | 1ULL));

    /* INST_RETIRED (0x08) が実際に進むかを短く確認する。
     * 実機 Cortex-A53/A73 では pmevcntr0_el0 が進むが、QEMU TCG では
     * イベントカウンタが未実装で 0 のままになるため、その場合は
     * PMCCNTR_EL0 へフォールバックする */
    __asm__ volatile("mrs %0, pmceid0_el0" : "=r"(ceid0));
    if (((pmcr >> 11) & 0x1F) > 0 && (ceid0 & (1ULL << 8))) {
        __asm__ volatile("isb; mrs %0, pmevcntr0_el0" : "=r"(i0));
        for (k = 0; k < 64; k++) {
        }
        __asm__ volatile("isb; mrs %0, pmevcntr0_el0" : "=r"(i1));
        pmu_has_instret = (i1 > i0) ? 1 : 0;
    } else {
        pmu_has_instret = 0;
    }
}

static uint64_t timer_freq;
static uint64_t timer_interval;
static uint64_t next_deadline;
static uint64_t ticks;
static int tick_divider;

/* ユーザートラップ中・syscall 実行中の状態 (arch 内部管理) */
static int in_user_trap;
static int in_user_syscall;

uint64_t trap_tick_count(void)
{
    return ticks;
}

uint64_t trap_uptime_ms(void)
{
    return r_cntpct() * 1000 / timer_freq;
}

uint64_t arch_time_raw(void)
{
    return r_cntpct();
}

uint64_t arch_time_freq(void)
{
    return timer_freq;
}

uint64_t arch_perf_read(uint64_t kind)
{
    uint64_t v;
    if (kind == 0) {
        if (!pmu_present) {
            return r_cntpct();
        }
        __asm__ volatile("mrs %0, pmccntr_el0" : "=r"(v));
        return v;
    }
    if (kind == 1) {
        if (!pmu_present) {
            return r_cntpct();
        }
        if (pmu_has_instret) {
            __asm__ volatile("mrs %0, pmevcntr0_el0" : "=r"(v));
        } else {
            __asm__ volatile("mrs %0, pmccntr_el0" : "=r"(v));
        }
        return v;
    }
    return (uint64_t)-1;
}

void arch_timer_rearm(uint64_t deadline)
{
    w_cntp_cval(deadline);
}

uint64_t arch_timer_next_deadline(void)
{
    return next_deadline;
}

/* --- arch_trap.h の arm64 実装 -------------------------------------- */

extern void user_exit_jump(void);

uint64_t arch_tf_syscall_num(const struct arch_trap_frame *tf)
{
    return tf->x[8];
}

uint64_t arch_tf_arg(const struct arch_trap_frame *tf, int idx)
{
    return tf->x[idx];
}

void arch_tf_set_ret(struct arch_trap_frame *tf, uint64_t val)
{
    tf->x[0] = val;
}

void arch_tf_advance_syscall(struct arch_trap_frame *tf)
{
    /* AArch64 の SVC 例外は進入時点で ELR_EL1 が既に svc #0 の次命令 */
    (void)tf;
}

void arch_tf_setup_entry(struct arch_trap_frame *tf, uint64_t entry,
                         uint64_t sp, uint64_t argc,
                         uint64_t argv, uint64_t envp)
{
    int i;
    for (i = 0; i < 31; i++) {
        tf->x[i] = 0;
    }
    tf->x[0] = argc;
    tf->x[1] = argv;
    tf->x[2] = envp;
    tf->sp_el0 = sp;
    tf->elr_el1 = entry;
    tf->spsr_el1 = 0;  /* EL0t, DAIF=0 (IRQ 許可) */
    __asm__ volatile("msr fpcr, xzr; msr fpsr, xzr" ::: "memory");
}

void arch_user_ctx_save(struct arch_user_ctx *dst,
                        const struct arch_trap_frame *tf)
{
    int i;
    for (i = 0; i < 31; i++) {
        dst->x[i] = tf->x[i];
    }
    dst->sp_el0 = tf->sp_el0;
    dst->elr_el1 = tf->elr_el1;
    dst->spsr_el1 = tf->spsr_el1;
}

void arch_user_ctx_save_syscall_retry(struct arch_user_ctx *dst,
                                      const struct arch_trap_frame *tf)
{
    arch_user_ctx_save(dst, tf);
    /* ELR_EL1 は svc #0 の次を指しているので、4 バイト戻して再実行位置にする */
    dst->elr_el1 -= 4;
}

void arch_user_ctx_save_syscall_next(struct arch_user_ctx *dst,
                                     const struct arch_trap_frame *tf)
{
    /* ELR_EL1 は既に svc #0 の次命令なのでそのまま保存 */
    arch_user_ctx_save(dst, tf);
}

void arch_user_ctx_save_preempt(struct arch_user_ctx *dst,
                                const struct arch_trap_frame *tf)
{
    if (in_user_syscall) {
        arch_user_ctx_save_syscall_retry(dst, tf);
    } else {
        arch_user_ctx_save(dst, tf);
    }
}

void arch_user_ctx_restore(struct arch_trap_frame *tf,
                           const struct arch_user_ctx *src)
{
    int i;
    for (i = 0; i < 31; i++) {
        tf->x[i] = src->x[i];
    }
    tf->sp_el0 = src->sp_el0;
    tf->elr_el1 = src->elr_el1;
    tf->spsr_el1 = src->spsr_el1;
}

void arch_user_ctx_set_ret(struct arch_user_ctx *ctx, uint64_t val)
{
    ctx->x[0] = val;
}

void arch_user_ctx_finish_syscall(struct arch_user_ctx *ctx, uint64_t ret)
{
    ctx->x[0] = ret;
    /* save_syscall_retry で 4 バイト戻していた PC を svc #0 の次へ進める */
    ctx->elr_el1 += 4;
}

void arch_user_ctx_init_entry(struct arch_user_ctx *ctx, uint64_t entry,
                              uint64_t sp, uint64_t argc,
                              uint64_t argv, uint64_t envp)
{
    int i;
    for (i = 0; i < 31; i++) {
        ctx->x[i] = 0;
    }
    ctx->x[0] = argc;
    ctx->x[1] = argv;
    ctx->x[2] = envp;
    ctx->sp_el0 = sp;
    ctx->elr_el1 = entry;
    ctx->spsr_el1 = 0;  /* EL0t, DAIF=0 */
}

void arch_user_exit_jump(void)
{
    in_user_trap = 0;
    in_user_syscall = 0;
    user_exit_jump();
}

void arch_icache_sync_all(void)
{
    /* 書いた命令を D-cache から PoU へ押し出し、I-cache を無効化する */
    __asm__ volatile(
        "dsb ish\n"
        "ic iallu\n"
        "dsb ish\n"
        "isb\n"
        ::: "memory");
}

void arch_irq_enable_if_kernel(void)
{
    if (!in_user_trap) {
        __asm__ volatile("msr daifclr, #2" ::: "memory");
    }
}

void trap_init(void)
{
    extern char vectors[];

    timer_freq = r_cntfrq();
    if (timer_freq == 0) {
        timer_freq = BOARD_TIMER_HZ;
    }
    timer_interval = timer_freq / 10;  /* 100ms 刻み */

    __asm__ volatile("msr vbar_el1, %0; isb" : : "r"((uint64_t)vectors));

    pmu_init();
    gicv3_init();

    fd_table_init();
    gfx_init();

    next_deadline = r_cntpct() + timer_interval;
    w_cntp_cval(next_deadline);
    w_cntp_ctl(1);  /* ENABLE = 1, IMASK = 0 */

    /* IRQ をアンマスク */
    __asm__ volatile("msr daifclr, #2" ::: "memory");
}

/* --- 例外ハンドラ (trap.S から呼ばれる) ------------------------------- */

void trap_irq_handler(struct arch_trap_frame *frame, int from_user)
{
    uint32_t intid = gic_read_iar1();
    int prev_utrap = in_user_trap;

    if (from_user) {
        in_user_trap = 1;
    }

    if (intid >= 1020) {
        /* spurious IRQ */
        in_user_trap = prev_utrap;
        return;
    }

    if (intid == BOARD_TIMER_IRQ) {
        next_deadline += timer_interval;
        if (next_deadline <= r_cntpct()) {
            next_deadline = r_cntpct() + timer_interval;
        }
        w_cntp_cval(next_deadline);
        gic_write_eoir1(intid);

        if (++tick_divider >= 10) {
            tick_divider = 0;
            ticks++;
        }
        if (sched_active) {
            int due = sched_wake_due();
            if (preempt_enabled || due) {
                /* AArch64 では elr_el1/spsr_el1 は trap.S がスタック上の
                 * frame に退避済みなので、コンテキスト切替しても破壊されない */
                schedule();
            }
        }
        if (from_user) {
            uproc_on_timer_tick(frame);
        }
        in_user_trap = prev_utrap;
        return;
    }

    if (intid >= 32U && intid < 1020U) {
        uint64_t gicd = boot_gicd_base != 0ULL ? boot_gicd_base : BOARD_GICD_BASE;
        *(volatile uint32_t *)(uintptr_t)(gicd + 0x0180ULL + (uint64_t)(intid / 32U) * 4ULL) =
            (1U << (intid & 31U));
    } else if (intid >= 16U && intid < 32U && gicr_cpu_base != 0ULL) {
        *(volatile uint32_t *)(uintptr_t)(gicr_cpu_base + 0x10180ULL) = (1U << intid);
    }
    gic_write_eoir1(intid);
    kputs("trap: unexpected irq ");
    kput_dec(intid);
    kputc('\n');
    in_user_trap = prev_utrap;
}

void trap_sync_handler(struct arch_trap_frame *frame, int from_user)
{
    uint64_t esr = r_esr_el1();
    uint64_t ec = (esr >> 26) & 0x3F;
    uint64_t far = r_far_el1();
    int prev_utrap = in_user_trap;

    if (from_user) {
        in_user_trap = 1;
    }

    board_drain_trap_log();

    /* EL0 からの SVC (EC = 0x15) = システムコール */
    if (from_user && ec == 0x15) {
        in_user_syscall = 1;
        syscall_dispatch(frame);
        in_user_syscall = 0;
        in_user_trap = prev_utrap;
        return;
    }

    /* EL0 からの Data Abort (EC = 0x24): スタック未割り当てなら伸長 */
    if (from_user && ec == 0x24 && vm_stack_grow(far)) {
        in_user_trap = prev_utrap;
        return;
    }

    if (from_user) {
        kputs("trap: user program fault esr=");
        kput_hex(esr);
        kputs(" elr=");
        kput_hex(frame->elr_el1);
        kputs(" far=");
        kput_hex(far);
        kputc('\n');
        uproc_on_user_fault(frame, 1);
        in_user_trap = prev_utrap;
        return;
    }

    /* カーネル自身の例外: 原因を表示して停止 */
    if (ec == 0x25 || ec == 0x21) {
        kputs("trap: page fault (ec=");
        kput_dec(ec);
        kputs(") ");
    }
    kputs("trap: exception esr=");
    kput_hex(esr);
    kputs(" elr=");
    kput_hex(frame->elr_el1);
    kputs(" far=");
    kput_hex(far);
    kputc('\n');
    board_panic_display(esr, frame->elr_el1, far);
    for (;;) {
        __asm__ volatile("wfi");
    }
}

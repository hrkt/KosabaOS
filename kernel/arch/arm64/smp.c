/* smp.c -- Arm64 SMP 境界 (単コア初期実装) */

#include "smp.h"
#include "klog.h"

volatile uint64_t smp_heartbeat;
volatile uint64_t smp_hart1_alive;
volatile uint64_t smp_hart1_fault;

void smp_start(void)
{
    kputs("smp: single-core (arm64)\n");
}

void smp_evict_cache(void)
{
    __asm__ volatile("dmb ish" ::: "memory");
}

uint64_t board_hart1_mark_read(void)
{
    return 0;
}

int arch_audio_worker_start(arch_audio_step_fn step_fn)
{
    (void)step_fn;
    return 0;  /* 単コア駆動へフォールバック */
}

void arch_audio_worker_stop(void)
{
}

int arch_audio_worker_faulted(void)
{
    return 0;
}

void arch_audio_worker_sync(void)
{
    __asm__ volatile("dmb ish" ::: "memory");
}

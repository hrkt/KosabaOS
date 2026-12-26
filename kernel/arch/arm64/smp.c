/* smp.c -- Arm64 セカンダリコア (hart1) の起動とハートビート */

#include "smp.h"
#include "board.h"
#include "klog.h"
#include "proc.h"
#include "arch_trap.h"

struct hart_state hart1_state;

volatile uint64_t smp_heartbeat;
volatile uint64_t smp_hart1_alive;
volatile uint64_t smp_hart1_fault;

static volatile uint64_t audio_feed_request;
static volatile uint64_t audio_feed_acked;
static uint64_t audio_feed_gen;
static arch_audio_step_fn audio_step_cb;

static int hart1_audio_poll(void)
{
    uint64_t req = audio_feed_request;
    if (req == 0) {
        if (audio_feed_acked != 0) {
            audio_feed_acked = 0;
        }
        return 0;
    }
    if (audio_feed_acked != req) {
        audio_feed_acked = req;
    }
    if (audio_step_cb != 0) {
        audio_step_cb();
    }
    return 1;
}

int arch_audio_worker_start(arch_audio_step_fn step_fn)
{
    smp_evict_cache();
    if (!smp_hart1_alive || smp_hart1_fault != 0 || step_fn == 0) {
        return 0;
    }
    audio_step_cb = step_fn;
    audio_feed_gen++;
    if (audio_feed_gen == 0) {
        audio_feed_gen = 1;
    }
    audio_feed_request = audio_feed_gen;
    smp_evict_cache();
    return 1;
}

void arch_audio_worker_stop(void)
{
    uint64_t t0 = arch_time_raw();
    audio_feed_request = 0;
    smp_evict_cache();
    while (audio_feed_acked != 0 && smp_hart1_fault == 0) {
        if (arch_time_raw() - t0 > arch_time_freq() / 10) {
            kputs("audio: hart1 feeder stop timeout\n");
            break;
        }
        sched_poll();
        smp_evict_cache();
    }
    smp_evict_cache();
}

int arch_audio_worker_faulted(void)
{
    return smp_hart1_fault != 0;
}

void arch_audio_worker_sync(void)
{
    smp_evict_cache();
}

void smp_evict_cache(void)
{
    __asm__ volatile("dmb ish" ::: "memory");
}

void smp_start(void)
{
    int rc = board_start_hart1();
    if (rc == 0) {
        kputs("smp: hart1 start requested\n");
    } else {
        kputs("smp: hart1 not started (");
        if (rc < 0) {
            kputc('-');
            kput_dec((uint64_t)(-(int64_t)rc));
        } else {
            kput_dec((uint64_t)rc);
        }
        kputs(")\n");
    }
}

void hart1_main(uint64_t hartid)
{
    hart1_state.hartid = hartid;
    board_hart1_mark(0xC3);
    smp_hart1_alive = 1;
    smp_evict_cache();
    for (;;) {
        smp_evict_cache();
        if (hart1_audio_poll()) {
            smp_heartbeat++;
            continue;
        }
        {
            int i;
            for (i = 0; i < 1024; i++) {
                smp_heartbeat++;
            }
        }
    }
}

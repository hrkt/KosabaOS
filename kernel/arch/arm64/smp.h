#ifndef SMP_H
#define SMP_H

#include <stdint.h>

/* smp.h -- Arm64 SMP 境界 (セカンダリコア起動・ハートビート・オーディオ供給係) */

struct hart_state {
    uint64_t hartid;
    uint64_t reserved[3];
};

extern struct hart_state hart1_state;
extern volatile uint64_t smp_heartbeat;
extern volatile uint64_t smp_hart1_alive;
extern volatile uint64_t smp_hart1_fault;

void smp_start(void);
void smp_evict_cache(void);
void hart1_main(uint64_t hartid);

int      board_start_hart1(void);
void     board_hart1_mark(uint64_t mark);
uint64_t board_hart1_mark_read(void);

typedef void (*arch_audio_step_fn)(void);
int  arch_audio_worker_start(arch_audio_step_fn step_fn);
void arch_audio_worker_stop(void);
int  arch_audio_worker_faulted(void);
void arch_audio_worker_sync(void);

#endif

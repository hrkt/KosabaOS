#ifndef SMP_H
#define SMP_H

#include <stdint.h>

/* smp.h -- Arm64 SMP 境界 (当面は単コア起動、PSCI 副コア起動は後段で追加) */

extern volatile uint64_t smp_heartbeat;
extern volatile uint64_t smp_hart1_alive;
extern volatile uint64_t smp_hart1_fault;

void smp_start(void);
void smp_evict_cache(void);
uint64_t board_hart1_mark_read(void);

typedef void (*arch_audio_step_fn)(void);
int  arch_audio_worker_start(arch_audio_step_fn step_fn);
void arch_audio_worker_stop(void);
int  arch_audio_worker_faulted(void);
void arch_audio_worker_sync(void);

#endif

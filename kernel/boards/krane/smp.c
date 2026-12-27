/* kernel/boards/krane/smp.c -- MT8183 PSCI CPU_ON (TF-A EL3 向け SMC) */

#include <stdint.h>
#include "board.h"
#include "smp.h"

#define PSCI_CPU_ON_64 0xC4000003ULL

extern unsigned char hart1_entry[];
extern int boot_psci_use_smc;

static int64_t psci_cpu_on(uint64_t target_cpu, uint64_t entry_addr,
                           uint64_t context_id)
{
    register uint64_t x0 __asm__("x0") = PSCI_CPU_ON_64;
    register uint64_t x1 __asm__("x1") = target_cpu;
    register uint64_t x2 __asm__("x2") = entry_addr;
    register uint64_t x3 __asm__("x3") = context_id;

    if (boot_psci_use_smc) {
        __asm__ volatile("smc #0"
                         : "+r"(x0)
                         : "r"(x1), "r"(x2), "r"(x3)
                         : "memory");
    } else {
        __asm__ volatile("hvc #0"
                         : "+r"(x0)
                         : "r"(x1), "r"(x2), "r"(x3)
                         : "memory");
    }
    return (int64_t)x0;
}

int board_start_hart1(void)
{
    /* MT8183 クラスタ 0 の 2 番目コア (Cortex-A53 #1、MPIDR Aff1=0, Aff0=1) */
    return (int)psci_cpu_on(1ULL, (uint64_t)hart1_entry, 1ULL);
}

void board_hart1_mark(uint64_t mark)
{
    (void)mark;
}

uint64_t board_hart1_mark_read(void)
{
    return 0;
}

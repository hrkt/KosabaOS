#ifndef KOSABAOS_TRAP_H
#define KOSABAOS_TRAP_H

#include <stdint.h>

/* トラップ (例外・割り込み) の初期化。実装は arch/arm64/trap.c、
 * 入口のアセンブラは arch/arm64/trap.S。 */

void trap_init(void);
uint64_t trap_tick_count(void);
uint64_t trap_uptime_ms(void);

#define TRAP_SAVER_JOBS_PRESENT  1
#define TRAP_SAVER_FG_SHELL_WAIT 2
int trap_saver_env(void);

void trap_fg_root_name(const char *name);
void trap_fg_root_env(uint64_t envp_va, int count, int total);

#endif

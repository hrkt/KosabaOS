#ifndef KOSABAOS_VM_H
#define KOSABAOS_VM_H

#include <stdint.h>
#include "board.h"

#define EXEC_MAX_DEPTH 16

#define JOB_MAX 4
#define JOB_LEVEL_BASE (EXEC_MAX_DEPTH + 1)
#define VM_LEVELS (EXEC_MAX_DEPTH + 1 + JOB_MAX)

void vm_init(void);
void vm_init_secondary(void);
void vm_fault_demo(void);

#define USER_CODE_VA       0x40000000UL
#define USER_DATA_VA       0x40200000UL
#define USER_STACK_TOP_VA  BOARD_STACK_TOP_VA
#define USER_STACK_VA      (USER_STACK_TOP_VA - BOARD_STACK_SIZE)
#define USER_MMAP_VA       BOARD_MMAP_VA
#define USER_MMAP_SIZE     BOARD_MMAP_SIZE

#define USER_CODE_PAGES    (BOARD_CODE_SIZE / 4096)
#define USER_DATA_PAGES    (BOARD_DATA_SIZE / 4096)
#define USER_STACK_PAGES   (BOARD_STACK_SIZE / 4096)
#define USER_MMAP_PAGES    (BOARD_MMAP_SIZE / 4096)

#define MMAP_MAX_PER_LEVEL 16
#define MMAP_FLAG_SHARED   1ULL

struct user_pages {
    uint64_t code[USER_CODE_PAGES];
    uint64_t data[USER_DATA_PAGES];
    uint64_t stack[USER_STACK_PAGES];
};

struct user_pages *vm_pages(int level);
void vm_pages_release(int level);
void vm_apply_pages(int level);

uint64_t vm_pages_va_to_pa(const struct user_pages *up, uint64_t va);
int vm_stack_prepare(struct user_pages *up, uint64_t nbytes);
int vm_stack_grow(uint64_t va);

uint64_t vm_mmap(uint64_t len, uint64_t flags);
int vm_munmap(uint64_t addr, uint64_t len);

void vm_map_device(uint64_t pa);
void vm_map_ram(uint64_t pa, uint64_t size);
void vm_map_fb(uint64_t pa, uint64_t size);
uint64_t user_va_to_pa(uint64_t va);

uint64_t user_stack_setup_argv_env(struct user_pages *up, int argc,
                                   const char *const *tokens,
                                   int envc,
                                   const char *const *env_tokens,
                                   uint64_t *argv_va,
                                   uint64_t *envp_va);

#endif

/* vm.c -- ARMv8-A 4KB グラニュール 3 段 (39 ビット VA) ページング (arm64)
 *
 * ARMv8-A VMSAv8-64 仕様 (D5.3):
 *   TCR_EL1.T0SZ = 25 (39 ビット VA: 0x0000_0000_0000 〜 0x007F_FFFF_FFFF)
 *   TG0 = 4KB グラニュール。3 段構成 (L1: 1GB、L2: 2MB、L3: 4KB):
 *     [ L1 (9) | L2 (9) | L3 (9) | offset (12) ]
 *
 * 配置 (QEMU arm64 virt / 実機 MT8183 共通):
 *   - L1[0] (0x00000000 〜 0x3FFFFFFF、1GB):
 *       Device-nGnRnE 1GB ブロック、EL1 RW、PXN | UXN (PL011 / GICv3 / RTC / VirtIO)
 *   - L1[1] (0x40000000 〜 0x7FFFFFFF、1GB) → l2_ram_table[512]:
 *       L2[0..11]   (0x40000000 〜 0x417FFFFF、24MB):
 *         ユーザー領域 (コード / データ / スタック / mmap) 用 L3 (4KB) テーブル
 *         コードは EL0 R+X (AP=11, PXN=1, UXN=0)、データ等は EL0 R+W (AP=01, PXN=1, UXN=1)
 *       L2[16..127] (0x42000000 〜 0x4FFFFFFF、224MB):
 *         カーネル本体 + ページプールの恒等マップ (Normal WB、EL1 RW、UXN=1)
 *       L2[256]     (0x60000000): 未マップ (vm_fault_demo 用)
 */

#include <stdint.h>
#include "vm.h"
#include "mem.h"
#include "page.h"
#include "uart.h"
#include "klog.h"

/* ディスクリプタ種別 (ARMv8-A D5.3.1) */
#define DESC_VALID      (1ULL << 0)
#define DESC_TABLE      (3ULL << 0)   /* L1/L2 テーブルポインタ */
#define DESC_BLOCK      (1ULL << 0)   /* L1 (1GB) / L2 (2MB) ブロック */
#define DESC_PAGE       (3ULL << 0)   /* L3 (4KB) ページ */

/* 下位属性 */
#define ATTR_NORMAL     (0ULL << 2)   /* MAIR_EL1 AttrIdx 0 = Normal WB */
#define ATTR_DEVICE     (1ULL << 2)   /* MAIR_EL1 AttrIdx 1 = Device-nGnRnE */
#define ATTR_NC         (2ULL << 2)   /* MAIR_EL1 AttrIdx 2 = Normal Non-Cacheable */
#define AP_EL1_RW       (0ULL << 6)   /* EL1 RW, EL0 不可 */
#define AP_ALL_RW       (1ULL << 6)   /* EL1/EL0 RW */
#define AP_EL1_RO       (2ULL << 6)   /* EL1 RO, EL0 不可 */
#define AP_ALL_RO       (3ULL << 6)   /* EL1/EL0 RO */
#define SH_NONE         (0ULL << 8)
#define SH_IS           (3ULL << 8)   /* Inner Shareable */
#define PTE_AF          (1ULL << 10)  /* Access Flag */

/* 上位属性 */
#define PTE_PXN         (1ULL << 53)  /* Privileged Execute-Never */
#define PTE_UXN         (1ULL << 54)  /* Unprivileged Execute-Never */

#define USER_CODE_FLAGS (DESC_PAGE | ATTR_NORMAL | AP_ALL_RO | SH_IS | PTE_AF | PTE_PXN)
#define USER_DATA_FLAGS (DESC_PAGE | ATTR_NORMAL | AP_ALL_RW | SH_IS | PTE_AF | PTE_PXN | PTE_UXN)
#define KERN_RAM_BLOCK  (DESC_BLOCK | ATTR_NORMAL | AP_EL1_RW | SH_IS | PTE_AF | PTE_UXN)
#define KERN_FB_BLOCK   (DESC_BLOCK | ATTR_NC | AP_EL1_RW | SH_IS | PTE_AF | PTE_PXN | PTE_UXN)
#define KERN_DEV_BLOCK  (DESC_BLOCK | ATTR_DEVICE | AP_EL1_RW | SH_NONE | PTE_AF | PTE_PXN | PTE_UXN)

static uint64_t l1_table[512] __attribute__((aligned(4096)));
static uint64_t l2_ram_table[512] __attribute__((aligned(4096)));
static uint64_t l2_fb_table[512] __attribute__((aligned(4096)));
static uint64_t l2_fb_l1_idx;

#define PT_POOL_TABLES BOARD_PT_POOL_TABLES
static uint64_t pt_pool[PT_POOL_TABLES][512] __attribute__((aligned(4096)));
static int pt_pool_used = 0;

static uint64_t *pt_new_table(void)
{
    uint64_t *t;
    if (pt_pool_used >= PT_POOL_TABLES) {
        return 0;
    }
    t = pt_pool[pt_pool_used++];
    memset(t, 0, 512 * sizeof(uint64_t));
    return t;
}

static void tlb_flush_all(void)
{
    __asm__ volatile(
        "dsb ishst\n"
        "tlbi vmalle1\n"
        "dsb ish\n"
        "isb\n"
        ::: "memory");
}

static struct user_pages levels[VM_LEVELS];
static int cur_level = 0;

struct mmap_entry {
    uint64_t va;
    uint64_t pa;
    uint64_t npages;
};
static struct mmap_entry mmap_tables[VM_LEVELS][MMAP_MAX_PER_LEVEL];

static uint64_t mmap_va_to_pa(int level, uint64_t va)
{
    int i;
    for (i = 0; i < MMAP_MAX_PER_LEVEL; i++) {
        const struct mmap_entry *e = &mmap_tables[level][i];
        if (e->va != 0 && va >= e->va &&
            va < e->va + e->npages * 4096) {
            return e->pa + (va - e->va);
        }
    }
    return 0;
}

static void set_user_pte(uint64_t va, uint64_t pa, uint64_t flags)
{
    uint64_t l2_idx = (va >> 21) & 0x1FF;
    uint64_t l3_idx = (va >> 12) & 0x1FF;
    uint64_t l2_ent = l2_ram_table[l2_idx];
    uint64_t *l3;

    /* ブロックエントリ (カーネル RAM やデバイス領域) は触らない */
    if ((l2_ent & 3ULL) == DESC_BLOCK) {
        return;
    }
    if ((l2_ent & 3ULL) == DESC_TABLE) {
        l3 = (uint64_t *)(l2_ent & 0x0000FFFFFFFFF000ULL);
    } else {
        l3 = pt_new_table();
        if (l3 == 0) {
            return;
        }
        l2_ram_table[l2_idx] = ((uint64_t)l3 & 0x0000FFFFFFFFF000ULL) | DESC_TABLE;
    }
    l3[l3_idx] = pa != 0 ? ((pa & 0x0000FFFFFFFFF000ULL) | flags) : 0;
}

struct user_pages *vm_pages(int level)
{
    return &levels[level];
}

void vm_pages_release(int level)
{
    struct user_pages *up = &levels[level];
    uint64_t i;

    for (i = 0; i < USER_CODE_PAGES; i++) {
        if (up->code[i] != 0) {
            page_free(up->code[i]);
            up->code[i] = 0;
        }
    }
    for (i = 0; i < USER_DATA_PAGES; i++) {
        if (up->data[i] != 0) {
            page_free(up->data[i]);
            up->data[i] = 0;
        }
    }
    for (i = 0; i < USER_STACK_PAGES; i++) {
        if (up->stack[i] != 0) {
            page_free(up->stack[i]);
            up->stack[i] = 0;
        }
    }
    for (i = 0; i < MMAP_MAX_PER_LEVEL; i++) {
        struct mmap_entry *e = &mmap_tables[level][i];
        if (e->va != 0) {
            page_free_run(e->pa, e->npages);
            e->va = 0;
            e->pa = 0;
            e->npages = 0;
        }
    }
}

void vm_apply_pages(int level)
{
    struct user_pages *up = &levels[level];
    uint64_t i;

    cur_level = level;
    for (i = 0; i < USER_CODE_PAGES; i++) {
        set_user_pte(USER_CODE_VA + i * 4096, up->code[i], USER_CODE_FLAGS);
    }
    for (i = 0; i < USER_DATA_PAGES; i++) {
        set_user_pte(USER_DATA_VA + i * 4096, up->data[i], USER_DATA_FLAGS);
    }
    for (i = 0; i < USER_STACK_PAGES; i++) {
        set_user_pte(USER_STACK_VA + i * 4096, up->stack[i], USER_DATA_FLAGS);
    }
    for (i = 0; i < USER_MMAP_PAGES; i++) {
        set_user_pte(USER_MMAP_VA + i * 4096, 0, USER_DATA_FLAGS);
    }
    for (i = 0; i < MMAP_MAX_PER_LEVEL; i++) {
        const struct mmap_entry *e = &mmap_tables[level][i];
        uint64_t j;
        if (e->va == 0) {
            continue;
        }
        for (j = 0; j < e->npages; j++) {
            set_user_pte(e->va + j * 4096, e->pa + j * 4096, USER_DATA_FLAGS);
        }
    }
    tlb_flush_all();
}

uint64_t vm_pages_va_to_pa(const struct user_pages *up, uint64_t va)
{
    uint64_t pa;

    if (va >= USER_CODE_VA && va < USER_CODE_VA + BOARD_CODE_SIZE) {
        pa = up->code[(va - USER_CODE_VA) / 4096];
        return pa != 0 ? pa + (va & 4095) : 0;
    }
    if (va >= USER_DATA_VA && va < USER_DATA_VA + BOARD_DATA_SIZE) {
        pa = up->data[(va - USER_DATA_VA) / 4096];
        return pa != 0 ? pa + (va & 4095) : 0;
    }
    if (va >= USER_STACK_VA && va < USER_STACK_TOP_VA) {
        pa = up->stack[(va - USER_STACK_VA) / 4096];
        return pa != 0 ? pa + (va & 4095) : 0;
    }
    if (va >= USER_MMAP_VA && va < USER_MMAP_VA + USER_MMAP_SIZE) {
        return mmap_va_to_pa((int)(up - levels), va);
    }
    return 0;
}

int vm_stack_prepare(struct user_pages *up, uint64_t nbytes)
{
    uint64_t need = (nbytes + 4095) / 4096;
    uint64_t i;

    if (need > USER_STACK_PAGES) {
        need = USER_STACK_PAGES;
    }
    for (i = 0; i < need; i++) {
        uint64_t idx = USER_STACK_PAGES - 1 - i;
        if (up->stack[idx] == 0) {
            uint64_t pa = page_alloc();
            if (pa == 0) {
                kputs("vm: out of pages (stack prepare, pool free ");
                kput_dec(page_free_count());
                kputs(")\n");
                return -1;
            }
            up->stack[idx] = pa;
        }
    }
    return 0;
}

int vm_stack_grow(uint64_t va)
{
    struct user_pages *up = &levels[cur_level];
    uint64_t idx, pa;

    if (va < USER_STACK_VA || va >= USER_STACK_TOP_VA) {
        return 0;
    }
    idx = (va - USER_STACK_VA) / 4096;
    if (up->stack[idx] != 0) {
        return 0;
    }
    pa = page_alloc();
    if (pa == 0) {
        kputs("vm: out of pages (stack grow)\n");
        return 0;
    }
    up->stack[idx] = pa;
    set_user_pte(USER_STACK_VA + idx * 4096, pa, USER_DATA_FLAGS);
    tlb_flush_all();
    return 1;
}

uint64_t vm_mmap(uint64_t len, uint64_t flags)
{
    struct mmap_entry *table = mmap_tables[cur_level];
    uint64_t npages, va, pa;
    int i, slot = -1;

    if (flags != 0 || len == 0 || len > USER_MMAP_SIZE) {
        return 0;
    }
    npages = (len + 4095) / 4096;
    for (i = 0; i < MMAP_MAX_PER_LEVEL; i++) {
        if (table[i].va == 0) {
            slot = i;
            break;
        }
    }
    if (slot < 0) {
        return 0;
    }
    va = USER_MMAP_VA;
    for (;;) {
        int moved = 0;
        if (va + npages * 4096 > USER_MMAP_VA + USER_MMAP_SIZE) {
            return 0;
        }
        for (i = 0; i < MMAP_MAX_PER_LEVEL; i++) {
            uint64_t eva = table[i].va;
            uint64_t eend;
            if (eva == 0) {
                continue;
            }
            eend = eva + table[i].npages * 4096;
            if (va < eend && eva < va + npages * 4096) {
                va = eend;
                moved = 1;
                break;
            }
        }
        if (!moved) {
            break;
        }
    }
    pa = page_alloc_run(npages);
    if (pa == 0) {
        kputs("vm: mmap out of pages (pool free ");
        kput_dec(page_free_count());
        kputs(")\n");
        return 0;
    }
    table[slot].va = va;
    table[slot].pa = pa;
    table[slot].npages = npages;
    for (i = 0; (uint64_t)i < npages; i++) {
        set_user_pte(va + (uint64_t)i * 4096,
                     pa + (uint64_t)i * 4096, USER_DATA_FLAGS);
    }
    tlb_flush_all();
    return va;
}

int vm_munmap(uint64_t addr, uint64_t len)
{
    struct mmap_entry *table = mmap_tables[cur_level];
    int i;

    if (len == 0 || len > USER_MMAP_SIZE) {
        return -1;
    }
    for (i = 0; i < MMAP_MAX_PER_LEVEL; i++) {
        struct mmap_entry *e = &table[i];
        uint64_t j;
        if (e->va == 0 || e->va != addr) {
            continue;
        }
        if ((len + 4095) / 4096 != e->npages) {
            return -1;
        }
        for (j = 0; j < e->npages; j++) {
            set_user_pte(e->va + j * 4096, 0, USER_DATA_FLAGS);
        }
        tlb_flush_all();
        page_free_run(e->pa, e->npages);
        e->va = 0;
        e->pa = 0;
        e->npages = 0;
        return 0;
    }
    return -1;
}

void vm_map_device(uint64_t pa)
{
    uint64_t l1_idx = (pa >> 30) & 0x1FF;
    uint64_t l2_idx = (pa >> 21) & 0x1FF;
    if (l1_idx == 1) {
        l2_ram_table[l2_idx] = (pa & ~0x1FFFFFULL) | KERN_DEV_BLOCK;
        tlb_flush_all();
    } else if (l1_idx >= 2 && l1_idx < 512) {
        if ((l1_table[l1_idx] & DESC_VALID) == 0) {
            l1_table[l1_idx] = (pa & ~0x3FFFFFFFULL) | KERN_DEV_BLOCK;
            tlb_flush_all();
        }
    }
}

void vm_map_ram(uint64_t pa, uint64_t size)
{
    uint64_t start = pa & ~0x1FFFFFULL;
    uint64_t end = (pa + size + 0x1FFFFFULL) & ~0x1FFFFFULL;
    uint64_t cur;
    int changed = 0;

    if (size == 0ULL || end <= start) {
        return;
    }
    for (cur = start; cur < end; cur += 0x200000ULL) {
        uint64_t l1_idx = (cur >> 30) & 0x1FF;
        uint64_t l2_idx = (cur >> 21) & 0x1FF;
        if (l1_idx == 1) {
            /* 0x40000000〜0x417FFFFF はユーザー領域なので上書きしない */
            if (l2_idx >= 12 && (l2_ram_table[l2_idx] & DESC_VALID) == 0) {
                l2_ram_table[l2_idx] = cur | KERN_RAM_BLOCK;
                changed = 1;
            }
        } else if (l1_idx >= 2 && l1_idx < 512) {
            uint64_t ent = l1_table[l1_idx];
            if ((ent & 3ULL) == DESC_TABLE && l1_idx == l2_fb_l1_idx) {
                if ((l2_fb_table[l2_idx] & DESC_VALID) == 0) {
                    l2_fb_table[l2_idx] = cur | KERN_RAM_BLOCK;
                    changed = 1;
                }
            } else if ((ent & DESC_VALID) == 0) {
                uint64_t gb = cur & ~0x3FFFFFFFULL;
                l1_table[l1_idx] = gb | KERN_RAM_BLOCK;
                changed = 1;
            }
        }
    }
    if (changed) {
        tlb_flush_all();
    }
}

void vm_map_fb(uint64_t pa, uint64_t size)
{
    uint64_t start = pa & ~0x1FFFFFULL;
    uint64_t end = (pa + size + 0x1FFFFFULL) & ~0x1FFFFFULL;
    uint64_t cur;
    int changed = 0;

    if (size == 0ULL || end <= start) {
        return;
    }
    /* 実機 SoC (MT8183 等) の表示 DMA は CPU キャッシュ非コヒーレントなため、
     * フレームバッファは Normal Non-Cacheable (AttrIdx 2) で 2MB 単位に貼る */
    for (cur = start; cur < end; cur += 0x200000ULL) {
        uint64_t l1_idx = (cur >> 30) & 0x1FF;
        uint64_t l2_idx = (cur >> 21) & 0x1FF;
        if (l1_idx == 1) {
            /* ユーザー空間 (0x40000000..0x417FFFFF) とカーネル/プール (0x42000000..0x49FFFFFF) は上書きしない */
            if (l2_idx >= 80 || (l2_idx >= 12 && l2_idx < 16)) {
                l2_ram_table[l2_idx] = cur | KERN_FB_BLOCK;
                changed = 1;
            }
        } else if (l1_idx >= 2 && l1_idx < 512) {
            uint64_t ent = l1_table[l1_idx];
            if (l2_fb_l1_idx == 0 || l2_fb_l1_idx == l1_idx) {
                if (l2_fb_l1_idx == 0) {
                    uint64_t j;
                    uint64_t gb = cur & ~0x3FFFFFFFULL;
                    if ((ent & 3ULL) == DESC_BLOCK) {
                        uint64_t attr = ent & ~0x0000FFFFFFFFF000ULL;
                        for (j = 0; j < 512; j++) {
                            l2_fb_table[j] = (gb + j * 0x200000ULL) | attr;
                        }
                    } else {
                        memset(l2_fb_table, 0, sizeof(l2_fb_table));
                    }
                    l1_table[l1_idx] = ((uint64_t)l2_fb_table & 0x0000FFFFFFFFF000ULL) | DESC_TABLE;
                    l2_fb_l1_idx = l1_idx;
                }
                l2_fb_table[l2_idx] = cur | KERN_FB_BLOCK;
                changed = 1;
            } else if ((ent & DESC_VALID) == 0) {
                uint64_t gb = cur & ~0x3FFFFFFFULL;
                l1_table[l1_idx] = gb | KERN_FB_BLOCK;
                changed = 1;
            }
        }
    }
    if (changed) {
        tlb_flush_all();
    }
}

void vm_init(void)
{
    uint64_t idx;
    uint64_t mair, tcr, sctlr;

    memset(l1_table, 0, sizeof(l1_table));
    memset(l2_ram_table, 0, sizeof(l2_ram_table));
    l2_fb_l1_idx = 0;

    /* L1[0]: 0x00000000 〜 0x3FFFFFFF (1GB) = デバイス MMIO 恒等マップ */
    l1_table[0] = 0x00000000ULL | KERN_DEV_BLOCK;

    /* L1[1]: 0x40000000 〜 0x7FFFFFFF (1GB) → l2_ram_table */
    l1_table[1] = ((uint64_t)l2_ram_table & 0x0000FFFFFFFFF000ULL) | DESC_TABLE;

    /* カーネル RAM + ページプール (0x42000000 〜 0x4FFFFFFF、224MB) を
     * 2MB ブロックで恒等マップ。0x40000000 〜 0x417FFFFF はユーザー領域、
     * 0x60000000 は未マップ (vm_fault_demo 用) として空けておく */
    for (idx = 16; idx < 128; idx++) {
        uint64_t pa = 0x40000000ULL + idx * 0x200000ULL;
        l2_ram_table[idx] = pa | KERN_RAM_BLOCK;
    }

    vm_apply_pages(0);
#if BOARD_FEATURE_VM_HOOK
    board_vm_hook();
#endif

    /* MAIR_EL1: Attr0 = 0xFF (Normal WB), Attr1 = 0x00 (Device-nGnRnE),
     *           Attr2 = 0x44 (Normal Outer/Inner Non-Cacheable、SimpleFB 用) */
    mair = (0xFFULL << 0) | (0x00ULL << 8) | (0x44ULL << 16);
    /* TCR_EL1: T0SZ=25 (39bit VA), IRGN0=WB(1), ORGN0=WB(1), SH0=IS(3),
     * TG0=4KB(0), EPD1=1 (TTBR1 無効), IPS=40bit(2) */
    tcr = (25ULL << 0) | (1ULL << 8) | (1ULL << 10) | (3ULL << 12) |
          (0ULL << 14) | (1ULL << 23) | (2ULL << 32);

    __asm__ volatile(
        "msr mair_el1, %0\n"
        "msr tcr_el1, %1\n"
        "msr ttbr0_el1, %2\n"
        "isb\n"
        "tlbi vmalle1\n"
        "dsb ish\n"
        "isb\n"
        :
        : "r"(mair), "r"(tcr), "r"((uint64_t)l1_table)
        : "memory");

    __asm__ volatile("mrs %0, sctlr_el1" : "=r"(sctlr));
    sctlr |= (1ULL << 0) | (1ULL << 2) | (1ULL << 3) | (1ULL << 4) |
             (1ULL << 12); /* M, C, SA, SA0, I */
    sctlr &= ~((1ULL << 1) | (1ULL << 19)); /* A=0 (非整列 Normal 許容), WXN=0 */
    __asm__ volatile(
        "msr sctlr_el1, %0\n"
        "isb\n"
        :
        : "r"(sctlr)
        : "memory");

    kputs("vm: ARMv8 39-bit paging on (identity map)\n");
}

void vm_init_secondary(void)
{
    uint64_t mair, tcr, sctlr;

    mair = (0xFFULL << 0) | (0x00ULL << 8) | (0x44ULL << 16);
    tcr = (25ULL << 0) | (1ULL << 8) | (1ULL << 10) | (3ULL << 12) |
          (0ULL << 14) | (1ULL << 23) | (2ULL << 32);

    __asm__ volatile(
        "msr mair_el1, %0\n"
        "msr tcr_el1, %1\n"
        "msr ttbr0_el1, %2\n"
        "isb\n"
        "tlbi vmalle1\n"
        "dsb ish\n"
        "isb\n"
        :
        : "r"(mair), "r"(tcr), "r"((uint64_t)l1_table)
        : "memory");

    __asm__ volatile("mrs %0, sctlr_el1" : "=r"(sctlr));
    sctlr |= (1ULL << 0) | (1ULL << 2) | (1ULL << 3) | (1ULL << 4) |
             (1ULL << 12);
    sctlr &= ~((1ULL << 1) | (1ULL << 19));
    __asm__ volatile(
        "msr sctlr_el1, %0\n"
        "isb\n"
        :
        : "r"(sctlr)
        : "memory");
}

void vm_fault_demo(void)
{
    volatile unsigned char *p = (volatile unsigned char *)0x60000000ULL;
    unsigned char c;

    uart_puts("\nvm: touching unmapped address 0x60000000 ...\n");
    c = *p;
    uart_putc((char)c);
}

#define ARGV_MAX_TOKENS 32
#define ENV_MAX_TOKENS 64

static uint64_t stack_place_string(struct user_pages *up,
                                   uint64_t cursor, const char *s,
                                   uint64_t *va)
{
    uint64_t len = 0, j;

    while (s[len] != '\0') {
        len++;
    }
    len++;
    cursor -= len;
    for (j = 0; j < len; j++) {
        uint64_t pa = vm_pages_va_to_pa(up, cursor + j);
        if (pa == 0) {
            return 0;
        }
        *(char *)pa = s[j];
    }
    *va = cursor;
    return cursor;
}

uint64_t user_stack_setup_argv_env(struct user_pages *up, int argc,
                                   const char *const *tokens,
                                   int envc,
                                   const char *const *env_tokens,
                                   uint64_t *argv_va,
                                   uint64_t *envp_va)
{
    uint64_t str_va[ARGV_MAX_TOKENS];
    uint64_t env_va[ENV_MAX_TOKENS];
    uint64_t cursor = USER_STACK_TOP_VA;
    int i;

    if (argc < 0 || argc > ARGV_MAX_TOKENS ||
        envc < 0 || envc > ENV_MAX_TOKENS) {
        return 0;
    }
    {
        uint64_t need = (uint64_t)(argc + 1 + envc + 1) * 8 + 16;
        int j;
        for (j = 0; j < argc; j++) {
            uint64_t len = 0;
            while (tokens[j][len] != '\0') {
                len++;
            }
            need += len + 1;
        }
        for (j = 0; j < envc; j++) {
            uint64_t len = 0;
            while (env_tokens[j][len] != '\0') {
                len++;
            }
            need += len + 1;
        }
        if (vm_stack_prepare(up, need) != 0) {
            return 0;
        }
    }
    for (i = envc - 1; i >= 0; i--) {
        cursor = stack_place_string(up, cursor, env_tokens[i], &env_va[i]);
        if (cursor == 0) {
            return 0;
        }
    }
    for (i = argc - 1; i >= 0; i--) {
        cursor = stack_place_string(up, cursor, tokens[i], &str_va[i]);
        if (cursor == 0) {
            return 0;
        }
    }
    cursor -= (uint64_t)(argc + 1 + envc + 1) * 8;
    cursor &= ~15ULL;
    for (i = 0; i <= argc; i++) {
        uint64_t pa = vm_pages_va_to_pa(up, cursor + (uint64_t)i * 8);
        if (pa == 0) {
            return 0;
        }
        *(uint64_t *)pa = i < argc ? str_va[i] : 0;
    }
    *argv_va = cursor;
    cursor += (uint64_t)(argc + 1) * 8;
    for (i = 0; i <= envc; i++) {
        uint64_t pa = vm_pages_va_to_pa(up, cursor + (uint64_t)i * 8);
        if (pa == 0) {
            return 0;
        }
        *(uint64_t *)pa = i < envc ? env_va[i] : 0;
    }
    *envp_va = cursor;
    return *argv_va;
}

uint64_t user_va_to_pa(uint64_t va)
{
    return vm_pages_va_to_pa(&levels[cur_level], va);
}

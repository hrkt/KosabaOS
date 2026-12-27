/* kernel/boards/arm64-virt/boot.c -- 起動時 EL 記録と DTB 初期読み取り
 *
 * start.S が退避した初期例外レベル (boot_initial_el) と
 * DTB 物理アドレス (boot_dtb_pa) を、MMU 有効化・ページプール
 * 初期化より前の物理メモリ直読み期間に解釈してログへ残す。
 *
 * 共通層 fdt.c からは生ノード・プロパティだけを受け取り、
 * memory / GICv3 / PL011 / PSCI method 等の意味づけは
 * このボード層で行う。
 */

#include <stdint.h>
#include "board.h"
#include "fdt.h"
#include "klog.h"

uint64_t boot_dtb_pa;
uint64_t boot_initial_el;
int boot_psci_use_smc;
int boot_has_rtc;

static int str_eq(const char *a, const char *b)
{
    while (*a != '\0' && *b != '\0') {
        if (*a != *b) {
            return 0;
        }
        a++;
        b++;
    }
    return *a == '\0' && *b == '\0';
}

void board_early_init(void)
{
    const void *fdt;
    int root, node;
    uint64_t addr, size;
    const char *s;

    if (boot_initial_el == 2ULL) {
        kputs("boot: EL2 -> EL1\n");
    } else {
        kputs("boot: EL1\n");
    }

    /* DTB が無いときの既定値: EL2 起動なら SMC、EL1 起動なら HVC、RTC あり */
    boot_psci_use_smc = (boot_initial_el == 2ULL) ? 1 : 0;
    boot_has_rtc = 1;

    fdt = (const void *)(uintptr_t)boot_dtb_pa;
    if (boot_dtb_pa == 0ULL || fdt_check(fdt) != 0) {
        kputs("dtb: absent\n");
        return;
    }

    boot_has_rtc = (fdt_find_compatible(fdt, "arm,pl031") >= 0) ? 1 : 0;

    kputs("dtb: ");
    kput_hex(boot_dtb_pa);
    kputs(" (size ");
    kput_dec(fdt_totalsize(fdt));

    root = fdt_find_node(fdt, "/");
    if (root >= 0) {
        s = fdt_get_string(fdt, root, "model");
        if (s == 0) {
            s = fdt_get_string(fdt, root, "compatible");
        }
        if (s != 0) {
            kputs(", ");
            kputs(s);
        }
    }
    kputs(")\n");

    node = fdt_find_node(fdt, "/memory");
    if (node >= 0 && fdt_get_reg(fdt, node, 0, &addr, &size) == 0) {
        kputs("dtb: memory ");
        kput_hex(addr);
        kputs(" size ");
        kput_hex(size);
        kputc('\n');
    }

    node = fdt_find_compatible(fdt, "arm,gic-v3");
    if (node >= 0 && fdt_get_reg(fdt, node, 0, &addr, &size) == 0) {
        uint64_t raddr = 0, rsize = 0;
        kputs("dtb: gic ");
        kput_hex(addr);
        if (fdt_get_reg(fdt, node, 1, &raddr, &rsize) == 0) {
            kputs(" / ");
            kput_hex(raddr);
        }
        kputc('\n');
    }

    node = fdt_find_compatible(fdt, "arm,pl011");
    if (node >= 0 && fdt_get_reg(fdt, node, 0, &addr, &size) == 0) {
        kputs("dtb: uart ");
        kput_hex(addr);
        kputc('\n');
    }

    node = fdt_find_node(fdt, "/psci");
    if (node >= 0) {
        s = fdt_get_string(fdt, node, "method");
        if (s != 0) {
            if (str_eq(s, "smc")) {
                boot_psci_use_smc = 1;
            } else if (str_eq(s, "hvc")) {
                boot_psci_use_smc = 0;
            }
            kputs("dtb: psci ");
            kputs(s);
            kputc('\n');
        }
    }
}

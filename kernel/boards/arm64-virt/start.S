/* start.S -- カーネル起動入口 (arm64-virt)
 *
 * QEMU -kernel kernel.elf (EL1 または EL2 で進入) の入口:
 *   1. プライマリコア (MPIDR_EL1.Aff0 == 0) 以外は wfe で待機
 *   2. EL2 で入った場合は EL1h へ降下 (HCR_EL2.RW=1, CNTHCTL_EL2 許可)
 *   3. FPU/SIMD を有効化 (CPACR_EL1.FPEN = 0b11)
 *   4. カーネルスタック設定・.bss ゼロ埋め (__bss_start 〜 __bss_zero_end)
 *   5. kmain() へジャンプ
 */

    .section .text.boot
    .globl _start
_start:
    /* 割り込みマスク */
    msr     daifset, #0xF

    /* プライマリコア以外は待機 */
    mrs     x0, mpidr_el1
    and     x0, x0, #0xFF
    cbnz    x0, .Lpark

    /* 現在の例外レベルを確認 (CurrentEL bits[3:2]) */
    mrs     x0, CurrentEL
    lsr     x0, x0, #2
    cmp     x0, #2
    b.ne    .Lin_el1

    /* EL2 → EL1h へ降下する準備 (ARMv8-A 仕様):
     *   HCR_EL2.RW (bit31) = 1 (EL1 は AArch64)
     *   CNTHCTL_EL2: EL1PCTEN (bit0) | EL1PCEN (bit1) = 1 (EL1 から物理タイマ許可)
     *   CNTVOFF_EL2 = 0
     *   MDCR_EL2.HPMN = PMCR_EL0.N (EL1 から全イベントカウンタ許可) */
    mov     x0, #(1 << 31)
    msr     hcr_el2, x0
    mrs     x0, cnthctl_el2
    orr     x0, x0, #3
    msr     cnthctl_el2, x0
    msr     cntvoff_el2, xzr
    mrs     x0, pmcr_el0
    ubfx    x0, x0, #11, #5
    msr     mdcr_el2, x0

    /* SPSR_EL2 = EL1h (0x5) | DAIF マスク (0x3C0) */
    mov     x0, #0x3C5
    msr     spsr_el2, x0
    adr     x0, .Lin_el1
    msr     elr_el2, x0
    eret

.Lin_el1:
    /* FPU / SIMD を EL1・EL0 両方で有効化 (CPACR_EL1.FPEN = 0b11 << 20) */
    mov     x0, #(3 << 20)
    msr     cpacr_el1, x0
    isb

    /* SP_EL1 を使うモードを選択し、カーネルスタックを設定 */
    msr     spsel, #1
    adrp    x0, stack_top
    add     x0, x0, :lo12:stack_top
    mov     sp, x0

    /* .bss のゼロ埋め (__bss_start 〜 __bss_zero_end) */
    adrp    x0, __bss_start
    add     x0, x0, :lo12:__bss_start
    adrp    x1, __bss_zero_end
    add     x1, x1, :lo12:__bss_zero_end
.Lbss_loop:
    cmp     x0, x1
    b.hs    .Lbss_done
    str     xzr, [x0], #8
    b       .Lbss_loop
.Lbss_done:

    bl      kmain

.Lpark:
    wfe
    b       .Lpark

/* セカンダリコア入口 (PSCI CPU_ON から x0 = context_id で進入) */
    .globl hart1_entry
hart1_entry:
    msr     daifset, #0xF
    mov     x19, x0

    mrs     x0, CurrentEL
    lsr     x0, x0, #2
    cmp     x0, #2
    b.ne    .Lhart1_el1

    mov     x0, #(1 << 31)
    msr     hcr_el2, x0
    mrs     x0, cnthctl_el2
    orr     x0, x0, #3
    msr     cnthctl_el2, x0
    msr     cntvoff_el2, xzr
    mov     x0, #0x3C5
    msr     spsr_el2, x0
    adr     x0, .Lhart1_el1
    msr     elr_el2, x0
    eret

.Lhart1_el1:
    mov     x0, #(3 << 20)
    msr     cpacr_el1, x0
    isb

    msr     spsel, #1
    adrp    x0, hart1_stack_top
    add     x0, x0, :lo12:hart1_stack_top
    mov     sp, x0

    bl      vm_init_secondary
    mov     x0, x19
    bl      hart1_main
    b       .Lpark

    .section .bss
    .balign 16
stack:
    .space  32768           /* カーネルスタック 32KB */
stack_top:

    .balign 16
    .globl trapstack_top
trapstack:
    .space  16384           /* ユーザートラップ専用スタック 16KB */
trapstack_top:

    .balign 16
hart1_stack:
    .space  16384           /* セカンダリコア専用スタック 16KB */
hart1_stack_top:

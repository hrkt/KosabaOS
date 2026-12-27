/* start.S -- カーネル起動入口 (arm64-virt)
 *
 * Linux/ARM64 Boot Protocol 準拠の 64 バイト Image ヘッダを先頭に配置し、
 * 次の両方式でそのまま起動できる:
 *   - QEMU -kernel kernel.elf (EL1 / EL2、_start から直接進入)
 *   - QEMU / Depthcharge -kernel kernel.bin (Linux Arm64 Image、x0 = DTB PA)
 *
 * 起動手順:
 *   1. x0 (DTB 物理アドレス) を x20 へ退避
 *   2. プライマリコア (MPIDR_EL1.Aff0 == 0) 以外は wfe で待機
 *   3. 初期例外レベル (CurrentEL >> 2) を x21 へ退避
 *   4. EL2 で入った場合は EL1h へ降下
 *      (HCR_EL2.RW=1, SCTLR_EL1, CPTR_EL2, CNTHCTL_EL2, ICC_SRE_EL2, MDCR_EL2)
 *   5. FPU/SIMD を有効化 (CPACR_EL1.FPEN = 0b11)
 *   6. カーネルスタック設定・.bss ゼロ埋め (__bss_start 〜 __bss_zero_end)
 *   7. boot_dtb_pa / boot_initial_el へ保存して kmain() へジャンプ
 */

    .section .text.boot
    .globl _start
_start:
    /* Linux Arm64 Image ヘッダ (64 バイト、Documentation/arch/arm64/booting.rst) */
    b       _start_entry            /* 0x00: code0 (ヘッダを飛び越える) */
    .word   0                       /* 0x04: code1 */
    .quad   0x02000000              /* 0x08: text_offset (RAM先頭+32MB = 0x42000000) */
    .quad   __image_size            /* 0x10: image_size (BSS 含む全体サイズ) */
    .quad   0x0000000000000002      /* 0x18: flags (LE, 4KB page, honor text_offset) */
    .quad   0                       /* 0x20: res2 */
    .quad   0                       /* 0x28: res3 */
    .quad   0                       /* 0x30: res4 */
    .word   0x644d5241              /* 0x38: magic "ARM\x64" */
    .word   0                       /* 0x3C: res5 */

_start_entry:
    /* x0 (DTB 物理アドレス) を最優先で退避 */
    mov     x20, x0

    /* 割り込みマスク */
    msr     daifset, #0xF

    /* プライマリコア以外は待機 */
    mrs     x0, mpidr_el1
    and     x0, x0, #0xFF
    cbnz    x0, .Lpark

    /* 現在の例外レベルを確認・退避 (CurrentEL bits[3:2]) */
    mrs     x21, CurrentEL
    lsr     x21, x21, #2
    cmp     x21, #2
    b.ne    .Lin_el1

    /* EL2 → EL1h へ降下する準備 (ARMv8-A 仕様):
     *   HCR_EL2.RW (bit31) = 1 (EL1 は AArch64)
     *   SCTLR_EL1 = 0x30D00800 (ARMv8.0 RES1 ビット設定・MMU/キャッシュ OFF)
     *   CPTR_EL2 = 0 (EL1/EL0 の FP/SIMD を EL2 でトラップしない)
     *   HSTR_EL2 = 0 (CP15 トラップ無効)
     *   CNTHCTL_EL2: EL1PCTEN (bit0) | EL1PCEN (bit1) = 1
     *   CNTVOFF_EL2 = 0
     *   ICC_SRE_EL2: SRE (bit0) | Enable (bit3) = 1 (EL1 から GICv3 sysreg 許可)
     *   ICH_HCR_EL2 = 0
     *   MDCR_EL2.HPMN = PMCR_EL0.N (EL1 から PMU カウンタ許可)
     *   VPIDR_EL2 / VMPIDR_EL2 に実 CPU ID を設定 */
    mov     x0, #(1 << 31)
    msr     hcr_el2, x0

    movz    x0, #0x0800
    movk    x0, #0x30D0, lsl #16
    msr     sctlr_el1, x0

    msr     cptr_el2, xzr
    msr     hstr_el2, xzr

    mrs     x0, cnthctl_el2
    orr     x0, x0, #3
    msr     cnthctl_el2, x0
    msr     cntvoff_el2, xzr

    mrs     x0, S3_4_C12_C9_5       /* ICC_SRE_EL2 */
    orr     x0, x0, #0x1            /* SRE */
    orr     x0, x0, #0x8            /* Enable */
    msr     S3_4_C12_C9_5, x0
    isb
    msr     S3_4_C12_C11_0, xzr     /* ICH_HCR_EL2 */

    mrs     x0, id_aa64dfr0_el1
    ubfx    x0, x0, #8, #4          /* PMUVer */
    cbz     x0, .Lskip_pmu_el2
    cmp     x0, #0xF
    b.eq    .Lskip_pmu_el2
    mrs     x0, pmcr_el0
    ubfx    x0, x0, #11, #5
    msr     mdcr_el2, x0
.Lskip_pmu_el2:

    mrs     x0, midr_el1
    msr     vpidr_el2, x0
    mrs     x0, mpidr_el1
    msr     vmpidr_el2, x0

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

    /* .bss クリア後にブート情報を C グローバルへ記録 */
    adrp    x0, boot_dtb_pa
    str     x20, [x0, :lo12:boot_dtb_pa]
    adrp    x0, boot_initial_el
    str     x21, [x0, :lo12:boot_initial_el]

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

    movz    x0, #0x0800
    movk    x0, #0x30D0, lsl #16
    msr     sctlr_el1, x0

    msr     cptr_el2, xzr
    msr     hstr_el2, xzr

    mrs     x0, cnthctl_el2
    orr     x0, x0, #3
    msr     cnthctl_el2, x0
    msr     cntvoff_el2, xzr

    mrs     x0, S3_4_C12_C9_5       /* ICC_SRE_EL2 */
    orr     x0, x0, #0x1            /* SRE */
    orr     x0, x0, #0x8            /* Enable */
    msr     S3_4_C12_C9_5, x0
    isb
    msr     S3_4_C12_C11_0, xzr     /* ICH_HCR_EL2 */

    mrs     x0, midr_el1
    msr     vpidr_el2, x0
    mrs     x0, mpidr_el1
    msr     vmpidr_el2, x0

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

/* start.S -- カーネル起動入口 (krane / MediaTek MT8183 + Depthcharge)
 *
 * Linux/ARM64 Boot Protocol 準拠の 64 バイト Image ヘッダを先頭に配置し、
 * Depthcharge FIT イメージから直接起動する (x0 = DTB 物理アドレス)。
 *
 * Depthcharge は coreboot の空き RAM 配置に応じて text_offset (0x02000000) 以外の
 * 物理アドレスへカーネルをロードする場合があるため、EL1 降格直後に現在位置と
 * リンク時アドレス (0x42000000) を比較し、異なれば自己リロケーションを行う。
 */

    .section .text.boot
    .globl _start
_start:
    /* Linux Arm64 Image ヘッダ (64 バイト、Documentation/arch/arm64/booting.rst) */
    b       _start_entry            /* 0x00: code0 */
    .word   0                       /* 0x04: code1 */
    .quad   0x02000000              /* 0x08: text_offset (0x40000000 + 32MB = 0x42000000) */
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

    /* プライマリコア (Aff1==0 && Aff0==0) 以外は待機 */
    mrs     x0, mpidr_el1
    and     x0, x0, #0xFFFF
    cbnz    x0, .Lpark

    /* 現在の例外レベルを確認・退避 (CurrentEL bits[3:2]) */
    mrs     x21, CurrentEL
    lsr     x21, x21, #2
    cmp     x21, #2
    b.ne    .Lin_el1

    /* EL2 → EL1h へ降下する準備 (ARMv8-A 仕様) */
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

    mov     x0, #0x3C5              /* EL1h + DAIF マスク */
    msr     spsr_el2, x0
    adr     x0, .Lin_el1
    msr     elr_el2, x0
    eret

.Lin_el1:
    /* 位置独立な自己リロケーション: ロード先 (x1) != リンク先 (0x42000000) なら移設 */
    adr     x1, _start
    ldr     x2, =_start
    cmp     x1, x2
    b.eq    .Lreloc_done

    /* DTB (x20) が移設先 [0x42000000, 0x44000000) にある場合は 0x49E00000 へ先に退避 */
    cbz     x20, .Ldtb_safe
    ldr     x4, =0x42000000
    ldr     x5, =0x44000000
    cmp     x20, x4
    b.lo    .Ldtb_safe
    cmp     x20, x5
    b.hs    .Ldtb_safe
    ldr     w6, [x20, #4]           /* FDT totalsize (big-endian) */
    rev     w6, w6
    mov     w7, #0x200000
    cmp     w6, w7
    csel    w6, w6, w7, ls
    ldr     x7, =0x49E00000
    mov     x8, x20
    mov     x9, x7
    mov     x10, #0
.Ldtb_copy:
    cmp     x10, x6
    b.hs    .Ldtb_copied
    ldrb    w11, [x8, x10]
    strb    w11, [x9, x10]
    add     x10, x10, #1
    b       .Ldtb_copy
.Ldtb_copied:
    mov     x20, x7
.Ldtb_safe:

    /* カーネル像 (__load_size バイト) を重複安全な向きで x1 → x2 へコピー */
    ldr     x3, =__load_size
    cmp     x2, x1
    b.hi    .Lreloc_back

    mov     x4, #0
.Lreloc_fwd:
    add     x5, x4, #8
    cmp     x5, x3
    b.hi    .Lreloc_fwd_byte
    ldr     x6, [x1, x4]
    str     x6, [x2, x4]
    mov     x4, x5
    b       .Lreloc_fwd
.Lreloc_fwd_byte:
    cmp     x4, x3
    b.hs    .Lreloc_jump
    ldrb    w6, [x1, x4]
    strb    w6, [x2, x4]
    add     x4, x4, #1
    b       .Lreloc_fwd_byte

.Lreloc_back:
    mov     x4, x3
.Lreloc_back_loop:
    cbz     x4, .Lreloc_jump
    sub     x4, x4, #1
    ldrb    w6, [x1, x4]
    strb    w6, [x2, x4]
    b       .Lreloc_back_loop

.Lreloc_jump:
    dsb     sy
    ic      iallu
    dsb     sy
    isb
    ldr     x0, =.Lreloc_done
    br      x0

.Lreloc_done:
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
    orr     x0, x0, #0x1
    orr     x0, x0, #0x8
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

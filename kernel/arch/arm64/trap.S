/* trap.S -- ARMv8-A EL1 例外ベクタテーブルとレジスタ退避/復元 (arm64)
 *
 * ARMv8-A 仕様 (D1.10):
 *   VBAR_EL1 は 2KB (2048 バイト) 境界整列、各エントリは 128 バイト。
 *   16 エントリを 4 グループ × 4 種別 (Sync / IRQ / FIQ / SError) で並べる:
 *     0..3   Current EL with SP0
 *     4..7   Current EL with SPx  (カーネル EL1 からの例外・割り込み)
 *     8..11  Lower EL using AArch64 (ユーザー EL0 からの SVC・フォルト・割り込み)
 *     12..15 Lower EL using AArch32
 *
 * 退避レイアウト (struct arch_trap_frame、計 272 バイト = 16 の倍数):
 *   [0..239]   x0..x29
 *   [240]      x30 (lr)
 *   [248]      sp_el0
 *   [256]      elr_el1
 *   [264]      spsr_el1
 */

    .section .text

.macro SAVE_FRAME
    sub     sp, sp, #272
    stp     x0,  x1,  [sp, #0]
    stp     x2,  x3,  [sp, #16]
    stp     x4,  x5,  [sp, #32]
    stp     x6,  x7,  [sp, #48]
    stp     x8,  x9,  [sp, #64]
    stp     x10, x11, [sp, #80]
    stp     x12, x13, [sp, #96]
    stp     x14, x15, [sp, #112]
    stp     x16, x17, [sp, #128]
    stp     x18, x19, [sp, #144]
    stp     x20, x21, [sp, #160]
    stp     x22, x23, [sp, #176]
    stp     x24, x25, [sp, #192]
    stp     x26, x27, [sp, #208]
    stp     x28, x29, [sp, #224]
    mrs     x9, sp_el0
    stp     x30, x9,  [sp, #240]
    mrs     x10, elr_el1
    mrs     x11, spsr_el1
    stp     x10, x11, [sp, #256]
.endm

.macro RESTORE_FRAME
    ldp     x10, x11, [sp, #256]
    msr     elr_el1, x10
    msr     spsr_el1, x11
    ldp     x30, x9,  [sp, #240]
    msr     sp_el0, x9
    ldp     x28, x29, [sp, #224]
    ldp     x26, x27, [sp, #208]
    ldp     x24, x25, [sp, #192]
    ldp     x22, x23, [sp, #176]
    ldp     x20, x21, [sp, #160]
    ldp     x18, x19, [sp, #144]
    ldp     x16, x17, [sp, #128]
    ldp     x14, x15, [sp, #112]
    ldp     x12, x13, [sp, #96]
    ldp     x10, x11, [sp, #80]
    ldp     x8,  x9,  [sp, #64]
    ldp     x6,  x7,  [sp, #48]
    ldp     x4,  x5,  [sp, #32]
    ldp     x2,  x3,  [sp, #16]
    ldp     x0,  x1,  [sp, #0]
    add     sp, sp, #272
    eret
.endm

.macro VEC_ENTRY label
    .balign 128
    b       \label
.endm

    .globl vectors
    .balign 2048
vectors:
    /* Current EL with SP0 */
    VEC_ENTRY el1_sync
    VEC_ENTRY el1_irq
    VEC_ENTRY el1_sync
    VEC_ENTRY el1_sync

    /* Current EL with SPx */
    VEC_ENTRY el1_sync
    VEC_ENTRY el1_irq
    VEC_ENTRY el1_sync
    VEC_ENTRY el1_sync

    /* Lower EL using AArch64 (EL0) */
    VEC_ENTRY el0_sync
    VEC_ENTRY el0_irq
    VEC_ENTRY el0_sync
    VEC_ENTRY el0_sync

    /* Lower EL using AArch32 */
    VEC_ENTRY el0_sync
    VEC_ENTRY el0_irq
    VEC_ENTRY el0_sync
    VEC_ENTRY el0_sync

el1_sync:
    SAVE_FRAME
    mov     x0, sp
    mov     x1, #0
    bl      trap_sync_handler
    RESTORE_FRAME

el1_irq:
    SAVE_FRAME
    mov     x0, sp
    mov     x1, #0
    bl      trap_irq_handler
    RESTORE_FRAME

el0_sync:
    SAVE_FRAME
    mov     x0, sp
    mov     x1, #1
    bl      trap_sync_handler
    RESTORE_FRAME

el0_irq:
    SAVE_FRAME
    mov     x0, sp
    mov     x1, #1
    bl      trap_irq_handler
    RESTORE_FRAME

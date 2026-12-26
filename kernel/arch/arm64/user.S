/* user.S -- ユーザーモード (EL0t) への出入り (arm64)
 *
 * user_launch(entry, user_stack_top, argc, argv, envp)
 *   x0 = entry, x1 = user_stack_top, x2 = argc, x3 = argv, x4 = envp
 *
 * カーネル文脈 (x19..x30, sp) を kernel_context へ保存してから、
 * SP_EL1 をトラップ専用スタック (trapstack_top) へ切り替え、
 * ELR_EL1 / SP_EL0 / SPSR_EL1 を整えて eret で EL0t へ降りる。
 * 根のプログラムが終了 (exit / フォルト) したら user_exit_jump が
 * kernel_context を復元して user_launch の呼び出し元へ戻る。
 */

    .section .bss
    .balign 16
kernel_context:
    .space 8 * 14           /* x19..x30, sp (13 個 + パディング) */

    .section .text
    .globl user_launch
user_launch:
    /* 遷移中の割り込みを避けるため一時的に IRQ マスク */
    msr     daifset, #2

    adrp    x9, kernel_context
    add     x9, x9, :lo12:kernel_context
    mov     x10, sp
    stp     x19, x20, [x9, #0]
    stp     x21, x22, [x9, #16]
    stp     x23, x24, [x9, #32]
    stp     x25, x26, [x9, #48]
    stp     x27, x28, [x9, #64]
    stp     x29, x30, [x9, #80]
    str     x10,      [x9, #96]

    /* SP_EL1 をトラップ専用スタックの末尾へ切り替える */
    adrp    x9, trapstack_top
    add     x9, x9, :lo12:trapstack_top
    mov     sp, x9

    /* EL0 の入口設定: ELR_EL1 = entry, SP_EL0 = user_stack_top,
     * SPSR_EL1 = 0 (EL0t, DAIF=0 で割り込み許可) */
    msr     elr_el1, x0
    msr     sp_el0, x1
    msr     spsr_el1, xzr

    /* FPU 状態レジスタを初期化 */
    msr     fpcr, xzr
    msr     fpsr, xzr

    /* 入口 ABI: x0 = argc, x1 = argv, x2 = envp、残りは 0 クリア */
    mov     x0, x2
    mov     x1, x3
    mov     x2, x4
    mov     x3, xzr
    mov     x4, xzr
    mov     x5, xzr
    mov     x6, xzr
    mov     x7, xzr
    mov     x8, xzr
    mov     x9, xzr
    mov     x10, xzr
    mov     x11, xzr
    mov     x12, xzr
    mov     x13, xzr
    mov     x14, xzr
    mov     x15, xzr
    mov     x16, xzr
    mov     x17, xzr
    mov     x18, xzr
    mov     x19, xzr
    mov     x20, xzr
    mov     x21, xzr
    mov     x22, xzr
    mov     x23, xzr
    mov     x24, xzr
    mov     x25, xzr
    mov     x26, xzr
    mov     x27, xzr
    mov     x28, xzr
    mov     x29, xzr
    mov     x30, xzr
    eret

    .globl user_exit_jump
user_exit_jump:
    msr     daifset, #2
    adrp    x9, kernel_context
    add     x9, x9, :lo12:kernel_context
    ldp     x19, x20, [x9, #0]
    ldp     x21, x22, [x9, #16]
    ldp     x23, x24, [x9, #32]
    ldp     x25, x26, [x9, #48]
    ldp     x27, x28, [x9, #64]
    ldp     x29, x30, [x9, #80]
    ldr     x10,      [x9, #96]
    mov     sp, x10
    msr     daifclr, #2
    ret

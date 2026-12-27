#ifndef KOSABAOS_BOARD_H
#define KOSABAOS_BOARD_H

/* board.h (arm64-virt) -- QEMU aarch64 virt ボードの特性定義
 *
 * QEMU 起動条件:
 *   qemu-system-aarch64 -machine virt,gic-version=3 -cpu cortex-a53 -m 256M
 *
 * メモリ配置 (物理 RAM: 0x40000000 〜 0x50000000、256MB):
 *   0x00000000 〜 0x3FFFFFFF : デバイス MMIO (PL011 / PL031 / GICv3 / VirtIO)
 *   0x40000000 〜 0x417FFFFF : ユーザー VA 空間 (24MB、物理はプールから割当)
 *   0x42000000 〜 0x43FFFFFF : カーネル像 + BSS + FS arena + ramdisk (32MB)
 *   0x44000000 〜 0x4A000000 : ページプール (96MB)
 */

#define BOARD_NAME "arm64-virt"
#define BOARD_HELLO_SUFFIX "(EL1)"

/* カーネルの特権パス (MMU、タイマ割り込み、ユーザーモード実行) を有効化 */
#define BOARD_FEATURE_SMODE_PATH 1
#define BOARD_FEATURE_MMODE_TRAP 0
#define BOARD_FEATURE_LCD 0
#define BOARD_FEATURE_AUDIO 0
#define BOARD_DRAFT_FAULT_CODES 0
#define BOARD_FEATURE_VM_HOOK 0

/* Wasm デモ専用の仮想デバイス群は arm64 QEMU では不在 */
#define BOARD_FEATURE_HOST_BRIDGE 0
#define BOARD_FEATURE_HOST_DISPLAY 0
#define BOARD_FEATURE_HOST_AUDIO 0
#define BOARD_FEATURE_EARLY_INIT 1

/* GICv3 と ARM Generic Timer (QEMU arm64 virt 標準配置) */
#define BOARD_GICD_BASE 0x08000000ULL
#define BOARD_GICR_BASE 0x080A0000ULL
#define BOARD_TIMER_IRQ 30U             /* Non-secure Physical Timer PPI */
#define BOARD_TIMER_HZ  62500000ULL     /* CNTFRQ_EL0 フォールバック値 (62.5MHz) */

/* ユーザー空間の大きさ (riscv64 virt と同じ VA レイアウト) */
#define BOARD_CODE_SIZE      (2ULL * 1024 * 1024)
#define BOARD_DATA_SIZE      (4ULL * 1024 * 1024)
#define BOARD_STACK_SIZE     (2ULL * 1024 * 1024)
#define BOARD_STACK_TOP_VA   0x40800000UL

#define BOARD_MMAP_VA        0x40800000UL
#define BOARD_MMAP_SIZE      (16ULL * 1024 * 1024)

/* L3 ページテーブルプール: コード 1 + データ 2 + スタック 1 + mmap 8 = 12 枚 + 余裕 */
#define BOARD_PT_POOL_TABLES 16

/* ページアロケータ (page.c) のプール範囲 (96MB) */
#define BOARD_PAGE_POOL_BASE 0x44000000UL
#define BOARD_PAGE_POOL_END  0x4A000000UL

/* RAM FS の大きさ (8MB) */
#define BOARD_FS_ARENA_SIZE  (8ULL * 1024 * 1024)

#endif

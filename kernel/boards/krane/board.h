#ifndef KOSABAOS_BOARD_H
#define KOSABAOS_BOARD_H

/* board.h (krane) -- Lenovo IdeaPad Duet Chromebook (MediaTek MT8183 / Kukui-Krane)
 *
 * 参照仕様:
 *   - ARMv8-A Architecture Reference Manual (Generic Timer / MMU / EL1)
 *   - ARM Generic Interrupt Controller Architecture Specification GICv3/v4
 *   - Devicetree Specification v0.4 (FDT / simple-framebuffer / chosen)
 * 機器アドレスの扱い:
 *   起動時に Depthcharge が渡す実機 DTB から GICD / GICR / UART / SimpleFB /
 *   initrd の物理アドレスを実行時取得する設計 (boot.c)。下の定数は実機到着前
 *   のフォールバック暫定値 (自前判断。実機到着後に /sys/firmware/fdt の実測で確定)。
 *
 * メモリ配置 (物理 RAM: 0x40000000 〜 0x13FFFFFFF、4GB):
 *   0x00000000 〜 0x3FFFFFFF : デバイス MMIO
 *       GICD  0x0C000000 (256KB)
 *       GICR  0x0C100000 (2MB、8コア分)
 *       UART0 0x11002000 (MT8183 / MT6577 互換 UART)
 *   0x40000000 〜 0x417FFFFF : ユーザー VA 空間 (24MB、物理はプールから割当)
 *   0x42000000 〜 0x43FFFFFF : カーネル像 + BSS + FS arena + ramdisk (32MB)
 *   0x44000000 〜 0x4A000000 : ページプール (96MB、SCP 予約 0x50000000 より下)
 *   SimpleFB / DTB initrd    : Depthcharge 引き継ぎ物理アドレスを動的にマップ
 */

#define BOARD_NAME "krane"
#define BOARD_HELLO_SUFFIX "(MT8183/krane)"

/* カーネルの特権パス (MMU、タイマ割り込み、ユーザーモード実行) を有効化 */
#define BOARD_FEATURE_SMODE_PATH 1
#define BOARD_FEATURE_MMODE_TRAP 0
#define BOARD_FEATURE_LCD 0
#define BOARD_FEATURE_AUDIO 0
#define BOARD_DRAFT_FAULT_CODES 0
#define BOARD_FEATURE_VM_HOOK 1
void board_vm_hook(void);

/* Wasm デモ専用の仮想デバイス群は実機には不在 */
#define BOARD_FEATURE_HOST_BRIDGE 0
#define BOARD_FEATURE_HOST_DISPLAY 0
#define BOARD_FEATURE_HOST_AUDIO 0
#define BOARD_FEATURE_EARLY_INIT 1

/* GICv3・ARM Generic Timer・UART0 の既定値 (DTB の reg があればそちらを優先) */
#define BOARD_GICD_BASE 0x0C000000ULL
#define BOARD_GICR_BASE 0x0C100000ULL
#define BOARD_UART_BASE 0x11002000ULL
#define BOARD_TIMER_IRQ 30U             /* Non-secure Physical Timer PPI */
#define BOARD_TIMER_HZ  13000000ULL     /* MT8183 13MHz システムカウンタ既定値 */

/* ユーザー空間の大きさ (arm64-virt と共通の VA レイアウト) */
#define BOARD_CODE_SIZE      (2ULL * 1024 * 1024)
#define BOARD_DATA_SIZE      (4ULL * 1024 * 1024)
#define BOARD_STACK_SIZE     (2ULL * 1024 * 1024)
#define BOARD_STACK_TOP_VA   0x40800000UL

#define BOARD_MMAP_VA        0x40800000UL
#define BOARD_MMAP_SIZE      (16ULL * 1024 * 1024)

/* L3 ページテーブルプール: コード 1 + データ 2 + スタック 1 + mmap 8 = 12 枚 + 余裕 */
#define BOARD_PT_POOL_TABLES 16

/* ページアロケータ (page.c) のプール範囲 (96MB、0x50000000 SCP 予約領域より手前) */
#define BOARD_PAGE_POOL_BASE 0x44000000UL
#define BOARD_PAGE_POOL_END  0x4A000000UL

/* RAM FS の大きさ (8MB) */
#define BOARD_FS_ARENA_SIZE  (8ULL * 1024 * 1024)

#endif

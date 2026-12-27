/* kernel.ld -- リンカ配置指示書 (arm64-virt)
 *
 * QEMU aarch64 virt の RAM 先頭は 0x40000000 (DTB が置かれる)。
 * ユーザー VA (0x40000000 〜 0x41800000) との衝突を避け、
 * カーネルは 0x42000000 から配置する (32MB 確保 → 0x44000000 以降はプール)。
 */

ENTRY(_start)

SECTIONS {
  . = 0x42000000;

  .text : {
    *(.text.boot)
    *(.text)
    *(.text.*)
  }

  .rodata : ALIGN(8) {
    *(.rodata)
    *(.rodata.*)
  }

  .data : ALIGN(8) {
    *(.data)
    *(.data.*)
  }

  .bss : ALIGN(16) {
    __bss_start = .;
    *(.bss)
    *(COMMON)
    __bss_zero_end = .;
    *(.bss.store)
    __bss_end = .;
  }

  /* Linux Arm64 Image ヘッダの image_size 用 (BSS を含む全体占有サイズ) */
  __image_size = __bss_end - _start;

  ASSERT(__bss_end <= 0x44000000,
         "kernel BSS overflows into the page pool (see boards/arm64-virt/board.h)")
}

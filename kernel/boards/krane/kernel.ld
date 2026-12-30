/* kernel.ld -- リンカ配置指示書 (krane / MediaTek MT8183)
 *
 * MT8183 の DRAM 先頭は 0x40000000。低位ブート領域およびユーザー VA
 * (0x40000000 〜 0x41800000) を避け、カーネルは 0x42000000 に配置する。
 * Depthcharge が別アドレスへロードしても start.S が自動で 0x42000000 へ
 * 自己リロケーションするため、ロード位置に依存せず起動できる。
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
    *(.data.rel.ro)
    *(.data.rel.ro.*)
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

  /* 自己リロケーション対象 (Image ファイルの実体サイズ: .text + .rodata + .data) */
  __load_size = __bss_start - _start;

  /* Linux Arm64 Image ヘッダの image_size 用 (BSS を含む全体占有サイズ) */
  __image_size = __bss_end - _start;

  ASSERT(__bss_end <= 0x44000000,
         "kernel BSS overflows into the page pool (see boards/krane/board.h)")
}

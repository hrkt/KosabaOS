/* ramdisk.c (krane) -- DTB initrd (Depthcharge FIT ramdisk) ブロックデバイス
 *
 * Depthcharge FIT の ramdisk@1 (rootfs.img) を DTB /chosen の
 * linux,initrd-start / linux,initrd-end から受け取り、vm_map_ram() で
 * 物理アドレスをそのまま恒等マップして blkdev として提供する。
 * initrd 未指定時は埋め込み sd.img へフォールバックする。
 */

#include <stdint.h>
#include "blkdev.h"
#include "mem.h"
#include "vm.h"

extern unsigned char sd_image_start[];
extern unsigned char sd_image_end[];
extern uint64_t boot_initrd_start;
extern uint64_t boot_initrd_end;

__asm__(
    ".section .rodata\n"
    ".balign 8\n"
    ".globl sd_image_start\n"
    "sd_image_start:\n"
    ".incbin \"sd.img\"\n"
    ".globl sd_image_end\n"
    "sd_image_end:\n"
    ".text\n");

#define RAMDISK_CAP (8 * 1024 * 1024)
static unsigned char store[RAMDISK_CAP]
    __attribute__((aligned(8), section(".bss.store")));
static unsigned char *disk_base;
static uint64_t store_size;
static int store_ready;

static int ramdisk_prepare(void)
{
    uint64_t size;

    if (store_ready) {
        return 0;
    }
    if (boot_initrd_start != 0ULL && boot_initrd_end > boot_initrd_start) {
        disk_base = (unsigned char *)(uintptr_t)boot_initrd_start;
        store_size = boot_initrd_end - boot_initrd_start;
        vm_map_ram(boot_initrd_start, store_size);
        store_ready = 1;
        return 0;
    }
    size = (uint64_t)(sd_image_end - sd_image_start);
    if (size > RAMDISK_CAP) {
        return -1;
    }
    memcpy(store, sd_image_start, size);
    disk_base = store;
    store_size = size;
    store_ready = 1;
    return 0;
}

static int ramdisk_read(struct blkdev *dev, uint64_t lba,
                        unsigned char *buf, uint32_t count)
{
    uint64_t off = lba * 512;
    uint64_t n = (uint64_t)count * 512;

    (void)dev;
    if (ramdisk_prepare() != 0 || off + n > store_size) {
        return -1;
    }
    memcpy(buf, disk_base + off, n);
    return 0;
}

static int ramdisk_write(struct blkdev *dev, uint64_t lba,
                         const unsigned char *buf, uint32_t count)
{
    uint64_t off = lba * 512;
    uint64_t n = (uint64_t)count * 512;

    (void)dev;
    if (ramdisk_prepare() != 0 || off + n > store_size) {
        return -1;
    }
    memcpy(disk_base + off, buf, n);
    return 0;
}

static struct blkdev ramdisk_dev = {
    "initrd",
    0,
    ramdisk_read,
    ramdisk_write,
};

struct blkdev *board_blkdev(void)
{
    if (ramdisk_prepare() != 0) {
        return 0;
    }
    ramdisk_dev.block_count = store_size / 512;
    return &ramdisk_dev;
}

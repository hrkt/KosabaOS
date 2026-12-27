/* ramdisk.c -- virt 用のテストブロックデバイス
 *
 * FAT32 のイメージ (sd.img、make_sd_image.py が生成) を
 * カーネルに埋め込み、blkdev として出す。FAT ドライバを
 * 実機なしで test.sh に載せるための相手役 (doc/sd-design.md)。
 * 実物の SD ドライバ (K210) が来ても、FAT 側は同じコードを
 * そのまま使う
 *
 * 書き込み対応 (doc/sd-write-design.md 段1): 埋め込み
 * イメージは .rodata にあって書き換えられないので、最初の
 * board_blkdev で RAM 上に写しを作り、読み書きは写しに
 * 対して行う。写しは再起動で消える (テスト用デバイスの
 * 割り切り)。写しの上限はイメージの実寸 (8MiB、
 * make_sd_image.py の TOTAL_SECTORS と対) で、それより
 * 大きいイメージのときはデバイス自体を出さない。
 * 注意: この写しはカーネルの BSS に置く。BSS の末尾が
 * ページプール (0x82200000) に食い込むとプールと BSS が
 * 同じ物理メモリを指して静かに壊れる (16MiB で確保して
 * 実際に踏んだ、2026-11-07)。kernel.ld 側にも ASSERT を
 * 置いてあるので、大きくするときは両方を見ること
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
    /* 写しを作るとき 8 バイト単位でコピーしたいので、
     * 開始住所を 8 の倍数に揃えておく (.balign 8) */
    ".balign 8\n"
    ".globl sd_image_start\n"
    "sd_image_start:\n"
    ".incbin \"sd.img\"\n"
    ".globl sd_image_end\n"
    "sd_image_end:\n"
    ".text\n");

#define RAMDISK_CAP (8 * 1024 * 1024)
/* コピー先も 8 の倍数に揃える (aligned 属性)。
 * これで両端とも 8 バイト単位の ld/sd で写せる。
 * section 属性で .bss.store に置き、起動時の BSS ゼロ埋め
 * 対象から外す (kernel.ld 参照)。写しは下の
 * ramdisk_prepare がイメージで全域を上書きしてからしか
 * 読まれないので、ゼロ初期化は要らない */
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
    /* DTB /chosen の initrd が渡されていればそれを直接 blkdev として使う */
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
    "ramdisk",
    0,  /* board_blkdev でイメージの大きさから埋める */
    ramdisk_read,
    ramdisk_write,
};

/* virt の blkdev 選択は virtio_blk.c の board_blkdev が
 * 持つ (virtio-blk があればそちら、無ければこの ramdisk) */
struct blkdev *ramdisk_blkdev(void)
{
    if (ramdisk_prepare() != 0) {
        return 0;
    }
    ramdisk_dev.block_count = store_size / 512;
    return &ramdisk_dev;
}

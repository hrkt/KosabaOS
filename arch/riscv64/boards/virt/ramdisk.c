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

extern unsigned char sd_image_start[];
extern unsigned char sd_image_end[];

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
static uint64_t store_size;
static int store_ready;

static int ramdisk_prepare(void)
{
    uint64_t size = (uint64_t)(sd_image_end - sd_image_start);
    uint64_t i;

    if (store_ready) {
        return 0;
    }
    if (size > RAMDISK_CAP) {
        return -1;
    }
    /* 8MiB の写し作りは起動直後に走るので、写し方が
     * エミュレータ上の起動時間を直接決める (Wasm デモで
     * 実測: 1 バイトずつで約 133M cycles、8 バイト単位で
     * 約 17M cycles)。カーネルは最適化なし (-O0) で
     * ビルドされるため、単純なワードループでも 1 回ごとに
     * 添字計算と判定の命令が付いて回る (この関数だけ
     * optimize 属性で最適化すると memcpy 呼び出しに化け、
     * カーネルに memcpy が無いためリンクできないことを
     * 確認済み)。そこで本体は
     * 1 回の繰り返しで 64 バイト (8 ワード) 写す形に
     * 手で広げ (アンロール)、繰り返しの回数自体を減らす。
     * 両端とも 8 の倍数に揃えてある (上の .balign と
     * aligned 属性) ので ld/sd がそのまま使える。
     * 64 で割り切れない分はワード単位、最後の端数は
     * バイト単位で写す */
    {
        uint64_t *dst = (uint64_t *)store;
        const uint64_t *src = (const uint64_t *)sd_image_start;
        uint64_t words = size / 8;
        uint64_t octs = words / 8;  /* 64 バイトのかたまりの数 */

        for (i = 0; i < octs; i++) {
            dst[0] = src[0];
            dst[1] = src[1];
            dst[2] = src[2];
            dst[3] = src[3];
            dst[4] = src[4];
            dst[5] = src[5];
            dst[6] = src[6];
            dst[7] = src[7];
            dst += 8;
            src += 8;
        }
        for (i = octs * 8; i < words; i++) {
            dst[0] = src[0];
            dst++;
            src++;
        }
        for (i = words * 8; i < size; i++) {
            store[i] = sd_image_start[i];
        }
    }
    store_size = size;
    store_ready = 1;
    return 0;
}

static int ramdisk_read(struct blkdev *dev, uint64_t lba,
                        unsigned char *buf, uint32_t count)
{
    uint64_t off = lba * 512;
    uint64_t n = (uint64_t)count * 512;
    uint64_t i;

    (void)dev;
    if (ramdisk_prepare() != 0 || off + n > store_size) {
        return -1;
    }
    for (i = 0; i < n; i++) {
        buf[i] = store[off + i];
    }
    return 0;
}

static int ramdisk_write(struct blkdev *dev, uint64_t lba,
                         const unsigned char *buf, uint32_t count)
{
    uint64_t off = lba * 512;
    uint64_t n = (uint64_t)count * 512;
    uint64_t i;

    (void)dev;
    if (ramdisk_prepare() != 0 || off + n > store_size) {
        return -1;
    }
    for (i = 0; i < n; i++) {
        store[off + i] = buf[i];
    }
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

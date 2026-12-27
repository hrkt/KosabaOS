/* virtio_blk.c -- virt 用の virtio-blk ブロックデバイス
 *
 * QEMU の virtio-mmio に接続されたディスクイメージを
 * blkdev として出す (doc/qemu-net.md の /mnt/sd 相当)。
 * ホスト側のイメージファイルがそのまま /mnt/sd になるので、
 * ファイルの出し入れや永続化がホスト側で完結する。
 * 実機の SD (K210) と同じ blkdev の口に差す、virt 側の
 * もう一つの実物。デバイスが無いときは ramdisk.c の
 * RAM イメージにフォールバックする (test.sh の大半の
 * シナリオはドライブを付けずに走るため)。
 *
 * 対応する QEMU の付け方:
 *   -drive file=sd.img,format=raw,if=none,id=vblk0 \
 *   -device virtio-blk-device,drive=vblk0
 *
 * 実装の範囲:
 *   - virtio-mmio のスロット (0x10001000 から 8 個) を
 *     走査して DeviceID=2 (block) を探す
 *   - Version 1 (legacy) と 2 (1.0) の両方のキュー
 *     設定に対応する。リクエストの形 (3 連ディスク
 *     リプタ) は共通
 *   - キューは requestq (0 番) だけ、同時リクエストは
 *     1 本だけ (FAT ドライバが同期的に対話する前提)。
 *     完了は割り込みでなく used リングのポーリングで待つ
 *   - ディスクリプタに渡すアドレスは物理アドレス。
 *     virt は identity map で動くので、カーネル内の
 *     バッファは仮想アドレス = 物理アドレスで渡せる
 *     (kernel/boards/virt の前提。利用者は FAT の静的バッファ)
 */

#include <stdint.h>
#include "blkdev.h"
#include "klog.h"

struct blkdev *ramdisk_blkdev(void);

/* --- virtio-mmio レジスタ (オフセット) --- */
#define REG_MAGIC        0x00  /* "virt" (0x74726976) */
#define REG_VERSION      0x04  /* 1 = legacy, 2 = 1.0 */
#define REG_DEVICE_ID    0x08  /* 2 = block */
#define REG_DEV_FEATURES 0x10
#define REG_DEV_FEAT_SEL 0x14
#define REG_DRV_FEATURES 0x20
#define REG_DRV_FEAT_SEL 0x24
#define REG_GUEST_PAGESZ 0x28  /* legacy のみ */
#define REG_QUEUE_SEL    0x30
#define REG_QUEUE_NUMMAX 0x34
#define REG_QUEUE_NUM    0x38
#define REG_QUEUE_PFN    0x40  /* legacy のみ */
#define REG_QUEUE_READY  0x44  /* 1.0 のみ */
#define REG_QUEUE_NOTIFY 0x50
#define REG_STATUS       0x70
#define REG_QDESC_LOW    0x80  /* 1.0 のみ */
#define REG_QDESC_HIGH   0x84
#define REG_QAVAIL_LOW   0x90
#define REG_QAVAIL_HIGH  0x94
#define REG_QUSED_LOW    0xA0
#define REG_QUSED_HIGH   0xA4
#define REG_CONFIG       0x100 /* block: 先頭 8 バイトが容量 (セクタ数) */

#define VIRTIO_MAGIC 0x74726976u

/* Status ビット */
#define ST_ACKNOWLEDGE 1
#define ST_DRIVER      2
#define ST_DRIVER_OK   4
#define ST_FEATURES_OK 8
#define ST_FAILED      128

/* ディスクリプタのフラグ */
#define DESC_F_NEXT  1
#define DESC_F_WRITE 2  /* デバイスが書いてよい (読み取り方向) */

/* block リクエスト */
#define BLK_T_IN  0  /* デバイス → メモリ (blkdev の read) */
#define BLK_T_OUT 1  /* メモリ → デバイス (blkdev の write) */
#define BLK_S_OK  0

#define MMIO_BASE0 0x0a000000ULL
#define MMIO_STRIDE 0x200
#define MMIO_SLOTS 32
#define QUEUE_NUM 16

struct vring_desc {
    uint64_t addr;
    uint32_t len;
    uint16_t flags;
    uint16_t next;
};

struct vring_avail {
    uint16_t flags;
    uint16_t idx;
    uint16_t ring[QUEUE_NUM];
    uint16_t used_event;
};

struct vring_used_elem {
    uint32_t id;
    uint32_t len;
};

struct vring_used {
    uint16_t flags;
    uint16_t idx;
    struct vring_used_elem ring[QUEUE_NUM];
    uint16_t avail_event;
};

struct blk_req_hdr {
    uint32_t type;
    uint32_t reserved;
    uint64_t sector;
};

static volatile uint32_t *mmio;  /* 見つけたスロットの基底 */
static int vdev_version;         /* 1 = legacy, 2 = 1.0 */
static uint64_t vdev_blocks;     /* 総ブロック数 (512 バイト) */

/* 1.0 用のキュー実体 (アライメントは仕様の要求どおり) */
static struct vring_desc  q_desc[QUEUE_NUM] __attribute__((aligned(16)));
static struct vring_avail q_avail __attribute__((aligned(2)));
static struct vring_used  q_used __attribute__((aligned(4)));

/* legacy 用のキュー実体: desc + avail のあと 4096 境界に
 * used を置く 1 枚の領域 (vring の古典レイアウト) */
#define LEGACY_QBYTES 8192
static unsigned char q_legacy[LEGACY_QBYTES] __attribute__((aligned(4096)));
static struct vring_desc *l_desc;
static struct vring_avail *l_avail;
static struct vring_used *l_used;

static struct blk_req_hdr req_hdr;
static volatile unsigned char req_status;
static uint16_t avail_pos;  /* avail リングへ最後に入れた位置 */
static uint16_t used_pos;   /* used リングの消費済み位置 */
static int vdev_ready;

static uint32_t reg_read(uint32_t off)
{
    return mmio[off / 4];
}

static void reg_write(uint32_t off, uint32_t val)
{
    mmio[off / 4] = val;
}

static void fence_full(void)
{
    __asm__ volatile("dmb sy" ::: "memory");
}

/* デバイスを探して初期化する。成功 0 */
static int vdev_init(void)
{
    int slot;
    uint32_t status;
    uint32_t num_max;

    for (slot = 0; slot < MMIO_SLOTS; slot++) {
        volatile uint32_t *base = (volatile uint32_t *)(uintptr_t)(
            MMIO_BASE0 + (uint64_t)slot * MMIO_STRIDE);
        if (base[REG_MAGIC / 4] == VIRTIO_MAGIC &&
            base[REG_DEVICE_ID / 4] == 2) {
            mmio = base;
            break;
        }
    }
    if (mmio == 0) {
        return -1;
    }
    vdev_version = (int)reg_read(REG_VERSION);
    if (vdev_version != 1 && vdev_version != 2) {
        return -1;
    }

    /* リセット → ACKNOWLEDGE → DRIVER */
    reg_write(REG_STATUS, 0);
    while (reg_read(REG_STATUS) != 0) {
    }
    reg_write(REG_STATUS, ST_ACKNOWLEDGE);
    reg_write(REG_STATUS, ST_ACKNOWLEDGE | ST_DRIVER);

    /* 機能交渉: block の素のリクエストだけ使うので、デバ
     * イス側の機能は受けない。1.0 では VERSION_1 (bit 32)
     * だけを立てるのが約束 */
    reg_write(REG_DEV_FEAT_SEL, 0);
    (void)reg_read(REG_DEV_FEATURES);
    reg_write(REG_DRV_FEAT_SEL, 0);
    reg_write(REG_DRV_FEATURES, 0);
    if (vdev_version == 2) {
        reg_write(REG_DEV_FEAT_SEL, 1);
        (void)reg_read(REG_DEV_FEATURES);
        reg_write(REG_DRV_FEAT_SEL, 1);
        reg_write(REG_DRV_FEATURES, 1);  /* VIRTIO_F_VERSION_1 */
        status = reg_read(REG_STATUS) | ST_FEATURES_OK;
        reg_write(REG_STATUS, status);
        if ((reg_read(REG_STATUS) & ST_FEATURES_OK) == 0) {
            return -1;  /* 機能を拒否された */
        }
    }

    /* キュー 0 (requestq) の設定 */
    reg_write(REG_QUEUE_SEL, 0);
    num_max = reg_read(REG_QUEUE_NUMMAX);
    if (num_max == 0 || num_max > QUEUE_NUM) {
        if (num_max == 0) {
            return -1;
        }
        num_max = QUEUE_NUM;
    }
    reg_write(REG_QUEUE_NUM, num_max);
    if (vdev_version == 2) {
        reg_write(REG_QDESC_LOW, (uint32_t)(uintptr_t)q_desc);
        reg_write(REG_QDESC_HIGH, (uint32_t)((uintptr_t)q_desc >> 32));
        reg_write(REG_QAVAIL_LOW, (uint32_t)(uintptr_t)&q_avail);
        reg_write(REG_QAVAIL_HIGH, (uint32_t)((uintptr_t)&q_avail >> 32));
        reg_write(REG_QUSED_LOW, (uint32_t)(uintptr_t)&q_used);
        reg_write(REG_QUSED_HIGH, (uint32_t)((uintptr_t)&q_used >> 32));
        reg_write(REG_QUEUE_READY, 1);
    } else {
        /* legacy: 1 枚の領域に古典レイアウトで並べる。
         * used は desc + avail の後ろの 4096 境界 */
        uint64_t base = (uint64_t)(uintptr_t)q_legacy;
        uint64_t used_off = (uint64_t)(QUEUE_NUM * sizeof(struct vring_desc) +
                                       sizeof(struct vring_avail));
        used_off = (used_off + 4095) & ~4095ULL;
        l_desc = (struct vring_desc *)(uintptr_t)base;
        l_avail = (struct vring_avail *)(uintptr_t)(base +
                    QUEUE_NUM * sizeof(struct vring_desc));
        l_used = (struct vring_used *)(uintptr_t)(base + used_off);
        reg_write(REG_GUEST_PAGESZ, 4096);
        reg_write(REG_QUEUE_PFN, (uint32_t)(base / 4096));
    }

    reg_write(REG_STATUS, reg_read(REG_STATUS) | ST_DRIVER_OK);

    /* 容量は config の先頭 8 バイト (セクタ数 = 512 バイト
     * ブロック数と同じ) */
    {
        uint32_t lo = reg_read(REG_CONFIG);
        uint32_t hi = reg_read(REG_CONFIG + 4);
        vdev_blocks = ((uint64_t)hi << 32) | lo;
    }
    if (vdev_blocks == 0) {
        return -1;
    }
    avail_pos = 0;
    used_pos = 0;
    vdev_ready = 1;

    kputs("virtio-blk: mmio ");
    kput_hex((uint64_t)(uintptr_t)mmio);
    kputs(" version ");
    kput_dec((uint64_t)vdev_version);
    kputs(", ");
    kput_dec(vdev_blocks);
    kputs(" blocks\n");
    return 0;
}

/* 1 リクエストを同期的に流す。type は BLK_T_IN / BLK_T_OUT。
 * 成功 0、失敗は負数 */
static int vdev_xfer(uint32_t type, uint64_t lba,
                     unsigned char *buf, uint32_t count)
{
    struct vring_desc *desc;
    struct vring_avail *avail;
    struct vring_used *used;
    uint64_t spin;

    if (vdev_version == 2) {
        desc = q_desc;
        avail = &q_avail;
        used = &q_used;
    } else {
        desc = l_desc;
        avail = l_avail;
        used = l_used;
    }

    req_hdr.type = type;
    req_hdr.reserved = 0;
    req_hdr.sector = lba;
    req_status = 0xFF;

    desc[0].addr = (uint64_t)(uintptr_t)&req_hdr;
    desc[0].len = sizeof(req_hdr);
    desc[0].flags = DESC_F_NEXT;
    desc[0].next = 1;
    desc[1].addr = (uint64_t)(uintptr_t)buf;
    desc[1].len = count * 512;
    desc[1].flags = DESC_F_NEXT | (type == BLK_T_IN ? DESC_F_WRITE : 0);
    desc[1].next = 2;
    desc[2].addr = (uint64_t)(uintptr_t)&req_status;
    desc[2].len = 1;
    desc[2].flags = DESC_F_WRITE;
    desc[2].next = 0;

    fence_full();
    avail->ring[avail_pos % QUEUE_NUM] = 0;  /* 先頭ディスクリプタ */
    fence_full();
    avail_pos++;
    avail->idx = avail_pos;
    fence_full();
    if ((used->flags & 1) == 0) {  /* NO_NOTIFY でなければ知らせる */
        reg_write(REG_QUEUE_NOTIFY, 0);
    }

    /* 完了待ち (ポーリング)。デバイスが固まってもカーネル
     * ごと止まらないよう、上限つきで諦める */
    spin = 0;
    while (used->idx == used_pos) {
        if (++spin > 200000000ULL) {
            return -1;
        }
    }
    fence_full();
    used_pos++;
    if (req_status != BLK_S_OK) {
        return -1;
    }
    return 0;
}

static int vblk_read(struct blkdev *dev, uint64_t lba,
                     unsigned char *buf, uint32_t count)
{
    (void)dev;
    if (!vdev_ready || lba + count > vdev_blocks) {
        return -1;
    }
    return vdev_xfer(BLK_T_IN, lba, buf, count);
}

static int vblk_write(struct blkdev *dev, uint64_t lba,
                      const unsigned char *buf, uint32_t count)
{
    (void)dev;
    if (!vdev_ready || lba + count > vdev_blocks) {
        return -1;
    }
    /* blkdev の write は const だが、virtio の OUT では
     * デバイスは読むだけなのでそのまま渡せる */
    return vdev_xfer(BLK_T_OUT, lba, (unsigned char *)buf, count);
}

static struct blkdev vblk_dev = {
    "virtio-blk",
    0,  /* board_blkdev で容量から埋める */
    vblk_read,
    vblk_write,
};

extern int boot_has_virtio_mmio;

struct blkdev *board_blkdev(void)
{
    static int tried;

    if (!tried) {
        tried = 1;
        if (boot_has_virtio_mmio && vdev_init() == 0) {
            vblk_dev.block_count = vdev_blocks;
        }
    }
    if (vdev_ready) {
        return &vblk_dev;
    }
    return ramdisk_blkdev();
}

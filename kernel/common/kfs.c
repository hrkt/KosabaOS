/* kfs.c -- 独自ファイルシステム kfs の読み専用ドライバ
 * (doc/kosaba-fs-design.md 段0)。
 *
 * 置き場所は FAT 上の KOSABA.IMG で、fat.c の仮想 blkdev
 * 越しに読む。ドライバは置き場所を知らない。書き込み系の
 * 操作は操作表の欄を空にし、共通側が -1 にする (段1で
 * create / write 等を足す)。symlink は形式に欄があり
 * lookup はリンク自身を返すが、追跡と readlink は段2。
 * atime は形式に欄が無い (noatime 確定)。
 *
 * 形式バージョンはスーパーブロックの major / minor で、
 * 約束は kfs.h に書いた。知らない major や未知の
 * incompat フラグを持つイメージは付けない。
 */

#include <stdint.h>
#include "kfs.h"
#include "blkdev.h"
#include "fat.h"
#include "mem.h"
#include "klog.h"

/* スーパーブロック先頭 256 バイトの欄の位置 (make_kfs.py と共通) */
#define SB_MAGIC 0
#define SB_MAJOR 8
#define SB_MINOR 10
#define SB_HEADER_BYTES 12
#define SB_COMPAT 16
#define SB_RO_COMPAT 20
#define SB_INCOMPAT 24
#define SB_BLOCK_SIZE 28
#define SB_TOTAL_BLOCKS 32
#define SB_INODE_COUNT 36
#define SB_ROOT_INODE 40
#define SB_BBMAP_START 44
#define SB_BBMAP_BLOCKS 48
#define SB_IBMAP_START 52
#define SB_IBMAP_BLOCKS 56
#define SB_ITABLE_START 60
#define SB_ITABLE_BLOCKS 64
#define SB_LOG_START 68
#define SB_LOG_BLOCKS 72
#define SB_DATA_START 76
#define SB_CHECKSUM 144
#define SB_HEADER_SIZE 256

/* ドライバが知っている機能フラグ。当面どれも未定義なので 0。
 * 未知の incompat が立っていたら付けない */
#define KFS_KNOWN_COMPAT 0u
#define KFS_KNOWN_RO_COMPAT 0u
#define KFS_KNOWN_INCOMPAT 0u

/* inode 128 バイトの欄の位置 */
#define IN_MODE 0
#define IN_FLAGS 2
#define IN_UID 4
#define IN_GID 8
#define IN_NLINK 12
#define IN_SIZE 16
#define IN_BLOCKS 24
#define IN_MTIME_SEC 32
#define IN_DIRECT 72
#define IN_INDIRECT 104
#define IN_DOUBLE 108
#define KFS_DIRECT_COUNT 8
#define KFS_FAST_LINK_MAX 40  /* direct 欄の場所に収まる長さ */

/* ブロックキャッシュ。inode 表・目録・実行ファイルを繰り返し
 * 読むので、kfs 側に閉じて持つ (FAT と共通化しない判断は
 * 設計メモ 5 節)。読み専用なので書き戻しは無い。
 * 32 ブロック (128KB) は、/usr/bin/ls (約 92KB = 23 ブロック)
 * と inode・間接・目録が同時に入る大きさとして選んだ。
 * QEMU virt の計測では ls / が約 17.8ms から約 12.6ms になり、
 * 64 ブロック以上ではほぼ頭打ちだった。代償はカーネル BSS
 * +96KB で、K210 でもページプールに数 MB の余裕が残る */
#define KFS_CACHE_BLOCKS 32

struct kfs_volume {
    struct blkdev *dev;
    uint32_t total_blocks;
    uint32_t inode_count;
    uint32_t root_inode;
    uint32_t itable_start;
    uint32_t itable_blocks;
    uint16_t version_major;
    uint16_t version_minor;
    uint32_t cache_tag[KFS_CACHE_BLOCKS];  /* ブロック番号、0 = 空 */
    int cache_next;                        /* 巡回で置き換える先 */
    unsigned char cache[KFS_CACHE_BLOCKS][KFS_BLOCK_SIZE];
};

static struct kfs_volume kfs_vol;
static int kfs_mounted;

static uint16_t rd16(const unsigned char *p)
{
    return (uint16_t)(p[0] | (p[1] << 8));
}

static uint32_t rd32(const unsigned char *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static uint64_t rd64(const unsigned char *p)
{
    return (uint64_t)rd32(p) | ((uint64_t)rd32(p + 4) << 32);
}

/* CRC32 (IEEE)。生成側 (make_kfs.py) と同じ多項式 */
static uint32_t kfs_crc32(const unsigned char *p, uint32_t n)
{
    uint32_t crc = 0xFFFFFFFFu;
    uint32_t i;
    int k;

    for (i = 0; i < n; i++) {
        crc ^= p[i];
        for (k = 0; k < 8; k++) {
            crc = (crc >> 1) ^
                  (0xEDB88320u & (uint32_t)(-(int32_t)(crc & 1)));
        }
    }
    return crc ^ 0xFFFFFFFFu;
}

/* ブロックを読む。キャッシュにあればその写しを返す
 * (呼び出し側は書き換えないこと)。失敗は 0 */
static const unsigned char *kfs_block(struct kfs_volume *vol,
                                      uint32_t blk)
{
    int i, slot;

    if (blk == 0 || blk >= vol->total_blocks) {
        return 0;
    }
    for (i = 0; i < KFS_CACHE_BLOCKS; i++) {
        if (vol->cache_tag[i] == blk) {
            return vol->cache[i];
        }
    }
    slot = vol->cache_next;
    vol->cache_next = (vol->cache_next + 1) % KFS_CACHE_BLOCKS;
    if (vol->dev->read(vol->dev, (uint64_t)blk * 8, vol->cache[slot],
                       KFS_BLOCK_SIZE / 512) != 0) {
        vol->cache_tag[slot] = 0;
        return 0;
    }
    vol->cache_tag[slot] = blk;
    return vol->cache[slot];
}

/* inode を読んで vnode の写しへ入れる。成功 0、失敗 -1 */
static int kfs_read_inode(struct kfs_volume *vol, uint32_t ino,
                          struct vfs_vnode *out)
{
    const unsigned char *blk;
    const unsigned char *in;
    uint32_t per_block = KFS_BLOCK_SIZE / KFS_INODE_SIZE;
    uint32_t mode;

    if (ino == 0 || ino >= vol->inode_count) {
        return -1;
    }
    blk = kfs_block(vol, vol->itable_start + ino / per_block);
    if (blk == 0) {
        return -1;
    }
    in = blk + (ino % per_block) * KFS_INODE_SIZE;
    mode = rd16(in + IN_MODE);
    if (mode == 0) {
        return -1;  /* 空き inode */
    }
    out->mode = mode;
    switch (mode & 0170000) {
    case 0100000: out->type = VFS_TYPE_REG; break;
    case 0040000: out->type = VFS_TYPE_DIR; break;
    case 0120000: out->type = VFS_TYPE_LINK; break;
    default: return -1;
    }
    out->uid = rd32(in + IN_UID);
    out->gid = rd32(in + IN_GID);
    out->nlink = rd32(in + IN_NLINK);
    out->size = rd64(in + IN_SIZE);
    out->mtime = (uint64_t)rd64(in + IN_MTIME_SEC);
    out->mtime_valid = out->mtime != 0;
    out->ino = ino;
    out->blksize = KFS_BLOCK_SIZE;
    out->u.kfs_inode = ino;
    return 0;
}

/* ファイルの論理ブロック番号 -> 物理ブロック番号。
 * 穴は 0、範囲外・壊れていれば 0 (読みは 0 埋めになる) */
static uint32_t kfs_map_block(struct kfs_volume *vol, uint32_t ino,
                              uint64_t logical)
{
    const unsigned char *blk;
    const unsigned char *in;
    uint32_t per_block = KFS_BLOCK_SIZE / KFS_INODE_SIZE;
    uint32_t ptrs = KFS_BLOCK_SIZE / 4;
    uint32_t indirect;

    blk = kfs_block(vol, vol->itable_start + ino / per_block);
    if (blk == 0) {
        return 0;
    }
    in = blk + (ino % per_block) * KFS_INODE_SIZE;
    if (logical < KFS_DIRECT_COUNT) {
        return rd32(in + IN_DIRECT + logical * 4);
    }
    logical -= KFS_DIRECT_COUNT;
    if (logical < ptrs) {
        indirect = rd32(in + IN_INDIRECT);
        if (indirect == 0) {
            return 0;
        }
        blk = kfs_block(vol, indirect);
        return blk == 0 ? 0 : rd32(blk + logical * 4);
    }
    logical -= ptrs;
    if (logical >= (uint64_t)ptrs * ptrs) {
        return 0;
    }
    indirect = rd32(in + IN_DOUBLE);
    if (indirect == 0) {
        return 0;
    }
    blk = kfs_block(vol, indirect);
    if (blk == 0) {
        return 0;
    }
    indirect = rd32(blk + (logical / ptrs) * 4);
    if (indirect == 0) {
        return 0;
    }
    blk = kfs_block(vol, indirect);
    return blk == 0 ? 0 : rd32(blk + (logical % ptrs) * 4);
}

/* ディレクトリ inode の中から名前 (長さ len) を探す。
 * 見つかれば inode 番号、無ければ 0。名前はバイト列で
 * 大文字小文字を区別する (FAT との違い、syscalls.md) */
static uint32_t kfs_dir_find(struct kfs_volume *vol, uint32_t dir_ino,
                             const char *name, int len)
{
    struct vfs_vnode dir;
    uint64_t pos = 0;

    if (kfs_read_inode(vol, dir_ino, &dir) != 0 ||
        dir.type != VFS_TYPE_DIR) {
        return 0;
    }
    while (pos + 8 <= dir.size) {
        uint32_t blk_no = kfs_map_block(vol, dir_ino,
                                        pos / KFS_BLOCK_SIZE);
        const unsigned char *blk;
        const unsigned char *e;
        uint32_t ino;
        uint16_t rec_len;
        int name_len, i, same;

        if (blk_no == 0) {
            return 0;
        }
        blk = kfs_block(vol, blk_no);
        if (blk == 0) {
            return 0;
        }
        e = blk + (pos % KFS_BLOCK_SIZE);
        ino = rd32(e);
        rec_len = rd16(e + 4);
        name_len = e[6];
        if (rec_len < 8 || (rec_len & 7) != 0 ||
            pos + rec_len > dir.size ||
            8 + name_len > rec_len) {
            return 0;  /* 壊れた目録 */
        }
        if (ino != 0 && name_len == len) {
            same = 1;
            for (i = 0; i < len; i++) {
                if (e[8 + i] != (unsigned char)name[i]) {
                    same = 0;
                    break;
                }
            }
            if (same) {
                return ino;
            }
        }
        pos += rec_len;
    }
    return 0;
}

/* rel ("" = ルート、"bin/wm" 形) を引く。要素ごとに
 * ディレクトリを歩く。symlink は追跡せずリンク自身を返す
 * (追跡は段2で VFS 共通側へ) */
static int kfs_lookup(struct vfs_mount *mnt, const char *rel,
                      struct vfs_vnode *out)
{
    struct kfs_volume *vol = (struct kfs_volume *)mnt->volume;
    uint32_t ino;
    const char *p = rel;

    if (vol == 0 || !kfs_mounted) {
        return -1;
    }
    ino = vol->root_inode;
    while (*p != '\0') {
        const char *start = p;
        int len;
        while (*p != '\0' && *p != '/') {
            p++;
        }
        len = (int)(p - start);
        if (len == 0 || len > KFS_NAME_MAX) {
            return -1;
        }
        if (!(len == 1 && start[0] == '.')) {
            ino = kfs_dir_find(vol, ino, start, len);
            if (ino == 0) {
                return -1;
            }
        }
        while (*p == '/') {
            p++;
        }
    }
    out->mnt = mnt;
    return kfs_read_inode(vol, ino, out);
}

/* index 番目の子 ("." と ".." は飛ばす)。名前が 32 バイトに
 * 収まらない項は飛ばす (現行 readdir の口の上限。形式は
 * 255 バイトまで持てるが、広げるのは段1以降の判断) */
static int kfs_readdir(struct vfs_mount *mnt, const char *rel, int index,
                       char *name, int *type_out, uint32_t *mode_out)
{
    struct kfs_volume *vol = (struct kfs_volume *)mnt->volume;
    struct vfs_vnode dir;
    uint64_t pos = 0;
    int seen = 0;

    if (vol == 0 || !kfs_mounted || index < 0 ||
        kfs_lookup(mnt, rel, &dir) != 0 || dir.type != VFS_TYPE_DIR) {
        return -1;
    }
    while (pos + 8 <= dir.size) {
        uint32_t blk_no = kfs_map_block(vol, dir.u.kfs_inode,
                                        pos / KFS_BLOCK_SIZE);
        const unsigned char *blk;
        const unsigned char *e;
        uint32_t ino;
        uint16_t rec_len;
        int name_len, i;

        if (blk_no == 0) {
            return -1;
        }
        blk = kfs_block(vol, blk_no);
        if (blk == 0) {
            return -1;
        }
        e = blk + (pos % KFS_BLOCK_SIZE);
        ino = rd32(e);
        rec_len = rd16(e + 4);
        name_len = e[6];
        if (rec_len < 8 || (rec_len & 7) != 0 ||
            pos + rec_len > dir.size || 8 + name_len > rec_len) {
            return -1;
        }
        pos += rec_len;
        if (ino == 0 || name_len == 0 || name_len >= 32) {
            continue;
        }
        if (name_len == 1 && e[8] == '.') {
            continue;
        }
        if (name_len == 2 && e[8] == '.' && e[9] == '.') {
            continue;
        }
        if (seen != index) {
            seen++;
            continue;
        }
        for (i = 0; i < name_len; i++) {
            name[i] = (char)e[8 + i];
        }
        name[name_len] = '\0';
        switch (e[7]) {
        case KFS_DT_DIR: *type_out = VFS_TYPE_DIR; break;
        case KFS_DT_LINK: *type_out = VFS_TYPE_LINK; break;
        default: *type_out = VFS_TYPE_REG; break;
        }
        {
            struct vfs_vnode child;
            *mode_out = kfs_read_inode(vol, ino, &child) == 0
                            ? child.mode
                            : 0;
        }
        return 1;
    }
    return 0;
}

/* 位置を指定して読む。穴は 0 で埋める */
static uint64_t kfs_read(struct vfs_vnode *vn, uint64_t pos,
                         unsigned char *dst, uint64_t n)
{
    struct kfs_volume *vol = (struct kfs_volume *)vn->mnt->volume;
    uint64_t done = 0;

    if (vol == 0 || vn->type != VFS_TYPE_REG || pos >= vn->size) {
        return 0;
    }
    if (n > vn->size - pos) {
        n = vn->size - pos;
    }
    while (done < n) {
        uint64_t at = pos + done;
        uint32_t blk_no = kfs_map_block(vol, vn->u.kfs_inode,
                                        at / KFS_BLOCK_SIZE);
        uint64_t in = at % KFS_BLOCK_SIZE;
        uint64_t chunk = KFS_BLOCK_SIZE - in;
        const unsigned char *blk;

        if (chunk > n - done) {
            chunk = n - done;
        }
        if (blk_no == 0) {
            memset(dst + done, 0, chunk);  /* 穴 */
        } else {
            blk = kfs_block(vol, blk_no);
            if (blk == 0) {
                break;
            }
            memcpy(dst + done, blk + in, chunk);
        }
        done += chunk;
    }
    return done;
}

/* --- カーネル版 x fs 版の組み合わせ表 ------------------------------
 * 挙動は「カーネルが何版で、fs が何版か」の組み合わせで決める
 * (doc/kosaba-fs-design.md の互換表が正本で、ここはその写し)。
 * 行はカーネル版の範囲 (下限以上・上限未満) と fs 版の範囲で
 * 引き、当たった行の動作を取る。表に無い組み合わせは弾く。
 *
 * 現在の行 (段0):
 *   カーネル 0.3.x- : fs 1.0 以上 2.0 未満を読み専用で付ける
 *                     (未知 incompat フラグがあれば弾く)
 * 将来の行の例 (書き込みが入ったら足す):
 *   カーネル 0.4.x- : fs 1.0 を読み書き、fs 1.1+ は
 *                     ro_compat 次第で読み専用、fs 2.x は弾く
 * 古い fs (major 0) はどのカーネルでも弾き、作り直しを促す。
 * 新しい major は、古いカーネルでは弾いて更新を促す */

enum kfs_compat_action {
    KFS_ACT_REJECT = 0,     /* 付けない */
    KFS_ACT_MOUNT_RO = 1,   /* 読み専用で付ける */
    /* KFS_ACT_MOUNT_RW は書き込み段で足す */
};

struct kfs_compat_row {
    uint16_t kernel_min[3];  /* このカーネル版以上 */
    uint16_t kernel_max[3];  /* このカーネル版未満 (0,0,0 = 上限なし) */
    uint16_t fs_major;       /* 対象の fs major */
    uint16_t fs_minor_min;   /* fs minor の下限 */
    uint16_t fs_minor_max;   /* fs minor の上限 (含む、0xFFFF = なし) */
    int action;
};

static const struct kfs_compat_row kfs_compat_table[] = {
    /* カーネル 0.3.0 以降、fs 1.x は読み専用 (段0) */
    { { 0, 3, 0 }, { 0, 0, 0 }, 1, 0, 0xFFFF, KFS_ACT_MOUNT_RO },
};

static int version_cmp(const uint16_t a[3], const uint16_t b[3])
{
    int i;
    for (i = 0; i < 3; i++) {
        if (a[i] != b[i]) {
            return a[i] < b[i] ? -1 : 1;
        }
    }
    return 0;
}

/* 組み合わせ表で動作を決める。未知 incompat フラグは
 * 表の動作によらず弾く (形式の約束) */
static int kfs_compat_decide(uint16_t fs_major, uint16_t fs_minor,
                             uint32_t incompat)
{
    uint16_t kernel[3];
    unsigned int i;

    if ((incompat & ~KFS_KNOWN_INCOMPAT) != 0) {
        return KFS_ACT_REJECT;
    }
    kernel[0] = KOSABA_KERNEL_MAJOR;
    kernel[1] = KOSABA_KERNEL_MINOR;
    kernel[2] = KOSABA_KERNEL_PATCH;
    for (i = 0; i < sizeof(kfs_compat_table) /
                        sizeof(kfs_compat_table[0]); i++) {
        const struct kfs_compat_row *row = &kfs_compat_table[i];
        if (fs_major != row->fs_major ||
            fs_minor < row->fs_minor_min ||
            fs_minor > row->fs_minor_max) {
            continue;
        }
        if (version_cmp(kernel, row->kernel_min) < 0) {
            continue;
        }
        if (!(row->kernel_max[0] == 0 && row->kernel_max[1] == 0 &&
              row->kernel_max[2] == 0) &&
            version_cmp(kernel, row->kernel_max) >= 0) {
            continue;
        }
        return row->action;
    }
    return KFS_ACT_REJECT;
}

/* スーパーブロック 1 ブロック分の検査。通れば vol へ写す */
static int kfs_parse_super(struct kfs_volume *vol,
                           const unsigned char *sb, uint64_t img_size)
{
    unsigned char head[SB_HEADER_SIZE];
    uint32_t total, itable_start, itable_blocks, data_start;
    int i;

    if (sb[0] != 'K' || sb[1] != 'F' || sb[2] != 'S' || sb[3] != '1') {
        return -1;
    }
    for (i = 4; i < 8; i++) {
        if (sb[i] != 0) {
            return -1;
        }
    }
    if (rd16(sb + SB_HEADER_BYTES) < SB_HEADER_SIZE ||
        rd32(sb + SB_BLOCK_SIZE) != KFS_BLOCK_SIZE) {
        return -1;
    }
    memcpy(head, sb, SB_HEADER_SIZE);
    head[SB_CHECKSUM] = head[SB_CHECKSUM + 1] =
        head[SB_CHECKSUM + 2] = head[SB_CHECKSUM + 3] = 0;
    if (kfs_crc32(head, SB_HEADER_SIZE) != rd32(sb + SB_CHECKSUM)) {
        return -1;
    }
    total = rd32(sb + SB_TOTAL_BLOCKS);
    itable_start = rd32(sb + SB_ITABLE_START);
    itable_blocks = rd32(sb + SB_ITABLE_BLOCKS);
    data_start = rd32(sb + SB_DATA_START);
    if (total < 16 || (uint64_t)total * KFS_BLOCK_SIZE > img_size ||
        rd32(sb + SB_INODE_COUNT) < 2 ||
        rd32(sb + SB_ROOT_INODE) == 0 ||
        rd32(sb + SB_ROOT_INODE) >= rd32(sb + SB_INODE_COUNT) ||
        itable_start < 3 || itable_blocks == 0 ||
        itable_start + itable_blocks > total ||
        data_start <= itable_start || data_start >= total ||
        rd32(sb + SB_BBMAP_START) < 3 ||
        rd32(sb + SB_BBMAP_START) + rd32(sb + SB_BBMAP_BLOCKS) > total ||
        rd32(sb + SB_IBMAP_START) < 3 ||
        rd32(sb + SB_IBMAP_START) + rd32(sb + SB_IBMAP_BLOCKS) > total ||
        rd32(sb + SB_LOG_START) + rd32(sb + SB_LOG_BLOCKS) > total) {
        return -1;
    }
    vol->total_blocks = total;
    vol->inode_count = rd32(sb + SB_INODE_COUNT);
    vol->root_inode = rd32(sb + SB_ROOT_INODE);
    vol->itable_start = itable_start;
    vol->itable_blocks = itable_blocks;
    vol->version_major = rd16(sb + SB_MAJOR);
    vol->version_minor = rd16(sb + SB_MINOR);
    return kfs_compat_decide(vol->version_major, vol->version_minor,
                             rd32(sb + SB_INCOMPAT)) ==
                   KFS_ACT_MOUNT_RO
               ? 0
               : -1;
}

static void klog_u32(uint32_t v)
{
    char buf[12];
    int n = 0;
    if (v == 0) {
        kputc('0');
        return;
    }
    while (v != 0) {
        buf[n++] = (char)('0' + v % 10);
        v /= 10;
    }
    while (n > 0) {
        kputc(buf[--n]);
    }
}

int kfs_try_mount_usr(struct vfs_mount *mnt)
{
    struct blkdev *dev;
    uint64_t img_size;
    unsigned char sb[KFS_BLOCK_SIZE];
    int r, i;
    struct vfs_vnode root;

    if (kfs_mounted) {
        mnt->volume = &kfs_vol;
        return 1;
    }
    r = fat_image_blkdev("KOSABA.IMG", &dev, &img_size);
    if (r != 0) {
        return r == 1 ? 0 : -1;  /* 無い / あるが使えない */
    }
    if (img_size < 16 * KFS_BLOCK_SIZE) {
        return -1;
    }
    memset(&kfs_vol, 0, sizeof(kfs_vol));
    kfs_vol.dev = dev;
    /* 主 (ブロック 1) が壊れていれば写し (ブロック 2、
     * 最後のブロック) を試す。読み専用なので救えるだけ救う */
    r = -1;
    {
        uint32_t candidates[3];
        candidates[0] = 1;
        candidates[1] = 2;
        candidates[2] = (uint32_t)(img_size / KFS_BLOCK_SIZE) - 1;
        for (i = 0; i < 3 && r != 0; i++) {
            if (dev->read(dev, (uint64_t)candidates[i] * 8, sb,
                          KFS_BLOCK_SIZE / 512) == 0) {
                r = kfs_parse_super(&kfs_vol, sb, img_size);
            }
        }
    }
    if (r != 0) {
        kputs("[kfs] KOSABA.IMG rejected (kernel ");
        klog_u32(KOSABA_KERNEL_MAJOR);
        kputc('.');
        klog_u32(KOSABA_KERNEL_MINOR);
        kputc('.');
        klog_u32(KOSABA_KERNEL_PATCH);
        kputs(", fs ");
        klog_u32(kfs_vol.version_major);
        kputc('.');
        klog_u32(kfs_vol.version_minor);
        kputs(")\n");
        return -1;
    }
    kfs_mounted = 1;
    mnt->volume = &kfs_vol;
    if (kfs_read_inode(&kfs_vol, kfs_vol.root_inode, &root) != 0 ||
        root.type != VFS_TYPE_DIR) {
        kfs_mounted = 0;
        mnt->volume = 0;
        return -1;
    }
    kputs("[kfs] /usr mounted (kfs ");
    klog_u32(kfs_vol.version_major);
    kputc('.');
    klog_u32(kfs_vol.version_minor);
    kputs(", readonly, kernel ");
    klog_u32(KOSABA_KERNEL_MAJOR);
    kputc('.');
    klog_u32(KOSABA_KERNEL_MINOR);
    kputc('.');
    klog_u32(KOSABA_KERNEL_PATCH);
    kputs(")\n");
    return 1;
}

const struct vfs_ops kfs_ops = {
    "kfs",
    kfs_lookup,
    kfs_readdir,
    0,  /* create: 読み専用 (段1) */
    0,  /* unlink */
    0,  /* mkdir */
    0,  /* rmdir */
    0,  /* chmod */
    kfs_read,
    0,  /* write */
    0,  /* sync: 読み専用なので確定するものが無い */
    0,  /* truncate: 読み専用 */
};

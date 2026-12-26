#ifndef KOSABAOS_PATH_H
#define KOSABAOS_PATH_H

#include <stdint.h>

struct vfs_vnode;

/* path.h -- パス解決・正規化・名前空間保護・stat 組み立て
 *
 * FS 再設計 段4 のパス正規化、名前空間の幹 (/mnt, /tmp) と
 * マウント中 kfs イメージの保護、および stat (64/65) の
 * カーネル固定レイアウト (64 バイト) を担う。
 */

#define PATH_MAX 128

#define KSTAT_SIZE 64
#define KSTAT_S_IFREG 0100000
#define KSTAT_S_IFDIR 0040000
#define KSTAT_S_IFCHR 0020000
#define KSTAT_S_IFIFO 0010000
#define KSTAT_FLAG_MTIME 1  /* flags ビット 0 = 更新時刻が有効 */

#define KSTAT_DEV_DEV 2
#define KSTAT_DEV_PIPE 4

struct kstat {
    uint32_t size;      /* 構造体の大きさ (64) */
    uint32_t mode;      /* 種類ビット + 9 ビット */
    uint64_t file_size;
    uint64_t mtime;     /* epoch 秒 (0 = 不明) */
    uint64_t ino;       /* inode 相当 */
    uint32_t dev;       /* デバイス番号 (ボリューム単位) */
    uint32_t nlink;
    uint32_t blksize;
    uint32_t flags;
    uint32_t reserved[4];
};

int str_eq(const char *a, const char *b);
int resolve_path(const char *in, char *out);
void parent_abs(const char *abs, char *out);

int is_trunk(const char *abs);
int is_mnt_child(const char *abs);
int is_kfs_image_abs(const char *abs);

void kstat_init(struct kstat *st, uint32_t mode, uint32_t dev);
void kstat_device(struct kstat *st, int dev_id);
void kstat_from_vnode(struct kstat *st, const struct vfs_vnode *vn);
int stat_of_abs(const char *abs, struct kstat *st);
long mode_of_abs(const char *abs);

#endif

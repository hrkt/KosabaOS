#ifndef KOSABAOS_VFS_H
#define KOSABAOS_VFS_H

#include <stdint.h>
#include "fs.h"
#include "fat.h"

/* VFS 相当の薄い骨格 (doc/kosaba-fs-design.md 5 節、kfs 段0)。
 * 共通化するのは 3 つだけ:
 *   1. マウントの実体 (点 + 操作表 + ボリューム)
 *   2. パスを引いた結果の共通表現 (vnode)
 *   3. FS ごとの操作表
 * syscall 側は「パス解決 -> マウントと vnode を得る ->
 * 操作表を呼ぶ」の 1 本道になる。対応しない操作は表の欄を
 * 空にし、共通側が -1 にする (読み専用 kfs の書き込み等)。
 * mount syscall は当面無く、表は固定である。 */

#define VFS_PATH_MAX 128

/* vnode の種類。mode の種類ビットと対応する */
#define VFS_TYPE_REG 1
#define VFS_TYPE_DIR 2
#define VFS_TYPE_CHR 3
#define VFS_TYPE_LINK 4

/* マウントの旗 */
#define VFS_MNT_RDONLY 1

struct vfs_mount;
struct vfs_vnode;
struct vfs_ops;

/* パスを引いた結果。相手によらない写し (種類・モード・
 * 大きさ・時刻・所有者) と、相手内での識別子を持つ。
 * 開いているファイルについては、trap.c のファイル実体が
 * この写しを 1 つだけ持ち (doc/file-lock-design.md 2 節)、
 * 大きさと FAT の書き込み状態 (dirty 等) は実体の中で
 * 共有される。lookup の結果は実体を作る材料か、
 * stat 等の照会用の写しである */
struct vfs_vnode {
    struct vfs_mount *mnt;
    int type;              /* VFS_TYPE_* */
    uint32_t mode;         /* 種類ビット + 07777 */
    uint64_t size;
    uint64_t ino;          /* 相手内での識別子 (inode 相当) */
    uint32_t uid;
    uint32_t gid;
    uint32_t nlink;
    uint64_t mtime;        /* epoch 秒 (mtime_valid が 0 なら不明) */
    int mtime_valid;
    uint32_t blksize;
    union {
        struct fs_file *ram;   /* RAM FS の表の項 (ルートは 0) */
        struct fat_file fat;   /* FAT の開いた状態 */
        uint32_t kfs_inode;    /* kfs の inode 番号 */
        int dev;               /* /dev の DEV_* (trap.c と共通の値) */
    } u;
};

/* FS ごとの操作表。rel はマウント点を取り除いた相対パス
 * (FAT は基点込みのボリューム内パス、RAM は先頭 '/' 無し、
 * kfs / dev は点からの相対。点自身は "" か基点そのもの)。
 * lookup は rel 全体を相手が引く形を当面残す (要素歩行と
 * symlink 追跡は段2で共通側へ寄せる) */
struct vfs_ops {
    const char *name;
    int (*lookup)(struct vfs_mount *mnt, const char *rel,
                  struct vfs_vnode *out);
    /* index 番目の子。name は 32 バイト。戻り値 1 = あり、
     * 0 = 終わり、-1 = ディレクトリが無い。type_out は
     * VFS_TYPE_*、mode_out はモード (実行ビット判定用) */
    int (*readdir)(struct vfs_mount *mnt, const char *rel, int index,
                   char *name, int *type_out, uint32_t *mode_out);
    /* append = 0 は切り捨て、1 は中身を保って開く。
     * mode は新規作成のときだけ使う (RAM FS の実モード。
     * FAT は受け取るだけ)。既存の mode は変えない */
    int (*create)(struct vfs_mount *mnt, const char *rel, int append,
                  uint32_t mode, struct vfs_vnode *out);
    int (*unlink)(struct vfs_mount *mnt, const char *rel);
    int (*mkdir)(struct vfs_mount *mnt, const char *rel);
    int (*rmdir)(struct vfs_mount *mnt, const char *rel);
    int (*chmod)(struct vfs_mount *mnt, const char *rel, uint32_t mode);
    uint64_t (*read)(struct vfs_vnode *vn, uint64_t pos,
                     unsigned char *dst, uint64_t n);
    uint64_t (*write)(struct vfs_vnode *vn, uint64_t pos,
                      const unsigned char *src, uint64_t n);
    /* 書き込みの確定 (fsync 88 と close 時の締めの共通
     * 経路。FAT の目録書き戻し)。無ければ確定するものが
     * 無いとして成功扱い (RAM FS / 読み専用 kfs) */
    int (*sync)(struct vfs_vnode *vn);
    /* 長さの伸縮 (ftruncate 89)。成功 0、失敗 -1、
     * 容量不足 -2。無ければ書き込み不可の相手 */
    int (*truncate)(struct vfs_vnode *vn, uint64_t length);
};

struct vfs_mount {
    const char *point;          /* "/usr" 等。"/" は RAM FS */
    const struct vfs_ops *ops;
    const char *base;           /* FAT の基点 ("" / "ETC" / "KOSABA") */
    int flags;                  /* VFS_MNT_* */
    uint32_t dev;               /* stat のデバイス番号 */
    void *volume;               /* 相手の状態 (kfs のボリューム等) */
};

/* classify の結果。rel は操作表へ渡す相対パス */
struct vfs_classified {
    struct vfs_mount *mnt;
    char rel[VFS_PATH_MAX + 16];
    int is_point;  /* パスがマウント点自身か */
};

extern struct vfs_mount vfs_mounts[];
#define VFS_MOUNT_COUNT 5

/* 正規化済み絶対パスをマウント表で振り分ける */
void vfs_classify(const char *abs, struct vfs_classified *c);

/* 絶対パスを引く。成功 0、無ければ -1。
 * /usr は初回に kfs イメージの有無で付け先が決まる
 * (KOSABA.IMG があれば kfs、無ければ従来の FAT KOSABA/) */
int vfs_lookup_abs(const char *abs, struct vfs_vnode *out);

/* 分類済みの相対パスを引く */
int vfs_lookup_rel(struct vfs_classified *c, struct vfs_vnode *out);

/* /usr が kfs で付いているか (KOSABA.IMG の保護判定用)。
 * まだ決まっていなければ決めてから答える */
int vfs_usr_is_kfs(void);

/* vnode 同士が同じ実体か (開いているファイルの点検用)。
 * 同じマウントで ino が一致し、ino が 0 でないこと */
int vfs_same_file(const struct vfs_vnode *a, const struct vfs_vnode *b);

#endif

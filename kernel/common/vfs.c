/* vfs.c -- VFS 相当の薄い骨格 (doc/kosaba-fs-design.md 5 節)。
 * マウント表・振り分け (classify) と、RAM FS / FAT / /dev の
 * 操作表への載せ替え。kfs の操作表は kfs.c にある。
 * 振る舞いは載せ替え前と変えないことが段0の条件で、
 * 既存シナリオがその確認になる。 */

#include <stdint.h>
#include "vfs.h"
#include "kfs.h"
#include "mem.h"

/* デバイスファイルの実体 (doc/dev-design.md 段1)。
 * 値は trap.c の DEV_* と共通 (fd の dev 欄に入る) */
#define DEV_CONSOLE 0
#define DEV_NULL 1
#define DEV_ZERO 2

static const struct {
    const char *name;
    int id;
} dev_table[] = {
    { "console", DEV_CONSOLE },
    { "null", DEV_NULL },
    { "zero", DEV_ZERO },
};
#define DEV_COUNT 3

static int str_eq(const char *a, const char *b)
{
    int i = 0;
    while (a[i] != '\0' && b[i] != '\0') {
        if (a[i] != b[i]) {
            return 0;
        }
        i++;
    }
    return a[i] == b[i];
}

static void vnode_init(struct vfs_mount *mnt, struct vfs_vnode *out,
                       int type, uint32_t mode)
{
    memset(out, 0, sizeof(*out));
    out->mnt = mnt;
    out->type = type;
    out->mode = mode;
    out->nlink = type == VFS_TYPE_DIR ? 2 : 1;
    out->blksize = 4096;
}

/* --- RAM FS の操作表 ------------------------------------------------ */

static int ram_lookup(struct vfs_mount *mnt, const char *rel,
                      struct vfs_vnode *out)
{
    struct fs_file *f;
    int idx;

    if (rel[0] == '\0') {
        vnode_init(mnt, out, VFS_TYPE_DIR, 0040000 | FS_MODE_DIR);
        out->ino = 1;
        out->u.ram = 0;
        return 0;
    }
    f = fs_find(rel);
    if (f == 0) {
        return -1;
    }
    vnode_init(mnt, out,
               f->is_dir ? VFS_TYPE_DIR : VFS_TYPE_REG,
               (f->is_dir ? 0040000 : 0100000) | (f->mode & 0777));
    out->size = f->is_dir ? 0 : f->size;
    idx = fs_index(f);
    out->ino = idx >= 0 ? (uint64_t)idx + 2 : 0;
    out->u.ram = f;
    return 0;
}

static int ram_readdir(struct vfs_mount *mnt, const char *rel, int index,
                       char *name, int *type_out, uint32_t *mode_out)
{
    int is_dir = 0;
    (void)mnt;
    if (!fs_is_dir(rel)) {
        return -1;
    }
    if (fs_child(rel, index, name, 32, &is_dir) != 1) {
        return 0;
    }
    *type_out = is_dir ? VFS_TYPE_DIR : VFS_TYPE_REG;
    *mode_out = fs_child_mode(rel, index);
    return 1;
}

static int ram_create(struct vfs_mount *mnt, const char *rel, int append,
                      uint32_t mode, struct vfs_vnode *out)
{
    int existed = fs_find(rel) != 0;
    struct fs_file *f = fs_create(rel, append);
    if (f == 0) {
        return -1;
    }
    if (!existed) {
        f->mode = mode & 0777;  /* 新規作成の mode (open_ex 86) */
    }
    return ram_lookup(mnt, rel, out);
}

static int ram_unlink(struct vfs_mount *mnt, const char *rel)
{
    (void)mnt;
    return fs_unlink(rel);
}

static int ram_mkdir(struct vfs_mount *mnt, const char *rel)
{
    (void)mnt;
    return fs_mkdir(rel);
}

static int ram_rmdir(struct vfs_mount *mnt, const char *rel)
{
    (void)mnt;
    return fs_rmdir(rel);
}

static int ram_chmod(struct vfs_mount *mnt, const char *rel,
                     uint32_t mode)
{
    struct fs_file *f;
    (void)mnt;
    f = fs_find(rel);
    if (f == 0) {
        return -1;
    }
    f->mode = mode;
    return 0;
}

static uint64_t ram_read(struct vfs_vnode *vn, uint64_t pos,
                         unsigned char *dst, uint64_t n)
{
    if (vn->u.ram == 0) {
        return 0;
    }
    return fs_read_at(vn->u.ram, pos, dst, n);
}

static uint64_t ram_write(struct vfs_vnode *vn, uint64_t pos,
                          const unsigned char *src, uint64_t n)
{
    uint64_t w;
    if (vn->u.ram == 0) {
        return 0;
    }
    w = fs_write_at(vn->u.ram, pos, src, n);
    vn->size = vn->u.ram->size;
    return w;
}

static int ram_truncate_op(struct vfs_vnode *vn, uint64_t length)
{
    int r;
    if (vn->u.ram == 0) {
        return -1;
    }
    r = fs_truncate(vn->u.ram, length);
    vn->size = vn->u.ram->size;
    return r;
}

static const struct vfs_ops ram_ops = {
    "ram", ram_lookup, ram_readdir, ram_create, ram_unlink,
    ram_mkdir, ram_rmdir, ram_chmod, ram_read, ram_write,
    0 /* sync: 揮発なので確定するものが無い */, ram_truncate_op,
};

/* --- FAT の操作表 --------------------------------------------------- */

static int fat_lookup_op(struct vfs_mount *mnt, const char *rel,
                         struct vfs_vnode *out)
{
    struct fat_stat_info fi;

    if (fat_stat_info(rel, &fi) != 0) {
        return -1;
    }
    vnode_init(mnt, out,
               fi.is_dir ? VFS_TYPE_DIR : VFS_TYPE_REG,
               fi.is_dir ? 0040000 | FS_MODE_DIR
                         : 0100000 | (fi.is_exec ? FS_MODE_EXEC
                                                 : FS_MODE_FILE));
    out->size = fi.size;
    out->ino = fi.ino;
    out->mtime = fi.mtime;
    out->mtime_valid = fi.mtime_valid;
    out->blksize = fi.blksize;
    if (!fi.is_dir) {
        if (fat_find(rel, &out->u.fat) != 0) {
            return -1;
        }
    }
    return 0;
}

static int fat_readdir_op(struct vfs_mount *mnt, const char *rel,
                          int index, char *name, int *type_out,
                          uint32_t *mode_out)
{
    uint64_t sz;
    int is_dir = 0, is_exec = 0, r;
    (void)mnt;
    r = fat_list(rel, index, name, &sz, &is_dir, &is_exec);
    if (r <= 0) {
        return r;
    }
    *type_out = is_dir ? VFS_TYPE_DIR : VFS_TYPE_REG;
    *mode_out = is_dir ? FS_MODE_DIR
                       : (is_exec ? FS_MODE_EXEC : FS_MODE_FILE);
    return 1;
}

static int fat_create_op(struct vfs_mount *mnt, const char *rel,
                         int append, uint32_t mode,
                         struct vfs_vnode *out)
{
    struct fat_file fat;
    (void)mode;  /* FAT にモードは無い (.ELF 判定のまま) */
    if (fat_create(rel, &fat, append) != 0) {
        return -1;
    }
    vnode_init(mnt, out, VFS_TYPE_REG, 0100000 | FS_MODE_FILE);
    out->size = fat.size;
    out->mtime = fat.mtime;
    out->mtime_valid = fat.mtime_valid;
    out->blksize = fat_blksize();
    if (fat.has_dir) {
        out->ino = ((uint64_t)fat.dir_cluster << 32) |
                   (fat.dir_off / 32 + 1);
    }
    out->u.fat = fat;
    return 0;
}

static int fat_unlink_op(struct vfs_mount *mnt, const char *rel)
{
    (void)mnt;
    return fat_unlink(rel);
}

static int fat_mkdir_op(struct vfs_mount *mnt, const char *rel)
{
    (void)mnt;
    return fat_mkdir(rel);
}

static int fat_rmdir_op(struct vfs_mount *mnt, const char *rel)
{
    (void)mnt;
    return fat_rmdir(rel);
}

static uint64_t fat_read_op(struct vfs_vnode *vn, uint64_t pos,
                            unsigned char *dst, uint64_t n)
{
    return fat_read_at(&vn->u.fat, pos, dst, n);
}

static uint64_t fat_write_op(struct vfs_vnode *vn, uint64_t pos,
                             const unsigned char *src, uint64_t n)
{
    uint64_t w = fat_write_at(&vn->u.fat, pos, src, n);
    vn->size = vn->u.fat.size;
    return w;
}

static int fat_sync_op(struct vfs_vnode *vn)
{
    return fat_close_write(&vn->u.fat);
}

static int fat_truncate_op(struct vfs_vnode *vn, uint64_t length)
{
    int r = fat_truncate(&vn->u.fat, length);
    vn->size = vn->u.fat.size;
    return r;
}

static const struct vfs_ops fat_ops = {
    "fat", fat_lookup_op, fat_readdir_op, fat_create_op, fat_unlink_op,
    fat_mkdir_op, fat_rmdir_op, 0 /* chmod は無い */, fat_read_op,
    fat_write_op, fat_sync_op, fat_truncate_op,
};

/* --- /dev の操作表 -------------------------------------------------- */

static int dev_lookup_op(struct vfs_mount *mnt, const char *rel,
                         struct vfs_vnode *out)
{
    int i;
    if (rel[0] == '\0') {
        vnode_init(mnt, out, VFS_TYPE_DIR, 0040000 | FS_MODE_DIR);
        out->ino = DEV_COUNT + 1;
        out->u.dev = -1;
        return 0;
    }
    for (i = 0; i < DEV_COUNT; i++) {
        if (str_eq(rel, dev_table[i].name)) {
            vnode_init(mnt, out, VFS_TYPE_CHR, 0020000 | 0666);
            out->ino = (uint64_t)dev_table[i].id + 1;
            out->blksize = 1;
            out->u.dev = dev_table[i].id;
            return 0;
        }
    }
    return -1;
}

static int dev_readdir_op(struct vfs_mount *mnt, const char *rel,
                          int index, char *name, int *type_out,
                          uint32_t *mode_out)
{
    int i;
    (void)mnt;
    if (rel[0] != '\0') {
        return -1;
    }
    if (index < 0 || index >= DEV_COUNT) {
        return 0;
    }
    for (i = 0; dev_table[index].name[i] != '\0'; i++) {
        name[i] = dev_table[index].name[i];
    }
    name[i] = '\0';
    *type_out = VFS_TYPE_CHR;
    *mode_out = 0666;
    return 1;
}

static const struct vfs_ops dev_ops = {
    "dev", dev_lookup_op, dev_readdir_op, 0, 0, 0, 0, 0, 0, 0, 0, 0,
};

/* --- マウント表 -----------------------------------------------------
 * 名前空間の形は doc/namespace-design.md。/usr は初回アクセスで
 * 付け先が決まる: KOSABA.IMG があれば kfs (読み専用)、
 * 無ければ従来の FAT KOSABA/ (旧カードの互換)、あるが
 * 壊れている・版が合わなければ付けない (点だけ見える)。
 * デバイス番号は stat の値で、kfs は 5 (設計メモ 3 節) */

#define VFS_DEV_RAM 1
#define VFS_DEV_DEV 2
#define VFS_DEV_FAT 3
#define VFS_DEV_KFS 5

struct vfs_mount vfs_mounts[VFS_MOUNT_COUNT] = {
    { "/",       &ram_ops, 0,        0,              VFS_DEV_RAM, 0 },
    { "/dev",    &dev_ops, 0,        0,              VFS_DEV_DEV, 0 },
    { "/etc",    &fat_ops, "ETC",    0,              VFS_DEV_FAT, 0 },
    { "/mnt/sd", &fat_ops, "",       0,              VFS_DEV_FAT, 0 },
    { "/usr",    &kfs_ops, 0,        VFS_MNT_RDONLY, VFS_DEV_KFS, 0 },
};
#define USR_MOUNT_INDEX 4

/* /usr の付け先の決定状態: 0 = 未決定、1 = kfs、
 * 2 = FAT へ落とした、3 = 付けない (イメージ不良) */
static int usr_state;

static void vfs_resolve_usr(void)
{
    struct vfs_mount *mnt = &vfs_mounts[USR_MOUNT_INDEX];
    int r;

    if (usr_state != 0) {
        return;
    }
    r = kfs_try_mount_usr(mnt);
    if (r == 1) {
        usr_state = 1;
    } else if (r == 0) {
        /* KOSABA.IMG が無い旧カード: 従来の FAT KOSABA/ へ。
         * メディア自体が無い場合もここに来るが、その場合は
         * 次のアクセスで決め直せるよう未決定のままにする
         * (カードを挿したら付く)。fat_ensure_mounted が
         * 成功している時だけ確定する */
        if (fat_ensure_mounted() == 0) {
            mnt->ops = &fat_ops;
            mnt->base = "KOSABA";
            mnt->flags = 0;
            mnt->dev = VFS_DEV_FAT;
            usr_state = 2;
        }
    } else {
        usr_state = 3;  /* イメージ不良: /usr は点だけ見せる */
    }
}

int vfs_usr_is_kfs(void)
{
    vfs_resolve_usr();
    return usr_state == 1;
}

void vfs_classify(const char *abs, struct vfs_classified *c)
{
    struct vfs_mount *best = &vfs_mounts[0];
    int best_len = 1;  /* "/" の長さ */
    int i, n = 0;
    const char *rest;

    for (i = 1; i < VFS_MOUNT_COUNT; i++) {
        const char *point = vfs_mounts[i].point;
        int len = 0, same = 1, k;
        while (point[len] != '\0') {
            len++;
        }
        for (k = 0; k < len; k++) {
            if (abs[k] != point[k]) {
                same = 0;
                break;
            }
        }
        if (same && (abs[len] == '\0' || abs[len] == '/') &&
            len > best_len) {
            best = &vfs_mounts[i];
            best_len = len;
        }
    }
    c->mnt = best;
    c->is_point = (abs[best_len] == '\0');
    rest = c->is_point ? "" : abs + best_len + 1;
    if (best == &vfs_mounts[USR_MOUNT_INDEX]) {
        vfs_resolve_usr();
    }
    if (best->ops == &fat_ops && best->base != 0) {
        const char *base = best->base;
        while (base[n] != '\0') {
            c->rel[n] = base[n];
            n++;
        }
        if (rest[0] != '\0') {
            if (n > 0) {
                c->rel[n++] = '/';
            }
            for (i = 0; rest[i] != '\0'; i++) {
                c->rel[n++] = rest[i];
            }
        }
        c->rel[n] = '\0';
    } else if (best == &vfs_mounts[0]) {
        /* RAM FS: 先頭の '/' を外した形 (ルートは "") */
        for (i = 1; abs[i] != '\0'; i++) {
            c->rel[n++] = abs[i];
        }
        c->rel[n] = '\0';
        c->is_point = (abs[1] == '\0');
    } else {
        for (i = 0; rest[i] != '\0'; i++) {
            c->rel[n++] = rest[i];
        }
        c->rel[n] = '\0';
    }
}

int vfs_lookup_rel(struct vfs_classified *c, struct vfs_vnode *out)
{
    if (c->mnt == &vfs_mounts[USR_MOUNT_INDEX] && usr_state == 3) {
        return -1;  /* イメージ不良で付けていない */
    }
    if (c->mnt->ops->lookup == 0) {
        return -1;
    }
    return c->mnt->ops->lookup(c->mnt, c->rel, out);
}

int vfs_lookup_abs(const char *abs, struct vfs_vnode *out)
{
    struct vfs_classified c;
    vfs_classify(abs, &c);
    return vfs_lookup_rel(&c, out);
}

int vfs_same_file(const struct vfs_vnode *a, const struct vfs_vnode *b)
{
    return a->mnt == b->mnt && a->ino != 0 && a->ino == b->ino;
}

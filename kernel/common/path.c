/* path.c -- パス解決・正規化・名前空間保護・stat 組み立て */

#include <stdint.h>
#include "path.h"
#include "proc.h"
#include "fs.h"
#include "vfs.h"

/* 開いているファイルの実体から現在の大きさを引く口 (fd.c が提供) */
extern int fd_entity_size(const struct vfs_vnode *vn, uint64_t *size_out);

int str_eq(const char *a, const char *b)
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

int resolve_path(const char *in, char *out)
{
    char combined[PATH_MAX * 2 + 2];
    const char *comp[PATH_MAX / 2];
    int lens[PATH_MAX / 2];
    int ncomp = 0;
    int i = 0, n = 0;
    const char *cwd = proc_cwd();

    if (in[0] != '/') {
        while (cwd[i] != '\0' && i < (int)sizeof(combined) - 1) {
            combined[i] = cwd[i];
            i++;
        }
        if (i < (int)sizeof(combined) - 1) {
            combined[i++] = '/';
        }
    }
    {
        int j = 0;
        while (in[j] != '\0' && i < (int)sizeof(combined) - 1) {
            combined[i++] = in[j++];
        }
    }
    combined[i] = '\0';

    i = 0;
    while (combined[i] != '\0') {
        int start, len;
        while (combined[i] == '/') {
            i++;
        }
        if (combined[i] == '\0') {
            break;
        }
        start = i;
        while (combined[i] != '\0' && combined[i] != '/') {
            i++;
        }
        len = i - start;
        if (len == 1 && combined[start] == '.') {
            continue;
        }
        if (len == 2 && combined[start] == '.' &&
            combined[start + 1] == '.') {
            if (ncomp > 0) {
                ncomp--;
            }
            continue;
        }
        if (len > 31 || ncomp >= PATH_MAX / 2) {
            return -1;
        }
        comp[ncomp] = combined + start;
        lens[ncomp] = len;
        ncomp++;
    }

    out[n++] = '/';
    for (i = 0; i < ncomp; i++) {
        int j;
        if (i > 0) {
            out[n++] = '/';
        }
        if (n + lens[i] >= PATH_MAX) {
            return -1;
        }
        for (j = 0; j < lens[i]; j++) {
            out[n++] = comp[i][j];
        }
    }
    out[n] = '\0';
    return 0;
}

void parent_abs(const char *abs, char *out)
{
    int i, slash = -1;
    for (i = 0; abs[i] != '\0'; i++) {
        if (abs[i] == '/') {
            slash = i;
        }
    }
    if (slash <= 0) {
        out[0] = '/';
        out[1] = '\0';
        return;
    }
    for (i = 0; i < slash; i++) {
        out[i] = abs[i];
    }
    out[slash] = '\0';
}

/* 名前空間の幹 (/mnt と /tmp) か。unlink / rmdir / chmod から守る */
int is_trunk(const char *abs)
{
    return str_eq(abs, "/mnt") || str_eq(abs, "/tmp");
}

/* /mnt 直下の名前か (将来のマウント点との衝突を避ける) */
int is_mnt_child(const char *abs)
{
    int i;
    const char *p = "/mnt/";
    for (i = 0; p[i] != '\0'; i++) {
        if (abs[i] != p[i]) {
            return 0;
        }
    }
    if (abs[i] == '\0') {
        return 0;
    }
    for (; abs[i] != '\0'; i++) {
        if (abs[i] == '/') {
            return 0;
        }
    }
    return 1;
}

/* マウント中の kfs イメージ自身か (外からの破壊を防ぐ) */
int is_kfs_image_abs(const char *abs)
{
    const char *want = "/mnt/sd/KOSABA.IMG";
    int i;
    if (!vfs_usr_is_kfs()) {
        return 0;
    }
    for (i = 0; want[i] != '\0'; i++) {
        char a = abs[i], b = want[i];
        if (a >= 'a' && a <= 'z') a = (char)(a - 'a' + 'A');
        if (b >= 'a' && b <= 'z') b = (char)(b - 'a' + 'A');
        if (a != b) {
            return 0;
        }
    }
    return abs[i] == '\0';
}

void kstat_init(struct kstat *st, uint32_t mode, uint32_t dev)
{
    int i;
    unsigned char *b = (unsigned char *)st;
    for (i = 0; i < KSTAT_SIZE; i++) {
        b[i] = 0;
    }
    st->size = KSTAT_SIZE;
    st->mode = mode;
    st->dev = dev;
    st->nlink = 1;
    st->blksize = 1;
}

void kstat_device(struct kstat *st, int dev_id)
{
    kstat_init(st, KSTAT_S_IFCHR | 0666, KSTAT_DEV_DEV);
    st->ino = (uint64_t)dev_id + 1;  /* console=1, null=2, zero=3 */
}

void kstat_from_vnode(struct kstat *st, const struct vfs_vnode *vn)
{
    kstat_init(st, vn->mode, vn->mnt->dev);
    st->file_size = vn->type == VFS_TYPE_DIR ? 0 : vn->size;
    st->mtime = vn->mtime;
    if (vn->mtime_valid) {
        st->flags |= KSTAT_FLAG_MTIME;
    }
    st->ino = vn->ino;
    st->nlink = vn->nlink;
    st->blksize = vn->blksize;
    st->reserved[0] = vn->uid;
    st->reserved[1] = vn->gid;
}

int stat_of_abs(const char *abs, struct kstat *st)
{
    struct vfs_classified c;
    struct vfs_vnode vn;
    uint64_t open_size;

    vfs_classify(abs, &c);
    if (vfs_lookup_rel(&c, &vn) != 0) {
        if (!c.is_point) {
            return -1;
        }
        kstat_init(st, KSTAT_S_IFDIR | FS_MODE_DIR, c.mnt->dev);
        st->nlink = 2;
        st->blksize = c.mnt->dev == 3 ? 512 : 4096;
        if (c.mnt == &vfs_mounts[0]) {
            st->ino = 1;
        }
        return 0;
    }
    if (fd_entity_size(&vn, &open_size)) {
        vn.size = open_size;
    }
    kstat_from_vnode(st, &vn);
    return 0;
}

long mode_of_abs(const char *abs)
{
    struct kstat st;
    if (stat_of_abs(abs, &st) != 0) {
        return -1;
    }
    return (long)(st.mode & 0777);
}

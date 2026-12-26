#ifndef KOSABAOS_FD_H
#define KOSABAOS_FD_H

#include <stdint.h>
#include "vm.h"
#include "vfs.h"
#include "path.h"

struct arch_trap_frame;

/* fd.h -- FD テーブル・ファイル実体・OFD・パイプ・ファイルロック・iov */

#define MAX_FD 8

/* fd の行き先の種類 (syscall 19 fd_kind の ABI) */
#define FD_KIND_FILE 0
#define FD_KIND_CONSOLE_IN 1
#define FD_KIND_CONSOLE_OUT 2
#define FD_KIND_DEVICE 3
#define FD_KIND_PIPE 4

#define DEV_CONSOLE 0
#define DEV_NULL 1
#define DEV_ZERO 2

#define FILE_ENTITY_MAX 64
#define OFD_MAX 192

#define LOCK_NONE 0
#define LOCK_SHARED 1
#define LOCK_EXCLUSIVE 2

#define PIPE_MAX 16
#define PIPE_CAPACITY 4096

struct file_entity {
    int used;
    int refs;
    struct vfs_vnode vn;
    int lock_shared;
    struct ofd *lock_ex;
};

struct ofd {
    int used;
    int refs;
    struct file_entity *ent;
    uint64_t pos;
    int kind;
    int dev;
    int access;
    int pipe;
    int append;
    int lock;
};

struct fd_entry {
    struct ofd *ofd;
    int used;
};

struct pipe {
    int used;
    uint64_t page;
    int head;
    int tail;
    int count;
    int readers;
    int writers;
    uint64_t id;
};

struct iov_iter {
    uint64_t iov_va;
    int cnt;
    int idx;
    uint64_t off;
    uint64_t base;
    uint64_t len;
    int loaded;
};

extern struct fd_entry fd_tables[VM_LEVELS][MAX_FD];
extern struct fd_entry *fd_table;
extern struct pipe pipes[PIPE_MAX];
extern uint64_t pipe_next_id;

/* 初期化・段ごとの管理 */
void fd_table_init(void);
void clear_fds(struct fd_entry *t);
void fd_inherit_std(struct fd_entry *dst, struct fd_entry *src);
int fd_close_entry(struct fd_entry *e);
void fd_copy_entry(struct fd_entry *dst, struct fd_entry *src);
int fd_slot_available(void);
int fd_install(struct ofd *o);

/* ファイル実体・OFD */
struct file_entity *entity_find(const struct vfs_vnode *vn);
int fd_entity_size(const struct vfs_vnode *vn, uint64_t *size_out);
long entity_truncate(struct file_entity *ent, uint64_t length);
int file_is_open(const struct vfs_vnode *target, int writable_only);
struct ofd *ofd_alloc(int kind, int dev, int access,
                      int pipe, struct file_entity *ent, int append);
int ofd_release(struct ofd *o);
struct ofd *ofd_new_file(const struct vfs_vnode *vn, int access,
                         int append, int *err);
struct ofd *ofd_new_device(int dev, int access, int *err);

/* stat・iov */
int stat_of_fd(struct fd_entry *e, struct kstat *st);
int iov_validate(struct arch_trap_frame *frame, uint64_t *total_out);
void iov_iter_init(struct iov_iter *it, struct arch_trap_frame *frame);
int iov_scatter(struct iov_iter *it, const unsigned char *src, uint64_t n);
int iov_gather(struct iov_iter *it, unsigned char *dst, uint64_t n);

/* パイプ・ロック・open_ex・readv/writev 本体 */
int do_pipe_read(struct arch_trap_frame *frame, struct fd_entry *e,
                 int is_getc);
int do_pipe_write(struct arch_trap_frame *frame, struct fd_entry *e,
                  int is_putc);
int do_flock(struct arch_trap_frame *frame);
int do_open_ex(struct arch_trap_frame *frame);
void do_fsync(struct arch_trap_frame *frame);
void do_ftruncate(struct arch_trap_frame *frame);
int do_readv(struct arch_trap_frame *frame);
int do_writev(struct arch_trap_frame *frame);
void fd_sys_pipe(struct arch_trap_frame *frame);

#endif

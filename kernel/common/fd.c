/* fd.c -- FD テーブル・ファイル実体・OFD・パイプ・ファイルロック・iov */

#include <stdint.h>
#include "fd.h"
#include "syscall.h"
#include "arch_trap.h"
#include "uaccess.h"
#include "page.h"
#include "fs.h"
#include "proc.h"

/* 走者・シグナル・コンソールとの連携口 (uproc / signal / console 分離後にヘッダ化) */
extern int uproc_cur_level(void);
extern int uproc_is_level_stuck(int level);
extern int uproc_pipe_wait_block(struct arch_trap_frame *frame, int idx, int is_write);
extern int uproc_lock_wait_block(struct arch_trap_frame *frame, int ent_index);
extern void pipe_wake(int idx, int for_write);
extern void lock_wake_entity(int ent_index);
extern int signal_poll_input(struct arch_trap_frame *frame);
extern int sig_take_pending_cur(void);
extern void console_putc(char c);
extern int do_console_read(struct arch_trap_frame *frame, int is_read, uint64_t iov_total);

struct fd_entry fd_tables[VM_LEVELS][MAX_FD];  /* exec の段 + ジョブの段 */
struct fd_entry *fd_table;  /* trap_init で fd_tables[0] を指す */

/* --- ファイル実体と OFD (doc/file-lock-design.md 2 節) ---------------
 * 同じファイルを開いている間、その実体は表に 1 つだけ
 * 生きる。実体はボリューム (操作表) と inode 相当で
 * 同定するので、FAT の /etc と /mnt/sd/ETC のように
 * 同じボリュームを指すマウント点同士でも同じ実体に
 * なる。実体は現在の大きさ・FAT の鎖と dirty・
 * ロック状態を持ち、別々に開いた fd 間でも大きさが
 * 一致する。OFD は open 1 回ごとの状態 (位置・
 * アクセス方式・APPEND 旗・ロック保持) で、fd は
 * OFD への参照である。dup2 と標準 fd の引き継ぎは
 * OFD の参照を増やすだけなので、位置とロック保持を
 * 共有する (POSIX の dup の約束)。
 * 表の大きさは自前判断: 実体 64 件 (満杯なら open は
 * -ENOMEM 相当)、OFD は fd の理論上限
 * (21 段 x 8 本) とロック待ち中の open の分を見て
 * 192 件。参照数は、実体が OFD の数、OFD が fd の
 * 数 (とロック待ち中の open の 1 つ) を数える */
static struct file_entity file_entities[FILE_ENTITY_MAX];
static struct ofd ofds[OFD_MAX];

/* ロック待ち中の open_ex が作った OFD (段ごと)。
 * 待ちで走者を切り替えた後の syscall やり直しで、
 * 作成からやり直さずこの OFD から再開する。
 * 段の終了時後始末 (clear_fds) で解放する */
static struct ofd *pending_open[VM_LEVELS];

/* ロック解放で待ち手を起こす (実体はジョブの節。
 * 待ち状態の持ち主がそちらにあるため) */

/* 実体の表の番号 (ロック待ちの照合用) */
static int entity_index(struct file_entity *ent)
{
    return (int)(ent - file_entities);
}

/* vnode と同じ実体を探す (無ければ 0)。同定は
 * ボリューム (操作表) と inode 相当で、ino が 0 の
 * ものは実体を持たない */
struct file_entity *entity_find(const struct vfs_vnode *vn)
{
    int i;
    if (vn->mnt == 0 || vn->ino == 0) {
        return 0;
    }
    for (i = 0; i < FILE_ENTITY_MAX; i++) {
        struct file_entity *ent = &file_entities[i];
        if (ent->used && ent->vn.mnt->ops == vn->mnt->ops &&
            ent->vn.ino == vn->ino) {
            return ent;
        }
    }
    return 0;
}

/* 開いているファイルの実体から現在の大きさを引く (path.c の stat 用) */
int fd_entity_size(const struct vfs_vnode *vn, uint64_t *size_out)
{
    struct file_entity *ent = entity_find(vn);
    if (ent == 0) {
        return 0;
    }
    *size_out = ent->vn.size;
    return 1;
}

/* 実体を得る (無ければ vn の写しで作る)。参照を
 * 1 つ増やして返し、満杯なら 0 */
static struct file_entity *entity_get(const struct vfs_vnode *vn)
{
    struct file_entity *ent = entity_find(vn);
    int i;
    if (ent != 0) {
        ent->refs++;
        return ent;
    }
    for (i = 0; i < FILE_ENTITY_MAX; i++) {
        if (!file_entities[i].used) {
            ent = &file_entities[i];
            ent->used = 1;
            ent->refs = 1;
            ent->vn = *vn;
            ent->lock_shared = 0;
            ent->lock_ex = 0;
            return ent;
        }
    }
    return 0;
}

/* 実体の空きがあるか (作成の副作用の前に見る用) */
static int entity_available(const struct vfs_vnode *vn)
{
    int i;
    if (vn != 0 && entity_find(vn) != 0) {
        return 1;
    }
    for (i = 0; i < FILE_ENTITY_MAX; i++) {
        if (!file_entities[i].used) {
            return 1;
        }
    }
    return 0;
}

static void entity_release(struct file_entity *ent)
{
    if (--ent->refs == 0) {
        ent->used = 0;
        ent->vn.mnt = 0;
        ent->lock_shared = 0;
        ent->lock_ex = 0;
    }
}

/* OFD の空きがあるか */
static int ofd_available(void)
{
    int i;
    for (i = 0; i < OFD_MAX; i++) {
        if (!ofds[i].used) {
            return 1;
        }
    }
    return 0;
}

/* OFD を 1 つ作る (参照 1)。ent は通常ファイルの
 * 実体で、参照は呼び出し側が entity_get で増やした
 * 分を OFD が引き取る。満杯なら 0 (ent の参照は
 * 呼び出し側が戻すこと) */
struct ofd *ofd_alloc(int kind, int dev, int access,
                             int pipe, struct file_entity *ent,
                             int append)
{
    int i;
    for (i = 0; i < OFD_MAX; i++) {
        if (!ofds[i].used) {
            struct ofd *o = &ofds[i];
            o->used = 1;
            o->refs = 1;
            o->ent = ent;
            o->pos = 0;
            o->kind = kind;
            o->dev = dev;
            o->access = access;
            o->pipe = pipe;
            o->append = append;
            o->lock = LOCK_NONE;
            return o;
        }
    }
    return 0;
}

/* ロックの保持を外す (変換・解放・OFD の最後の参照の
 * close の共通経路)。外したら待ち手を起こす */
static void lock_release_ofd(struct ofd *o)
{
    struct file_entity *ent = o->ent;
    if (ent == 0 || o->lock == LOCK_NONE) {
        o->lock = LOCK_NONE;
        return;
    }
    if (o->lock == LOCK_SHARED) {
        ent->lock_shared--;
    } else if (ent->lock_ex == o) {
        ent->lock_ex = 0;
    }
    o->lock = LOCK_NONE;
    lock_wake_entity(entity_index(ent));
}

/* OFD の参照を 1 つ減らす。最後の参照なら、ロックを
 * 解放し、実体の最後の OFD でもあれば書き込みを
 * 確定して (FAT 目録書き戻し) 実体を返す。
 * 戻り値は確定の結果 (0 / -1) */
int ofd_release(struct ofd *o)
{
    int r = 0;
    if (--o->refs > 0) {
        return 0;
    }
    lock_release_ofd(o);
    if (o->ent != 0) {
        if (o->ent->refs == 1 &&
            o->ent->vn.mnt->ops->sync != 0) {
            r = o->ent->vn.mnt->ops->sync(&o->ent->vn);
        }
        entity_release(o->ent);
        o->ent = 0;
    }
    o->used = 0;
    o->pipe = -1;
    return r;
}

/* 今の段の表で空いている fd (3 以上) があるか */
int fd_slot_available(void)
{
    int i;
    for (i = 3; i < MAX_FD; i++) {
        if (!fd_table[i].used) {
            return 1;
        }
    }
    return 0;
}

/* OFD を今の段の空き fd (3 以上) へ入れる。
 * 入れた fd 番号、空きが無ければ -1 (OFD の参照は
 * 呼び出し側のまま) */
int fd_install(struct ofd *o)
{
    int i;
    for (i = 3; i < MAX_FD; i++) {
        if (!fd_table[i].used) {
            fd_table[i].ofd = o;
            fd_table[i].used = 1;
            return i;
        }
    }
    return -1;
}

/* --- パイプ (doc/pipe-design.md 段0) --------------------------------
 * カーネル内の固定長リングバッファを読み端・書き端の fd で
 * 渡す。バッファ本体はページプールから 1 ページ借り、両端の
 * 参照が無くなったら返す (静的配列だと 16 本 x 4096 バイトが
 * BSS に常駐するため)。fd は実体への参照を持ち、dup2 と
 * exec / job_run の標準 fd 引き継ぎで参照数が増え、close と
 * 終了時後始末で減る。読み端・書き端の参照数は fd の数を
 * 数える (OFD の参照数とは別に、dup2 / close のたびに
 * 増減する) */
struct pipe pipes[PIPE_MAX];
uint64_t pipe_next_id = 1;

/* パイプ待ちの走者を起こす (実体はジョブの節。待ち状態の
 * 持ち主がそちらにあるため)。for_write = 1 なら書き待ち、
 * 0 なら読み待ちを起こす */

/* パイプ fd の参照を 1 つ増やす (dup2 / 引き継ぎ用)。
 * アクセス方式が読み端 (0) か書き端 (1) かで数える先が違う */
static void pipe_ref_inc(struct ofd *e)
{
    struct pipe *pp = &pipes[e->pipe];
    if (e->access == 0) {
        pp->readers++;
    } else {
        pp->writers++;
    }
}

/* パイプ fd の参照を 1 つ減らす。相手側の待ちを起こし、
 * 両端とも無くなったらページを返して実体を空きに戻す */
static void pipe_ref_dec(struct ofd *e)
{
    struct pipe *pp = &pipes[e->pipe];
    if (e->access == 0) {
        pp->readers--;
        if (pp->readers == 0) {
            pipe_wake(e->pipe, 1);  /* 書き手に読み手不在を知らせる */
        }
    } else {
        pp->writers--;
        if (pp->writers == 0) {
            pipe_wake(e->pipe, 0);  /* 読み手に EOF へ進ませる */
        }
    }
    if (pp->readers == 0 && pp->writers == 0) {
        page_free(pp->page);
        pp->page = 0;
        pp->used = 0;
        pp->count = 0;
    }
}

/* fd を閉じる共通処理: パイプ参照を減らし、OFD の
 * 参照を減らす (最後の参照ならロック解放と目録確定は
 * ofd_release が行う)。戻り値は確定の結果 (0 / -1) */
int fd_close_entry(struct fd_entry *e)
{
    int r;
    if (!e->used) {
        return 0;
    }
    if (e->ofd->kind == FD_KIND_PIPE) {
        pipe_ref_dec(e->ofd);
    }
    r = ofd_release(e->ofd);
    e->used = 0;
    e->ofd = 0;
    return r;
}

/* 標準 fd の初期値を仕込む: 0 = コンソール入力、
 * 1 = コンソール出力、2 = コンソール出力。
 * 呼び出し前に表の fd は閉じてあること (clear_fds) */
static void fd_set_std(struct fd_entry *t)
{
    int i;
    for (i = 0; i < 3; i++) {
        struct ofd *o = ofd_alloc(
            i == 0 ? FD_KIND_CONSOLE_IN : FD_KIND_CONSOLE_OUT,
            -1, i == 0 ? 0 : 1, -1, 0, 0);
        t[i].ofd = o;
        t[i].used = o != 0;
    }
}

void fd_table_init(void)
{
    fd_table = fd_tables[0];
    fd_set_std(fd_table);  /* 根のプログラムの標準 fd */
}

/* fd の複製 (dup2 と exec/job_run の引き継ぎ用)。
 * 同じ OFD への参照を増やすだけなので、読み書き位置・
 * APPEND 旗・ロック保持を共有する。パイプの読み端・
 * 書き端の参照数も fd の数として増やす。
 * 複製先に入っていた fd は先に閉じる (dup2 は
 * 呼び出し側でも締めるが、引き継ぎ経路でも漏らさない
 * ようここでも守る。dst == src は dup2 側で除外済み) */
void fd_copy_entry(struct fd_entry *dst, struct fd_entry *src)
{
    fd_close_entry(dst);
    dst->ofd = src->ofd;
    dst->used = 1;
    dst->ofd->refs++;
    if (dst->ofd->kind == FD_KIND_PIPE) {
        pipe_ref_inc(dst->ofd);
    }
}

/* 子のテーブルへ親の標準 fd (0/1/2) を引き継ぐ。
 * 呼び出し前に clear_fds で子の表を初期化しておくこと */
void fd_inherit_std(struct fd_entry *dst, struct fd_entry *src)
{
    int i;
    for (i = 0; i < 3; i++) {
        fd_copy_entry(&dst[i], &src[i]);
    }
}

/* 開いている fd の stat。ファイルは現在の大きさ (書き込み中
 * でも fd 側の値) を返し、位置は動かさない。コンソールと
 * デバイスは文字デバイスとして返す。成功 0、閉じた fd は -1 */
int stat_of_fd(struct fd_entry *e, struct kstat *st)
{
    if (!e->used) {
        return -1;
    }
    if (e->ofd->kind == FD_KIND_CONSOLE_IN ||
        e->ofd->kind == FD_KIND_CONSOLE_OUT) {
        kstat_device(st, DEV_CONSOLE);
        return 0;
    }
    if (e->ofd->kind == FD_KIND_DEVICE) {
        kstat_device(st, e->ofd->dev);
        return 0;
    }
    if (e->ofd->kind == FD_KIND_PIPE) {
        kstat_init(st, KSTAT_S_IFIFO | 0600, KSTAT_DEV_PIPE);
        st->ino = pipes[e->ofd->pipe].id;
        st->blksize = PIPE_CAPACITY;
        return 0;
    }
    if (e->ofd->ent == 0) {
        return -1;
    }
    kstat_from_vnode(st, &e->ofd->ent->vn);
    return 0;
}

/* テーブルを使い回す前の初期化: 前の持ち主の fd を
 * 全部閉じ (最後の参照なら目録確定とロック解放も
 * ここで起きる)、標準 fd の初期値を仕込む。exec /
 * job_run の子はこの後で親の標準 fd を引き継いで上書きする */
void clear_fds(struct fd_entry *t)
{
    int i;
    int level = (int)(t - &fd_tables[0][0]) / MAX_FD;
    /* ロック待ち中の open_ex が残っていれば、その OFD も
     * 解放する (待ちのまま終わった段の後始末) */
    if (pending_open[level] != 0) {
        ofd_release(pending_open[level]);
        pending_open[level] = 0;
    }
    /* 使い回す前に前の持ち主の fd を閉じる (パイプの
     * 相手側の待ちもここで起こる) */
    for (i = 0; i < MAX_FD; i++) {
        fd_close_entry(&t[i]);
    }
    fd_set_std(t);
}


/* ファイルが開かれているか (実体の有無で見る)。
 * exec の「書き込み中は実行しない」と unlink の
 * 「開いているものは消せない」の点検に使う。
 * writable_only = 1 なら、書き・両用の OFD があるか、
 * 目録確定が要る (dirty) 実体の場合に 1 を返す
 * (書き手が閉じても読み手が残っていれば確定は
 * 先送りされるため、その間も実行は止める) */
int file_is_open(const struct vfs_vnode *target,
                        int writable_only)
{
    struct file_entity *ent = entity_find(target);
    int i;
    if (ent == 0) {
        return 0;
    }
    if (!writable_only) {
        return 1;
    }
    if (ent->vn.mnt->ops->sync != 0 && ent->vn.u.fat.dirty) {
        return 1;
    }
    for (i = 0; i < OFD_MAX; i++) {
        if (ofds[i].used && ofds[i].ent == ent &&
            ofds[i].access != 0) {
            return 1;
        }
    }
    return 0;
}


/* --- readv / writev (68 / 69) ---------------------------------------
 * 複数のバッファを 1 回で読み書きする分散・集合入出力
 * (doc/syscalls.md の readv / writev の節)。参照仕様は
 * POSIX の readv / writev で、並びの順・部分読み書き・
 * iovcnt と合計長の上限はそこに寄せた (クリーンルーム、
 * doc/clean-room.md)。
 *
 * iovec 配列はカーネルへ写し取らない。検証で 1 件ずつ
 * 読み、転送でもう一度読みながら進めるので、1024 件
 * あってもカーネルの作業領域は 1 件分で済む。待ちの
 * 再開は syscall のやり直しなので、転送を始める前に
 * だけ待ち、始めたら待たずに終える形を各経路で守る
 * (再開で二重に転送しないため)。この「始めたら
 * 待たない」が、パイプとコンソールへの writev で
 * 他の走者の出力が割り込まない根拠にもなる: 走者の
 * 切り替えはユーザーモードでのタイマ割り込みと、
 * 明示の待ち (pipe_wait_block 等) でだけ起きる。 */

#define IOV_MAX_KERNEL 1024  /* libc の IOV_MAX と同じ値 */
#define IOV_ENTRY_SIZE 16    /* アドレス 8 + バイト数 8 (lp64) */

/* iovec 1 件をユーザーから読む。0 = 読めた、-1 = 範囲外 */
static int iov_read_entry(uint64_t iov_va, int idx,
                          uint64_t *base, uint64_t *len)
{
    uint64_t ent[2];
    if (uaccess_copy_from_user((unsigned char *)ent,
                       iov_va + (uint64_t)idx * IOV_ENTRY_SIZE,
                       IOV_ENTRY_SIZE) != 0) {
        return -1;
    }
    *base = ent[0];
    *len = ent[1];
    return 0;
}

/* 引数の検証を転送の前に全部済ませ、合計長を返す。
 * 不正なら -1。途中のバッファが不正でも前の分だけ
 * 転送してしまう形を避けるためで、その代わり終端より
 * 先の不正なバッファでも -1 になる (割り切りは
 * doc/syscalls.md に明記) */
int iov_validate(struct arch_trap_frame *frame, uint64_t *total_out)
{
    int64_t cnt = (int64_t)arch_tf_arg(frame, 2);
    uint64_t total = 0;
    int i;
    if (cnt < 0 || cnt > IOV_MAX_KERNEL) {
        return -1;
    }
    if (cnt == 0) {
        *total_out = 0;  /* 配列は見ない (NULL でもよい) */
        return 0;
    }
    if (!uaccess_range_ok(arch_tf_arg(frame, 1),
                       (uint64_t)cnt * IOV_ENTRY_SIZE)) {
        return -1;
    }
    for (i = 0; i < (int)cnt; i++) {
        uint64_t base, len;
        if (iov_read_entry(arch_tf_arg(frame, 1), i, &base, &len) != 0) {
            return -1;
        }
        if (len == 0) {
            continue;  /* 長さ 0 はアドレスを見ない */
        }
        /* 合計は SSIZE_MAX (2^63-1) まで (POSIX の上限)。
         * アドレス + 長さの巻き戻しもここで落とす */
        if (base == 0 || len > 0x7fffffffffffffffULL - total ||
            base + len < base ||
            !uaccess_range_ok(base, len)) {
            return -1;
        }
        total += len;
    }
    *total_out = total;
    return 0;
}

/* バッファの並びを順に辿る走査子。検証済みの配列を
 * もう一度 1 件ずつ読みながら、要求された分を
 * バッファ境界で切って渡す */
void iov_iter_init(struct iov_iter *it, struct arch_trap_frame *frame)
{
    it->iov_va = arch_tf_arg(frame, 1);
    it->cnt = (int)arch_tf_arg(frame, 2);
    it->idx = 0;
    it->off = 0;
    it->base = 0;
    it->len = 0;
    it->loaded = 0;
}

/* 次の切れ端を 1 つ取り出す。want バイトまでを
 * バッファ境界で切り、ユーザーメモリのアドレスと
 * 長さを返す。長さ 0 のバッファは飛ばす。
 * 戻り値: 切れ端の長さ (0 = もう無い、-1 = 読めない) */
static int64_t iov_iter_chunk(struct iov_iter *it, uint64_t want,
                              uint64_t *user_va)
{
    while (it->idx < it->cnt) {
        uint64_t room, take;
        if (!it->loaded) {
            if (iov_read_entry(it->iov_va, it->idx,
                               &it->base, &it->len) != 0) {
                return -1;
            }
            it->loaded = 1;
            it->off = 0;
        }
        if (it->off >= it->len) {
            it->idx++;
            it->loaded = 0;
            continue;
        }
        room = it->len - it->off;
        take = want < room ? want : room;
        *user_va = it->base + it->off;
        it->off += take;
        return (int64_t)take;
    }
    return 0;
}

/* カーネル側の連続した列を、バッファの並びへ分けて
 * 書く (readv の配り側)。0 = 全部書けた、-1 = 失敗。
 * 検証済みなので通常失敗しないが、待ちの間に配列が
 * 書き換えられた場合に備えて copy の失敗は拾う */
int iov_scatter(struct iov_iter *it,
                       const unsigned char *src, uint64_t n)
{
    while (n > 0) {
        uint64_t user_va;
        int64_t take = iov_iter_chunk(it, n, &user_va);
        if (take <= 0 ||
            uaccess_copy_to_user(user_va, src, (uint64_t)take) != 0) {
            return -1;
        }
        src += take;
        n -= (uint64_t)take;
    }
    return 0;
}

/* バッファの並びから、カーネル側の連続した列へ
 * 集める (writev の集め側)。約束は iov_scatter と同じ */
int iov_gather(struct iov_iter *it,
                      unsigned char *dst, uint64_t n)
{
    while (n > 0) {
        uint64_t user_va;
        int64_t take = iov_iter_chunk(it, n, &user_va);
        if (take <= 0 ||
            uaccess_copy_from_user(dst, user_va, (uint64_t)take) != 0) {
            return -1;
        }
        dst += take;
        n -= (uint64_t)take;
    }
    return 0;
}

/* --- パイプの読み書き (doc/pipe-design.md 段0) ----------------------
 * 待ちはコンソール入力・sleep_ms と同じ作法: 文脈を ecall の
 * 位置で保存して他の走者へ番を回し、再開時に syscall を
 * やり直す。パイプ待ちの走者は実行可能として数えず、相手の
 * 読み書きや close で pipe_wake が起こす。誰も走れない間は
 * その場で trap_poll_priority と sched_poll を回しながら
 * 条件を見直す (寝ている相手の起床もここで拾う)。 */

/* パイプから読む。is_getc = 1 は getc (1 バイト、EOF は -1)、
 * 0 は read (a1 = バッファ、a2 = 最大バイト数、EOF は 0)。
 * 戻り値: 1 = 走者を切り替えた、0 = 完了 (a0 に結果) */
int do_pipe_read(struct arch_trap_frame *frame, struct fd_entry *e,
                        int is_getc)
{
    uint64_t max = is_getc ? 1 : arch_tf_arg(frame, 2);
    if (e->ofd->access != 0) {
        arch_tf_set_ret(frame, (uint64_t)-1);  /* 書き端からは読めない */
        return 0;
    }
    if (max == 0) {
        arch_tf_set_ret(frame, 0);
        return 0;
    }
    /* バッファの範囲は待つ前に確かめる (データを消費して
     * から失敗しない) */
    if (!is_getc && !uaccess_range_ok(arch_tf_arg(frame, 1), max)) {
        arch_tf_set_ret(frame, (uint64_t)-1);
        return 0;
    }
    for (;;) {
        struct pipe *pp = &pipes[e->ofd->pipe];
        unsigned char *ring = (unsigned char *)pp->page;
        if (pp->count > 0) {
            uint64_t n = max < (uint64_t)pp->count
                             ? max : (uint64_t)pp->count;
            uint64_t done = 0;
            unsigned char first = ring[pp->head];
            while (done < n) {
                uint64_t seg = n - done;
                uint64_t room = (uint64_t)(PIPE_CAPACITY - pp->head);
                if (seg > room) {
                    seg = room;
                }
                if (!is_getc &&
                    uaccess_copy_to_user(arch_tf_arg(frame, 1) + done,
                                 ring + pp->head, seg) != 0) {
                    arch_tf_set_ret(frame, (uint64_t)-1);
                    return 0;
                }
                pp->head = (pp->head + (int)seg) % PIPE_CAPACITY;
                pp->count -= (int)seg;
                done += seg;
            }
            pipe_wake(e->ofd->pipe, 1);  /* 空きができたので書き手を起こす */
            arch_tf_set_ret(frame, is_getc ? (uint64_t)first : n);
            return 0;
        }
        if (pp->writers == 0) {
            arch_tf_set_ret(frame, is_getc ? (uint64_t)-1 : 0);  /* EOF */
            return 0;
        }
        if (uproc_pipe_wait_block(frame, e->ofd->pipe, 0)) {
            return 1;
        }
        if (signal_poll_input(frame)) {
            return 1;
        }
        if (sig_take_pending_cur()) {
            arch_tf_set_ret(frame, (uint64_t)(-4));
            return 0;
        }
        trap_poll_priority();
        sched_poll();
    }
}

/* パイプへ書く。is_putc = 1 は putc (1 バイト、戻り値は常に
 * 0 で、読み手が居なければ捨てる)、0 は write (a1 = バッファ、
 * a2 = バイト数、部分書き込み可、読み手不在は -1)。
 * 戻り値: 1 = 走者を切り替えた、0 = 完了 (a0 に結果) */
int do_pipe_write(struct arch_trap_frame *frame, struct fd_entry *e,
                         int is_putc)
{
    uint64_t len = is_putc ? 1 : arch_tf_arg(frame, 2);
    if (e->ofd->access != 1) {
        arch_tf_set_ret(frame, is_putc ? 0 : (uint64_t)-1);
        return 0;
    }
    if (len == 0) {
        arch_tf_set_ret(frame, 0);
        return 0;
    }
    /* fd の向きと範囲を先に確かめ、その後に読み手不在を見る */
    if (!is_putc && !uaccess_range_ok(arch_tf_arg(frame, 1), len)) {
        arch_tf_set_ret(frame, (uint64_t)-1);
        return 0;
    }
    for (;;) {
        struct pipe *pp = &pipes[e->ofd->pipe];
        unsigned char *ring = (unsigned char *)pp->page;
        int space;
        if (pp->readers == 0) {
            arch_tf_set_ret(frame, is_putc ? 0 : (uint64_t)-1);
            return 0;
        }
        space = PIPE_CAPACITY - pp->count;
        if (space > 0) {
            uint64_t n = len < (uint64_t)space ? len
                                               : (uint64_t)space;
            uint64_t done = 0;
            while (done < n) {
                uint64_t seg = n - done;
                uint64_t room = (uint64_t)(PIPE_CAPACITY - pp->tail);
                if (seg > room) {
                    seg = room;
                }
                if (is_putc) {
                    ring[pp->tail] = (unsigned char)arch_tf_arg(frame, 0);
                } else if (uaccess_copy_from_user(ring + pp->tail,
                                          arch_tf_arg(frame, 1) + done,
                                          seg) != 0) {
                    arch_tf_set_ret(frame, (uint64_t)-1);
                    return 0;
                }
                pp->tail = (pp->tail + (int)seg) % PIPE_CAPACITY;
                pp->count += (int)seg;
                done += seg;
            }
            pipe_wake(e->ofd->pipe, 0);  /* データが入ったので読み手を起こす */
            arch_tf_set_ret(frame, is_putc ? 0 : n);
            return 0;
        }
        if (uproc_pipe_wait_block(frame, e->ofd->pipe, 1)) {
            return 1;
        }
        if (signal_poll_input(frame)) {
            return 1;
        }
        if (sig_take_pending_cur()) {
            arch_tf_set_ret(frame, is_putc ? 0 : (uint64_t)(-4));
            return 0;
        }
        trap_poll_priority();
        sched_poll();
    }
}

/* パイプから複数バッファへ読む (readv 68)。
 * 検証と合計長は呼び出し側で済んでいる (total > 0)。
 * データがあればある分だけ分けて返し、全部埋まるまで
 * 待たない (read と同じ)。空なら転送を始める前に
 * 待ち、再開時は syscall ごとやり直す。
 * 戻り値: 1 = 走者を切り替えた、0 = 完了 (a0 に結果) */
static int do_pipe_readv(struct arch_trap_frame *frame, struct fd_entry *e,
                         uint64_t total)
{
    for (;;) {
        struct pipe *pp = &pipes[e->ofd->pipe];
        unsigned char *ring = (unsigned char *)pp->page;
        if (pp->count > 0) {
            uint64_t n = total < (uint64_t)pp->count
                             ? total : (uint64_t)pp->count;
            uint64_t done = 0;
            struct iov_iter it;
            iov_iter_init(&it, frame);
            while (done < n) {
                uint64_t seg = n - done;
                uint64_t room = (uint64_t)(PIPE_CAPACITY - pp->head);
                if (seg > room) {
                    seg = room;
                }
                if (iov_scatter(&it, ring + pp->head, seg) != 0) {
                    /* 検証済みなので通常来ない。来たら
                     * 進んだ分があればそれを返す */
                    arch_tf_set_ret(frame, done > 0 ? done
                                               : (uint64_t)-1);
                    if (done > 0) {
                        pipe_wake(e->ofd->pipe, 1);
                    }
                    return 0;
                }
                pp->head = (pp->head + (int)seg) % PIPE_CAPACITY;
                pp->count -= (int)seg;
                done += seg;
            }
            pipe_wake(e->ofd->pipe, 1);  /* 空きができたので書き手を起こす */
            arch_tf_set_ret(frame, n);
            return 0;
        }
        if (pp->writers == 0) {
            arch_tf_set_ret(frame, 0);  /* EOF */
            return 0;
        }
        if (uproc_pipe_wait_block(frame, e->ofd->pipe, 0)) {
            return 1;
        }
        if (signal_poll_input(frame)) {
            return 1;
        }
        if (sig_take_pending_cur()) {
            arch_tf_set_ret(frame, (uint64_t)(-4));
            return 0;
        }
        trap_poll_priority();
        sched_poll();
    }
}

/* パイプへ複数バッファから書く (writev 69)。
 * 検証と合計長は呼び出し側で済んでいる (total > 0)。
 *
 * 原子性: 合計が容量 (4096) 以下なら、全部入る空きが
 * できるまで転送を始めずに待ち、入るときは待たずに
 * 一気に入れる。走者の切り替えは待ちでだけ起きる
 * ので、途中で他の書き手のデータは割り込まない
 * (POSIX の PIPE_BUF 以下の原子性に相当し、
 * PIPE_BUF = 容量とみなす)。合計が容量を超える
 * 場合は原子性を約束せず、空きに入る分だけ書いて
 * その数を返す (write と同じ部分書き込み)。
 * 戻り値: 1 = 走者を切り替えた、0 = 完了 (a0 に結果) */
static int do_pipe_writev(struct arch_trap_frame *frame, struct fd_entry *e,
                          uint64_t total)
{
    for (;;) {
        struct pipe *pp = &pipes[e->ofd->pipe];
        unsigned char *ring = (unsigned char *)pp->page;
        int space;
        uint64_t need;
        if (pp->readers == 0) {
            arch_tf_set_ret(frame, (uint64_t)-1);
            return 0;
        }
        space = PIPE_CAPACITY - pp->count;
        /* 容量以下は全部入るまで待つ。それより大きい
         * ものは 1 バイトでも空きがあれば進む */
        need = total <= PIPE_CAPACITY ? total : 1;
        if ((uint64_t)space >= need) {
            uint64_t n = total < (uint64_t)space
                             ? total : (uint64_t)space;
            uint64_t done = 0;
            struct iov_iter it;
            iov_iter_init(&it, frame);
            while (done < n) {
                uint64_t seg = n - done;
                uint64_t room = (uint64_t)(PIPE_CAPACITY - pp->tail);
                if (seg > room) {
                    seg = room;
                }
                if (iov_gather(&it, ring + pp->tail, seg) != 0) {
                    /* 検証済みなので通常来ない。集めた分は
                     * まだ数に入れていないので、進んだ分
                     * だけを確定して返す */
                    arch_tf_set_ret(frame, done > 0 ? done
                                               : (uint64_t)-1);
                    if (done > 0) {
                        pipe_wake(e->ofd->pipe, 0);
                    }
                    return 0;
                }
                pp->tail = (pp->tail + (int)seg) % PIPE_CAPACITY;
                pp->count += (int)seg;
                done += seg;
            }
            pipe_wake(e->ofd->pipe, 0);  /* データが入ったので読み手を起こす */
            arch_tf_set_ret(frame, n);
            return 0;
        }
        if (uproc_pipe_wait_block(frame, e->ofd->pipe, 1)) {
            return 1;
        }
        if (signal_poll_input(frame)) {
            return 1;
        }
        if (sig_take_pending_cur()) {
            arch_tf_set_ret(frame, (uint64_t)(-4));
            return 0;
        }
        trap_poll_priority();
        sched_poll();
    }
}

/* --- open_ex (86) / flock (87) / fsync (88) / ftruncate (89) -------
 * 仕様は doc/syscalls.md の「ファイル管理の続き 2」の節
 * (設計は doc/file-lock-design.md 段0・段1)。参照仕様は
 * POSIX open / write / fsync / ftruncate (IEEE Std
 * 1003.1) と BSD flock / O_SHLOCK / O_EXLOCK の公開
 * 仕様。失敗は負の errno で返す (この 4 本だけ) */

/* 通常ファイルの OFD を作る (実体を得て OFD を割り当てる)。
 * 成功で OFD、失敗で 0 (*err に errno) */
struct ofd *ofd_new_file(const struct vfs_vnode *vn,
                                int access, int append, int *err)
{
    struct file_entity *ent = entity_get(vn);
    struct ofd *o;
    if (ent == 0) {
        *err = K_ENOMEM;
        return 0;
    }
    o = ofd_alloc(FD_KIND_FILE, -1, access, -1, ent, append);
    if (o == 0) {
        entity_release(ent);
        *err = K_ENOMEM;
        return 0;
    }
    return o;
}

/* デバイスファイルの OFD を作る。console はアクセス
 * 方式で fd_kind が変わる (読み専用 1、書き専用 2、
 * 両用 3。libc の isatty 相当を従来どおり働かせるため) */
struct ofd *ofd_new_device(int dev, int access, int *err)
{
    int kind = FD_KIND_DEVICE;
    struct ofd *o;
    if (dev == DEV_CONSOLE && access == 0) {
        kind = FD_KIND_CONSOLE_IN;
    } else if (dev == DEV_CONSOLE && access == 1) {
        kind = FD_KIND_CONSOLE_OUT;
    }
    o = ofd_alloc(kind, dev, access, -1, 0, 0);
    if (o == 0) {
        *err = K_ENOMEM;
    }
    return o;
}

/* 無いファイルへの open_ex の errno を決める:
 * 親が無ければ ENOENT、親がファイルなら ENOTDIR */
static int open_missing_errno(const char *abs)
{
    char parent[PATH_MAX];
    struct vfs_vnode vn;
    parent_abs(abs, parent);
    if (vfs_lookup_abs(parent, &vn) != 0) {
        return K_ENOENT;
    }
    if (vn.type != VFS_TYPE_DIR) {
        return K_ENOTDIR;
    }
    return K_ENOENT;
}

/* 実体を長さ length へ伸縮する (ftruncate 89 と
 * open_ex の TRUNC / create の切り捨ての共通経路)。
 * 成功 0、失敗は負の errno */
long entity_truncate(struct file_entity *ent, uint64_t length)
{
    int r;
    if (ent->vn.mnt->ops->truncate == 0) {
        return -K_EROFS;
    }
    if (str_eq(ent->vn.mnt->ops->name, "fat") &&
        length > 0xFFFFFFFFULL) {
        return -K_EFBIG;  /* 目録項の大きさ欄は 32 ビット */
    }
    r = ent->vn.mnt->ops->truncate(&ent->vn, length);
    if (r == -2) {
        return -K_ENOSPC;
    }
    if (r != 0) {
        return -K_EIO;
    }
    return 0;
}

/* --- ファイルロック (flock 87、doc/file-lock-design.md 段1) ----------
 * BSD flock 形: 保持単位は OFD、助言的、共有同士は
 * 両立し排他はどちらとも両立しない。参照仕様は
 * BSD flock(2) / open(2) の O_SHLOCK / O_EXLOCK の
 * 公開仕様。待ちはパイプ待ちと同じ作法で、文脈を
 * ecall の位置で退避して他の走者へ番を回し、解放で
 * 起こして syscall をやり直す */

/* OFD が want (LOCK_SHARED / LOCK_EXCLUSIVE) を
 * 取れるか (自分の保持からの変換も含む) */
static int lock_can_take(struct ofd *o, int want)
{
    struct file_entity *ent = o->ent;
    if (want == LOCK_SHARED) {
        return ent->lock_ex == 0 || ent->lock_ex == o;
    }
    if (ent->lock_ex != 0 && ent->lock_ex != o) {
        return 0;
    }
    /* 共有保持者が自分だけなら昇格できる */
    return ent->lock_shared == 0 ||
           (o->lock == LOCK_SHARED && ent->lock_shared == 1);
}

/* ロックを付ける (変換含む)。排他を手放す変換では
 * 待ち手を起こす */
static void lock_apply(struct ofd *o, int want)
{
    struct file_entity *ent = o->ent;
    int wake = 0;
    if (o->lock == want) {
        return;
    }
    if (o->lock == LOCK_SHARED) {
        ent->lock_shared--;
    } else if (o->lock == LOCK_EXCLUSIVE) {
        ent->lock_ex = 0;
        wake = 1;  /* 降格: 共有待ちが進める */
    }
    if (want == LOCK_SHARED) {
        ent->lock_shared++;
    } else {
        ent->lock_ex = o;
    }
    o->lock = want;
    if (wake) {
        lock_wake_entity(entity_index(ent));
    }
}

/* 保持 OFD が、進めない段から参照されているか。
 * 今の段、exec で凍結中の祖先段、job_wait で待つ
 * 前面の段が対象 (待つと永久に進まないため) */
static int lock_holder_stuck(struct ofd *holder)
{
    int level, i;
    for (level = 0; level < VM_LEVELS; level++) {
        if (!uproc_is_level_stuck(level)) {
            continue;
        }
        if (pending_open[level] == holder) {
            return 1;
        }
        for (i = 0; i < MAX_FD; i++) {
            if (fd_tables[level][i].used &&
                fd_tables[level][i].ofd == holder) {
                return 1;
            }
        }
    }
    return 0;
}

/* 競合する保持者が進めない段にいるか (死活検出。
 * flock の仕様には無い KosabaOS の拡張) */
static int lock_deadlocked(struct ofd *o, int want)
{
    int i;
    for (i = 0; i < OFD_MAX; i++) {
        struct ofd *h = &ofds[i];
        if (!h->used || h == o || h->ent != o->ent ||
            h->lock == LOCK_NONE) {
            continue;
        }
        if (want == LOCK_SHARED && h->lock != LOCK_EXCLUSIVE) {
            continue;
        }
        if (lock_holder_stuck(h)) {
            return 1;
        }
    }
    return 0;
}

/* ロックを取る (変換含む)。nonblock でなければ
 * 解放まで待つ。戻り値: 1 = 走者を切り替えた
 * (syscall やり直しで再開)、0 = 完了で *result に
 * 0 か負の errno。変換に失敗・待ちの間、変換前の
 * 保持は保たれる */
static int lock_acquire(struct arch_trap_frame *frame, struct ofd *o,
                        int want, int nonblock, long *result)
{
    for (;;) {
        if (lock_can_take(o, want)) {
            lock_apply(o, want);
            *result = 0;
            return 0;
        }
        if (nonblock) {
            *result = -K_EWOULDBLOCK;
            return 0;
        }
        if (lock_deadlocked(o, want)) {
            *result = -K_EDEADLK;
            return 0;
        }
        if (uproc_lock_wait_block(frame, entity_index(o->ent))) {
            return 1;
        }
        /* 誰も走れない間はその場で回す (パイプ待ちと
         * 同じ。寝ている相手の起床や Ctrl-C を拾う) */
        if (signal_poll_input(frame)) {
            return 1;
        }
        if (sig_take_pending_cur()) {
            *result = -K_EINTR;
            return 0;
        }
        trap_poll_priority();
        sched_poll();
    }
}

/* flock (87) 本体。a1 は LOCK_SH 1 / LOCK_EX 2 /
 * LOCK_NB 4 / LOCK_UN 8 の組み合わせ (BSD の値)。
 * 戻り値: 1 = 走者を切り替えた、0 = 完了 */
int do_flock(struct arch_trap_frame *frame)
{
    uint64_t fd = arch_tf_arg(frame, 0);
    int op = (int)arch_tf_arg(frame, 1);
    int kinds = op & (1 | 2 | 8);
    struct ofd *o;
    long result;
    if (fd >= MAX_FD || !fd_table[fd].used) {
        arch_tf_set_ret(frame, (uint64_t)-K_EBADF);
        return 0;
    }
    o = fd_table[fd].ofd;
    if (o->kind != FD_KIND_FILE ||
        (op & ~(1 | 2 | 4 | 8)) != 0 ||
        (kinds != 1 && kinds != 2 && kinds != 8)) {
        arch_tf_set_ret(frame, (uint64_t)-K_EINVAL);
        return 0;
    }
    if (kinds == 8) {  /* LOCK_UN (NB 併記は無効として受ける) */
        lock_release_ofd(o);
        arch_tf_set_ret(frame, 0);
        return 0;
    }
    if (lock_acquire(frame, o,
                     kinds == 1 ? LOCK_SHARED : LOCK_EXCLUSIVE,
                     (op & 4) != 0, &result)) {
        return 1;
    }
    arch_tf_set_ret(frame, (uint64_t)result);
    return 0;
}

/* open_ex の仕上げ: ロック取得 → TRUNC → fd へ入れる。
 * ロック待ちで走者を切り替えたら 1 を返し、OFD は
 * pending_open に残して syscall やり直しで再開する。
 * ロック取得に失敗したら OFD を解放して fd は返さない
 * (作ったばかりの空ファイルは残る) */
static int open_ex_finish(struct arch_trap_frame *frame, struct ofd *o,
                          int flags)
{
    int want = flags & OPEN_EX_SHLOCK ? LOCK_SHARED :
               flags & OPEN_EX_EXLOCK ? LOCK_EXCLUSIVE :
               LOCK_NONE;
    if (want != LOCK_NONE) {
        long result;
        pending_open[uproc_cur_level()] = o;
        if (lock_acquire(frame, o, want,
                         (flags & OPEN_EX_NONBLOCK) != 0,
                         &result)) {
            return 1;  /* 待ち: pending から再開する */
        }
        pending_open[uproc_cur_level()] = 0;
        if (result != 0) {
            ofd_release(o);
            arch_tf_set_ret(frame, (uint64_t)result);
            return 0;
        }
    }
    if (flags & OPEN_EX_TRUNC) {
        long r = entity_truncate(o->ent, 0);
        if (r != 0) {
            ofd_release(o);  /* ロックもここで外れる */
            arch_tf_set_ret(frame, (uint64_t)r);
            return 0;
        }
    }
    arch_tf_set_ret(frame, (uint64_t)fd_install(o));
    if ((int64_t)arch_tf_arg(frame, 0) < 0) {
        ofd_release(o);
        arch_tf_set_ret(frame, (uint64_t)-K_EMFILE);
    }
    return 0;
}

/* open_ex (86) 本体。戻り値: 1 = 走者を切り替えた
 * (ロック待ち)、0 = 完了 (a0 に fd か負の errno) */
int do_open_ex(struct arch_trap_frame *frame)
{
    char name[PATH_MAX];
    char abs[PATH_MAX];
    struct vfs_classified c;
    struct vfs_vnode vn;
    struct ofd *o;
    int flags = (int)arch_tf_arg(frame, 1);
    int access = flags & 3;
    uint32_t mode = (uint32_t)arch_tf_arg(frame, 2) & 0777;
    int err = 0;
    int exists;

    if ((flags & ~OPEN_EX_KNOWN) != 0 || access == 3 ||
        ((flags & OPEN_EX_SHLOCK) && (flags & OPEN_EX_EXLOCK)) ||
        ((flags & OPEN_EX_EXCL) && !(flags & OPEN_EX_CREAT)) ||
        ((flags & OPEN_EX_TRUNC) && access == 0)) {
        arch_tf_set_ret(frame, (uint64_t)-K_EINVAL);
        return 0;
    }
    if (pending_open[uproc_cur_level()] != 0) {
        /* ロック待ちからの再開。作成・存在確認は
         * 済んでいるので、作った OFD から仕上げる */
        return open_ex_finish(frame,
                              pending_open[uproc_cur_level()],
                              flags);
    }
    if (uaccess_copy_string(arch_tf_arg(frame, 0), name, sizeof(name)) != 0) {
        arch_tf_set_ret(frame, (uint64_t)-K_EFAULT);
        return 0;
    }
    if (resolve_path(name, abs) != 0) {
        arch_tf_set_ret(frame, (uint64_t)-K_ENAMETOOLONG);
        return 0;
    }
    vfs_classify(abs, &c);
    if (c.is_point) {
        arch_tf_set_ret(frame, (uint64_t)-K_EISDIR);
        return 0;
    }
    if (str_eq(c.mnt->ops->name, "fat") &&
        fat_ensure_mounted() != 0) {
        arch_tf_set_ret(frame, (uint64_t)-K_EIO);  /* メディアが無い */
        return 0;
    }
    if (!fd_slot_available()) {
        arch_tf_set_ret(frame, (uint64_t)-K_EMFILE);
        return 0;
    }
    exists = vfs_lookup_rel(&c, &vn) == 0;
    if (exists && vn.type == VFS_TYPE_DIR) {
        arch_tf_set_ret(frame, (uint64_t)-K_EISDIR);
        return 0;
    }
    if (exists && vn.type == VFS_TYPE_CHR) {
        /* デバイスはアクセス方式だけを受ける */
        if (flags & (OPEN_EX_CREAT | OPEN_EX_EXCL |
                     OPEN_EX_TRUNC | OPEN_EX_APPEND |
                     OPEN_EX_SHLOCK | OPEN_EX_EXLOCK)) {
            arch_tf_set_ret(frame, (uint64_t)-K_EINVAL);
            return 0;
        }
        o = ofd_new_device(vn.u.dev, access, &err);
        if (o == 0) {
            arch_tf_set_ret(frame, (uint64_t)-err);
            return 0;
        }
        arch_tf_set_ret(frame, (uint64_t)fd_install(o));
        return 0;
    }
    if (exists) {
        /* 通常ファイル。順序は存在確認 → ロック取得 →
         * TRUNC (段1でロックが間に入る)。切り捨てで
         * 中身が消える前に、失敗する条件は全部見る */
        if ((flags & (OPEN_EX_CREAT | OPEN_EX_EXCL)) ==
            (OPEN_EX_CREAT | OPEN_EX_EXCL)) {
            arch_tf_set_ret(frame, (uint64_t)-K_EEXIST);
            return 0;
        }
        if ((c.mnt->flags & VFS_MNT_RDONLY) &&
            (access != 0 || (flags & OPEN_EX_TRUNC))) {
            arch_tf_set_ret(frame, (uint64_t)-K_EROFS);
            return 0;
        }
        if (is_kfs_image_abs(abs) &&
            (access != 0 || (flags & (OPEN_EX_TRUNC |
                                      OPEN_EX_CREAT)))) {
            arch_tf_set_ret(frame, (uint64_t)-K_EROFS);
            return 0;
        }
        if (!entity_available(&vn) || !ofd_available()) {
            arch_tf_set_ret(frame, (uint64_t)-K_ENOMEM);
            return 0;
        }
        o = ofd_new_file(&vn, access,
                         (flags & OPEN_EX_APPEND) != 0, &err);
        if (o == 0) {
            arch_tf_set_ret(frame, (uint64_t)-err);
            return 0;
        }
        return open_ex_finish(frame, o, flags);
    }
    /* 無いファイル */
    if (!(flags & OPEN_EX_CREAT)) {
        arch_tf_set_ret(frame, (uint64_t)-open_missing_errno(abs));
        return 0;
    }
    if (c.mnt->flags & VFS_MNT_RDONLY) {
        arch_tf_set_ret(frame, (uint64_t)-K_EROFS);
        return 0;
    }
    if (c.mnt->ops->create == 0 || is_mnt_child(abs)) {
        arch_tf_set_ret(frame, (uint64_t)-K_EINVAL);
        return 0;
    }
    if (!entity_available(0) || !ofd_available()) {
        arch_tf_set_ret(frame, (uint64_t)-K_ENOMEM);
        return 0;
    }
    {
        /* 親の有無と種類を先に分けてから作る。親があるのに
         * 作れない場合 (FAT の 8.3 名でない、表が満杯等) は
         * EINVAL に寄せる */
        char parent[PATH_MAX];
        struct vfs_vnode pvn;
        parent_abs(abs, parent);
        if (vfs_lookup_abs(parent, &pvn) != 0) {
            arch_tf_set_ret(frame, (uint64_t)-K_ENOENT);
            return 0;
        }
        if (pvn.type != VFS_TYPE_DIR) {
            arch_tf_set_ret(frame, (uint64_t)-K_ENOTDIR);
            return 0;
        }
        if (c.mnt->ops->create(c.mnt, c.rel, 1, mode, &vn) != 0) {
            arch_tf_set_ret(frame, (uint64_t)-K_EINVAL);
            return 0;
        }
    }
    o = ofd_new_file(&vn, access,
                     (flags & OPEN_EX_APPEND) != 0, &err);
    if (o == 0) {
        arch_tf_set_ret(frame, (uint64_t)-err);
        return 0;
    }
    return open_ex_finish(frame, o, flags);
}

/* fsync (88) 本体。保証は「デバイスへ出し終えた」
 * まで (doc/syscalls.md の 88 の節) */
void do_fsync(struct arch_trap_frame *frame)
{
    uint64_t fd = arch_tf_arg(frame, 0);
    struct ofd *o;
    if (fd >= MAX_FD || !fd_table[fd].used) {
        arch_tf_set_ret(frame, (uint64_t)-K_EBADF);
        return;
    }
    o = fd_table[fd].ofd;
    if (o->kind != FD_KIND_FILE) {
        arch_tf_set_ret(frame, (uint64_t)-K_EINVAL);
        return;
    }
    if (o->ent->vn.mnt->ops->sync == 0) {
        arch_tf_set_ret(frame, 0);  /* RAM / kfs: 確定するものが無い */
        return;
    }
    arch_tf_set_ret(frame, o->ent->vn.mnt->ops->sync(&o->ent->vn) == 0
            ? 0 : (uint64_t)-K_EIO);
}

/* ftruncate (89) 本体。位置は動かさない
 * (POSIX ftruncate の約束) */
void do_ftruncate(struct arch_trap_frame *frame)
{
    uint64_t fd = arch_tf_arg(frame, 0);
    int64_t length = (int64_t)arch_tf_arg(frame, 1);
    struct ofd *o;
    if (fd >= MAX_FD || !fd_table[fd].used) {
        arch_tf_set_ret(frame, (uint64_t)-K_EBADF);
        return;
    }
    o = fd_table[fd].ofd;
    if (o->kind != FD_KIND_FILE || o->access == 0 ||
        length < 0) {
        arch_tf_set_ret(frame, (uint64_t)-K_EINVAL);
        return;
    }
    arch_tf_set_ret(frame, (uint64_t)entity_truncate(o->ent, (uint64_t)length));
}


/* readv (68) 本体。fd の向きの検査と引数の検証を
 * 転送前に済ませ、行き先ごとの経路へ振り分ける。
 * 向きの規則は SYS_READ と同じ。戻り値: 1 = 走者を
 * 切り替えた、0 = 完了 (a0 に結果) */
int do_readv(struct arch_trap_frame *frame)
{
    uint64_t fd = arch_tf_arg(frame, 0);
    uint64_t total;
    unsigned char buf[256];
    uint64_t remain, n, done = 0;
    struct fd_entry *e;
    struct iov_iter it;

    if (fd >= MAX_FD || !fd_table[fd].used ||
        fd_table[fd].ofd->kind == FD_KIND_CONSOLE_OUT ||
        (fd_table[fd].ofd->kind == FD_KIND_DEVICE &&
         fd_table[fd].ofd->access == 1) ||
        (fd_table[fd].ofd->kind == FD_KIND_PIPE &&
         fd_table[fd].ofd->access != 0) ||
        (fd_table[fd].ofd->kind == FD_KIND_FILE &&
         fd_table[fd].ofd->access == 1)) {
        arch_tf_set_ret(frame, (uint64_t)-1);
        return 0;
    }
    e = &fd_table[fd];
    if (iov_validate(frame, &total) != 0) {
        arch_tf_set_ret(frame, (uint64_t)-1);
        return 0;
    }
    if (total == 0) {
        arch_tf_set_ret(frame, 0);  /* 待たずに 0 (read と同じ) */
        return 0;
    }
    if (e->ofd->kind == FD_KIND_PIPE) {
        return do_pipe_readv(frame, e, total);
    }
    if (e->ofd->kind == FD_KIND_DEVICE && e->ofd->dev != DEV_CONSOLE) {
        /* /dev/null は常に終端、/dev/zero は 0 の列を
         * 全バッファへ分けて埋める */
        if (e->ofd->dev == DEV_NULL) {
            arch_tf_set_ret(frame, 0);
            return 0;
        }
        {
            uint64_t k;
            for (k = 0; k < sizeof(buf); k++) {
                buf[k] = 0;
            }
        }
        iov_iter_init(&it, frame);
        while (done < total) {
            uint64_t chunk = total - done;
            if (chunk > sizeof(buf)) {
                chunk = sizeof(buf);
            }
            if (iov_scatter(&it, buf, chunk) != 0) {
                arch_tf_set_ret(frame, done > 0 ? done
                                           : (uint64_t)-1);
                return 0;
            }
            done += chunk;
        }
        arch_tf_set_ret(frame, done);
        return 0;
    }
    if (e->ofd->kind == FD_KIND_CONSOLE_IN ||
        e->ofd->kind == FD_KIND_DEVICE) {
        /* 両用 console もここ。待ちと仲裁は read と
         * 同じ経路 (do_console_read の iov_total) */
        return do_console_read(frame, 1, total);
    }
    /* 通常ファイル: 現在位置から順に埋め、終端で止める。
     * 大きさは実体が持つので、別 fd が伸ばした分も見える */
    remain = e->ofd->pos < e->ofd->ent->vn.size ? e->ofd->ent->vn.size - e->ofd->pos : 0;
    n = total < remain ? total : remain;
    iov_iter_init(&it, frame);
    while (done < n) {
        uint64_t chunk = n - done;
        uint64_t got;
        if (chunk > sizeof(buf)) {
            chunk = sizeof(buf);
        }
        got = e->ofd->ent->vn.mnt->ops->read != 0
                  ? e->ofd->ent->vn.mnt->ops->read(&e->ofd->ent->vn, e->ofd->pos + done,
                                         buf, chunk)
                  : 0;
        if (got == 0) {
            break;
        }
        if (iov_scatter(&it, buf, got) != 0) {
            arch_tf_set_ret(frame, done > 0 ? done : (uint64_t)-1);
            e->ofd->pos += done;
            return 0;
        }
        done += got;
    }
    e->ofd->pos += done;
    arch_tf_set_ret(frame, done);
    return 0;
}

/* writev (69) 本体。約束は do_readv と同じで、
 * 向きの規則は SYS_WRITE と同じ */
int do_writev(struct arch_trap_frame *frame)
{
    uint64_t fd = arch_tf_arg(frame, 0);
    uint64_t total, done = 0;
    unsigned char buf[256];
    struct fd_entry *e;
    struct iov_iter it;

    if (fd >= MAX_FD || !fd_table[fd].used ||
        fd_table[fd].ofd->kind == FD_KIND_CONSOLE_IN ||
        (fd_table[fd].ofd->kind == FD_KIND_DEVICE &&
         fd_table[fd].ofd->access == 0) ||
        (fd_table[fd].ofd->kind == FD_KIND_PIPE &&
         fd_table[fd].ofd->access != 1) ||
        (fd_table[fd].ofd->kind == FD_KIND_FILE &&
         fd_table[fd].ofd->access == 0)) {
        arch_tf_set_ret(frame, (uint64_t)-1);
        return 0;
    }
    e = &fd_table[fd];
    if (iov_validate(frame, &total) != 0) {
        arch_tf_set_ret(frame, (uint64_t)-1);
        return 0;
    }
    if (total == 0) {
        arch_tf_set_ret(frame, 0);  /* 読み手不在でも 0 (write と同じ) */
        return 0;
    }
    if (e->ofd->kind == FD_KIND_PIPE) {
        return do_pipe_writev(frame, e, total);
    }
    if (e->ofd->kind == FD_KIND_DEVICE && e->ofd->dev != DEV_CONSOLE) {
        /* /dev/null / /dev/zero への書き込みは捨てる */
        arch_tf_set_ret(frame, total);
        return 0;
    }
    iov_iter_init(&it, frame);
    if (e->ofd->kind == FD_KIND_CONSOLE_OUT ||
        e->ofd->kind == FD_KIND_DEVICE) {
        /* 両用 console もここ。転送の途中で待たないので、
         * 他の走者の出力は割り込まない */
        while (done < total) {
            uint64_t chunk = total - done;
            uint64_t k;
            if (chunk > sizeof(buf)) {
                chunk = sizeof(buf);
            }
            if (iov_gather(&it, buf, chunk) != 0) {
                arch_tf_set_ret(frame, done > 0 ? done
                                           : (uint64_t)-1);
                return 0;
            }
            for (k = 0; k < chunk; k++) {
                console_putc((char)buf[k]);
            }
            done += chunk;
        }
        arch_tf_set_ret(frame, done);
        return 0;
    }
    /* 通常ファイル: 現在位置へ順に書き、容量いっぱいで
     * 短く書けたら進んだ分を返す (write と同じ)。
     * APPEND 旗は 1 回の writev の直前に末尾へ寄せる */
    if (e->ofd->append) {
        e->ofd->pos = e->ofd->ent->vn.size;
    }
    while (done < total) {
        uint64_t chunk = total - done;
        uint64_t w;
        if (chunk > sizeof(buf)) {
            chunk = sizeof(buf);
        }
        if (iov_gather(&it, buf, chunk) != 0) {
            arch_tf_set_ret(frame, done > 0 ? done : (uint64_t)-1);
            e->ofd->pos += done;
            return 0;
        }
        w = e->ofd->ent->vn.mnt->ops->write != 0
                ? e->ofd->ent->vn.mnt->ops->write(&e->ofd->ent->vn, e->ofd->pos + done,
                                        buf, chunk)
                : 0;
        done += w;
        if (w < chunk) {
            break;  /* 容量いっぱい */
        }
    }
    e->ofd->pos += done;
    arch_tf_set_ret(frame, done);
    return 0;
}


void fd_sys_pipe(struct arch_trap_frame *frame)
{
    uint32_t fds[2];
    int i, rfd = -1, wfd = -1, idx = -1;
    uint64_t page;
    if (arch_tf_arg(frame, 1) != 0 ||
        !uaccess_range_ok(arch_tf_arg(frame, 0), sizeof(fds))) {
        arch_tf_set_ret(frame, (uint64_t)-1);
        return;
    }
    for (i = 3; i < MAX_FD; i++) {
        if (!fd_table[i].used) {
            if (rfd < 0) {
                rfd = i;
            } else {
                wfd = i;
                break;
            }
        }
    }
    for (i = 0; i < PIPE_MAX; i++) {
        if (!pipes[i].used) {
            idx = i;
            break;
        }
    }
    if (rfd < 0 || wfd < 0 || idx < 0) {
        arch_tf_set_ret(frame, (uint64_t)-1);
        return;
    }
    {
        int free_ofd = 0;
        for (i = 0; i < OFD_MAX && free_ofd < 2; i++) {
            if (!ofds[i].used) {
                free_ofd++;
            }
        }
        if (free_ofd < 2) {
            arch_tf_set_ret(frame, (uint64_t)-1);
            return;
        }
    }
    page = page_alloc();
    if (page == 0) {
        arch_tf_set_ret(frame, (uint64_t)-1);
        return;
    }
    pipes[idx].used = 1;
    pipes[idx].page = page;
    pipes[idx].head = 0;
    pipes[idx].tail = 0;
    pipes[idx].count = 0;
    pipes[idx].readers = 1;
    pipes[idx].writers = 1;
    pipes[idx].id = pipe_next_id++;
    for (i = 0; i < 2; i++) {
        struct fd_entry *e = &fd_table[i == 0 ? rfd : wfd];
        e->ofd = ofd_alloc(FD_KIND_PIPE, -1, i, idx, 0, 0);
        e->used = 1;
    }
    fds[0] = (uint32_t)rfd;
    fds[1] = (uint32_t)wfd;
    if (uaccess_copy_to_user(arch_tf_arg(frame, 0),
                     (const unsigned char *)fds,
                     sizeof(fds)) != 0) {
        fd_close_entry(&fd_table[rfd]);
        fd_close_entry(&fd_table[wfd]);
        arch_tf_set_ret(frame, (uint64_t)-1);
        return;
    }
    arch_tf_set_ret(frame, 0);
}

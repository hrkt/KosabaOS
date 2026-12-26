/* syscall.c -- システムコール共通ディスパッチと周辺 syscall 本体
 *
 * 仕様の正本は doc/syscalls.md。
 * トラップフレームと時刻・性能カウンタは arch_trap.h のアクセサ越しに扱い、
 * アーキテクチャ固有のレジスタ配置や CSR へは一切触れない。
 */

#include <stdint.h>
#include "syscall.h"
#include "trap.h"
#include "arch_trap.h"
#include "uaccess.h"
#include "path.h"
#include "fd.h"
#include "console.h"
#include "signal.h"
#include "uproc.h"
#include "audio.h"
#include "board.h"
#include "klog.h"
#include "proc.h"
#include "vm.h"
#include "fs.h"
#include "vfs.h"
#include "gfx.h"
#include "saver.h"
#include "input.h"
#include "ssd1315.h"
#include "bridge.h"
#include "display.h"
#include "version.h"
#if BOARD_FEATURE_LCD
#include "lcd.h"
#endif

/* 待ちのポーリングで回す周期仕事と、その優先の並び
 * (doc/realtime-design.md 原則1・原則5)。 */
#define POLL_WORK_AUDIO 0
#define POLL_WORK_COUNT 1

static const int poll_profile_default[POLL_WORK_COUNT] = {
    POLL_WORK_AUDIO,
};
static const int *poll_profile = poll_profile_default;
static int poll_profile_len = POLL_WORK_COUNT;

void trap_poll_priority(void)
{
    int i;
    for (i = 0; i < poll_profile_len; i++) {
        switch (poll_profile[i]) {
        case POLL_WORK_AUDIO:
            audio_poll_step();
            break;
        default:
            break;
        }
    }
}

/* ホストブリッジの交換 (syscall 59、doc/host-bridge-design.md
 * 段1)。仕様は doc/syscalls.md の 59 番とホストブリッジの節。
 *
 * 形はブロッキング交換 + 譲り: リクエストを送ったら応答が
 * 全部届くまで待つが、待ちの間は getc / sleep_ms と同じ
 * 作法で他の走者に番を回し (文脈は ecall の位置で保存して
 * 再開時に syscall をやり直す)、誰も走れなければ
 * trap_poll_priority と sched_poll を回しながら待つ。
 * カーネル全体は止まらない。
 *
 * やり直しに耐えるため、交換の途中状態はこの静的構造体に
 * 持つ。同時に使えるのは 1 走者だけで、使用中の他走者は
 * -3。持ち主が途中で死んだ場合もタイムアウトで状態は
 * 解ける (その間は -3 が返る)。
 *
 * 戻り値: 1 = 走者を切り替えた、0 = 完了 (frame の a0 に
 * 結果)。do_console_read と同じ約束。 */
#define BRIDGE_REQ_MAX 1024
#define BRIDGE_RESP_MAX (128 * 1024)
static struct {
    int busy;            /* 交換中か */
    int owner;           /* 持ち主の走者番号 */
    uint64_t deadline;   /* arch_time_raw() の期限 */
    uint64_t resp_va;    /* 応答バッファ (ユーザーの VA) */
    uint64_t resp_cap;   /* バッファの大きさ */
    uint64_t resp_stored; /* バッファへ書いた分 */
} bridge_xfer;

/* ホストブリッジの所有者が終わったら使用中状態を
 * リセットする (doc/signal-design.md 後始末)。
 * タイムアウトまで他走者を待たせない */
void bridge_reset_owner(int runner)
{
    if (bridge_xfer.busy && bridge_xfer.owner == runner) {
        bridge_reset();
        bridge_xfer.busy = 0;
    }
}

static int do_host_bridge(struct arch_trap_frame *frame)
{
    if (!bridge_present()) {
        arch_tf_set_ret(frame, (uint64_t)-1);
        return 0;
    }
    if (bridge_xfer.busy && bridge_xfer.owner != uproc_cur_runner()) {
        arch_tf_set_ret(frame, (uint64_t)-3);
        return 0;
    }
    if (!bridge_xfer.busy) {
        /* 交換の開始: 引数を確かめてリクエストを送る。
         * 応答バッファの範囲も待つ前に全部確かめる
         * (届いてから書けない、を避ける) */
        uint64_t req_va = arch_tf_arg(frame, 0);
        uint64_t req_len = arch_tf_arg(frame, 1);
        uint64_t resp_va = arch_tf_arg(frame, 2);
        uint64_t resp_cap = arch_tf_arg(frame, 3);
        uint64_t timeout_ms = arch_tf_arg(frame, 4);
        unsigned char req[BRIDGE_REQ_MAX];
        uint64_t i;
        if (req_len == 0 || req_len > BRIDGE_REQ_MAX ||
            resp_cap == 0 || resp_cap > BRIDGE_RESP_MAX ||
            !uaccess_range_ok(req_va, req_len) ||
            !uaccess_range_ok(resp_va, resp_cap) ||
            uaccess_copy_from_user(req, req_va, req_len) != 0) {
            arch_tf_set_ret(frame, (uint64_t)-1);
            return 0;
        }
        if (timeout_ms == 0) {
            timeout_ms = 15000;
        }
        if (timeout_ms > 60000) {
            timeout_ms = 60000;
        }
        bridge_reset();
        for (i = 0; i < req_len; i++) {
            bridge_send_byte(req[i]);
        }
        bridge_xfer.busy = 1;
        bridge_xfer.owner = uproc_cur_runner();
        bridge_xfer.deadline = arch_time_raw() +
            timeout_ms * (arch_time_freq() / 1000);
        bridge_xfer.resp_va = resp_va;
        bridge_xfer.resp_cap = resp_cap;
        bridge_xfer.resp_stored = 0;
        uproc_charge_runner();  /* 待ちに入る前に走っていた分を精算 */
    }
    for (;;) {
        /* 届いた分を応答バッファへ運ぶ。バッファが満杯に
         * なったら残りは読み捨てる (切り捨ての約束) */
        while (bridge_resp_ready()) {
            unsigned char buf[256];
            uint64_t n = 0;
            while (n < sizeof(buf) && bridge_resp_ready()) {
                buf[n++] = bridge_recv_byte();
            }
            if (bridge_xfer.resp_stored < bridge_xfer.resp_cap) {
                uint64_t room = bridge_xfer.resp_cap -
                                bridge_xfer.resp_stored;
                uint64_t take = n < room ? n : room;
                if (uaccess_copy_to_user(bridge_xfer.resp_va +
                                     bridge_xfer.resp_stored,
                                 buf, take) != 0) {
                    bridge_reset();
                    bridge_xfer.busy = 0;
                    arch_tf_set_ret(frame, (uint64_t)-1);
                    return 0;
                }
                bridge_xfer.resp_stored += take;
            }
        }
        if (bridge_resp_done()) {
            /* ホストが全部入れ終わり、FIFO も空 (上の
             * 運び出しで空になっている) */
            bridge_xfer.busy = 0;
            arch_tf_set_ret(frame, bridge_xfer.resp_stored);
            return 0;
        }
        if (arch_time_raw() >= bridge_xfer.deadline) {
            bridge_reset();
            bridge_xfer.busy = 0;
            arch_tf_set_ret(frame, (uint64_t)-2);
            return 0;
        }
        /* まだ届かない: 実行可能な他の走者に番を回す。
         * 自分の文脈は ecall の位置で保存し、戻ってきたら
         * syscall をやり直して続きを待つ */
        if (uproc_yield_to_any(frame)) {
            return 1;
        }
        /* 誰も走れない: 装填とスケジューラを回しながら待つ
         * (do_console_read の待ちと同じ形) */
        if (signal_poll_input(frame)) {
            return 1;
        }
        trap_poll_priority();
        sched_poll();
    }
}

int syscall_dispatch(struct arch_trap_frame *frame)
{
    uint64_t num = arch_tf_syscall_num(frame);

    switch (num) {
    case SYS_PUTC: {
        /* write(1) の 1 文字版と等価 (doc/syscalls.md の
         * 標準 fd の節)。fd 1 がコンソール出力 (初期値)
         * ならセッションの行き先で振り分け、ファイルへ
         * 向けられていればそのファイルへ書く。閉じている・
         * 読む向きなら文字を捨てる。戻り値は常に 0
         * (従来どおり)。カーネル自身の出力はここを
         * 通らない */
        char c = (char)arch_tf_arg(frame, 0);
        struct fd_entry *e = &fd_table[1];
        if (e->used && e->ofd->kind == FD_KIND_PIPE) {
            if (do_pipe_write(frame, e, 1)) {
                return 1;  /* 走者切り替え済み */
            }
            break;
        }
        if (e->used && (e->ofd->kind == FD_KIND_CONSOLE_OUT ||
                        (e->ofd->kind == FD_KIND_DEVICE &&
                         e->ofd->dev == DEV_CONSOLE && e->ofd->access != 0))) {
            console_putc(c);
        } else if (e->used && e->ofd->kind == FD_KIND_DEVICE &&
                   e->ofd->access != 0) {
            /* /dev/null / /dev/zero への putc は捨てる */
        } else if (e->used && e->ofd->kind == FD_KIND_FILE &&
                   e->ofd->access != 0) {
            unsigned char ch = (unsigned char)c;
            if (e->ofd->append) {
                e->ofd->pos = e->ofd->ent->vn.size;
            }
            uint64_t w = e->ofd->ent->vn.mnt->ops->write != 0
                ? e->ofd->ent->vn.mnt->ops->write(&e->ofd->ent->vn, e->ofd->pos, &ch, 1)
                : 0;
            e->ofd->pos += w;
        }
        arch_tf_set_ret(frame, 0);
        break;
    }
    case SYS_SLEEP_MS:
        if (uproc_sys_sleep_ms(frame)) {
            return 1;
        }
        break;
    case SYS_GETC: {
        /* read(0) の 1 文字版と等価 (doc/syscalls.md の
         * 標準 fd の節)。fd 0 の行き先で振り分ける:
         * コンソール入力なら従来の待ち、ファイルなら
         * 位置から 1 バイト (終端は -1)、閉じている・
         * 書く向きなら -1 */
        struct fd_entry *e = &fd_table[0];
        if (e->used && e->ofd->kind == FD_KIND_PIPE) {
            if (do_pipe_read(frame, e, 1)) {
                return 1;  /* 走者切り替え済み */
            }
        } else if (e->used && (e->ofd->kind == FD_KIND_CONSOLE_IN ||
                        (e->ofd->kind == FD_KIND_DEVICE &&
                         e->ofd->dev == DEV_CONSOLE && e->ofd->access != 1))) {
            if (do_console_read(frame, 0, 0)) {
                return 1;  /* 走者切り替え済み */
            }
        } else if (e->used && e->ofd->kind == FD_KIND_DEVICE &&
                   e->ofd->access != 1) {
            /* /dev/null は終端 (-1)、/dev/zero は 0 バイト */
            arch_tf_set_ret(frame, e->ofd->dev == DEV_ZERO
                                  ? 0
                                  : (uint64_t)-1);
        } else if (e->used && e->ofd->kind == FD_KIND_FILE &&
                   e->ofd->access != 1) {
            unsigned char ch;
            uint64_t got = e->ofd->ent->vn.mnt->ops->read != 0
                ? e->ofd->ent->vn.mnt->ops->read(&e->ofd->ent->vn, e->ofd->pos, &ch, 1)
                : 0;
            if (got == 0) {
                arch_tf_set_ret(frame, (uint64_t)-1);  /* 終端 */
            } else {
                e->ofd->pos += got;
                arch_tf_set_ret(frame, (uint64_t)ch);
            }
        } else {
            arch_tf_set_ret(frame, (uint64_t)-1);
        }
        break;
    }
    case SYS_EXIT:
        return uproc_sys_exit(frame);
    case SYS_OPEN: {
        /* a1 = アクセス方式 (0 = 読み専用、1 = 書き専用、
         * 2 = 両用。doc/dev-design.md 段1)。書き専用・両用は
         * 当面デバイスファイルだけに許し、通常ファイルは
         * create (9) と open_ex (86) を正とする */
        char name[PATH_MAX];
        char abs[PATH_MAX];
        int access = (int)arch_tf_arg(frame, 1);
        int err = 0;
        struct vfs_vnode vn;
        struct ofd *o;
        if (access < 0 || access > 2 ||
            uaccess_copy_string(arch_tf_arg(frame, 0), name, sizeof(name)) != 0 ||
            resolve_path(name, abs) != 0 ||
            vfs_lookup_abs(abs, &vn) != 0) {
            arch_tf_set_ret(frame, (uint64_t)-1);
            break;
        }
        if (vn.type == VFS_TYPE_CHR) {
            o = ofd_new_device(vn.u.dev, access, &err);
        } else if (vn.type == VFS_TYPE_REG && access == 0) {
            o = ofd_new_file(&vn, access, 0, &err);
        } else {
            arch_tf_set_ret(frame, (uint64_t)-1);
            break;
        }
        if (o == 0) {
            arch_tf_set_ret(frame, (uint64_t)-1);
            break;
        }
        /* 割り当ては 3 番から (0/1/2 は標準 fd 用に予約) */
        arch_tf_set_ret(frame, (uint64_t)fd_install(o));
        if ((int64_t)arch_tf_arg(frame, 0) < 0) {
            ofd_release(o);
        }
        break;
    }
    case SYS_READ: {
        uint64_t fd = arch_tf_arg(frame, 0);
        uint64_t max = arch_tf_arg(frame, 2);
        unsigned char buf[256];
        uint64_t remain, n, done = 0;
        if (fd >= MAX_FD || !fd_table[fd].used ||
            fd_table[fd].ofd->kind == FD_KIND_CONSOLE_OUT ||
            (fd_table[fd].ofd->kind == FD_KIND_DEVICE &&
             fd_table[fd].ofd->access == 1)) {
            /* 書き専用で開いたデバイスからは読めない */
            arch_tf_set_ret(frame, (uint64_t)-1);
            break;
        }
        if (fd_table[fd].ofd->kind == FD_KIND_PIPE) {
            if (do_pipe_read(frame, &fd_table[fd], 0)) {
                return 1;  /* 走者切り替え済み */
            }
            break;
        }
        if (fd_table[fd].ofd->kind == FD_KIND_DEVICE &&
            fd_table[fd].ofd->dev != DEV_CONSOLE) {
            /* /dev/null は常に終端、/dev/zero は 0 の列。
             * 状態を持たないので位置も進めない */
            if (max > 0 && !uaccess_range_ok(arch_tf_arg(frame, 1), max)) {
                arch_tf_set_ret(frame, (uint64_t)-1);
                break;
            }
            if (fd_table[fd].ofd->dev == DEV_NULL) {
                arch_tf_set_ret(frame, 0);
                break;
            }
            while (done < max) {
                uint64_t chunk = max - done;
                uint64_t k;
                if (chunk > sizeof(buf)) {
                    chunk = sizeof(buf);
                }
                for (k = 0; k < chunk; k++) {
                    buf[k] = 0;
                }
                if (uaccess_copy_to_user(arch_tf_arg(frame, 1) + done, buf,
                                 chunk) != 0) {
                    arch_tf_set_ret(frame, (uint64_t)-1);
                    done = (uint64_t)-1;
                    break;
                }
                done += chunk;
            }
            if (done != (uint64_t)-1) {
                arch_tf_set_ret(frame, done);
            }
            break;
        }
        if (fd_table[fd].ofd->kind == FD_KIND_CONSOLE_IN ||
            fd_table[fd].ofd->kind == FD_KIND_DEVICE) {
            /* 両用 console もここ (読み側は標準入力と同じ) */
            /* コンソール入力: getc と同じ待ちで読む
             * (do_console_read)。最大バイト数 0 は
             * 待たずに 0。バッファの範囲は待つ前に
             * 確かめる (文字を消費してから失敗しない) */
            if (max == 0) {
                arch_tf_set_ret(frame, 0);
                break;
            }
            if (!uaccess_range_ok(arch_tf_arg(frame, 1), max)) {
                arch_tf_set_ret(frame, (uint64_t)-1);
                break;
            }
            if (do_console_read(frame, 1, 0)) {
                return 1;  /* 走者切り替え済み */
            }
            break;
        }
        if (fd_table[fd].ofd->access == 1) {
            arch_tf_set_ret(frame, (uint64_t)-1);
            break;
        }
        remain = fd_table[fd].ofd->pos < fd_table[fd].ofd->ent->vn.size
                     ? fd_table[fd].ofd->ent->vn.size - fd_table[fd].ofd->pos
                     : 0;
        n = max < remain ? max : remain;
        /* ファイルからは位置指定 (fs_read_at / fat_read_at) で
         * 小分けに読み、ユーザーメモリへ運ぶ
         * (データは連続とは限らない) */
        while (done < n) {
            uint64_t chunk = n - done;
            uint64_t got;
            if (chunk > sizeof(buf)) {
                chunk = sizeof(buf);
            }
            got = fd_table[fd].ofd->ent->vn.mnt->ops->read != 0
                      ? fd_table[fd].ofd->ent->vn.mnt->ops->read(
                            &fd_table[fd].ofd->ent->vn,
                            fd_table[fd].ofd->pos + done, buf, chunk)
                      : 0;
            if (got == 0) {
                break;
            }
            if (uaccess_copy_to_user(arch_tf_arg(frame, 1) + done, buf, got) != 0) {
                arch_tf_set_ret(frame, (uint64_t)-1);
                done = (uint64_t)-1;
                break;
            }
            done += got;
        }
        if (done != (uint64_t)-1) {
            fd_table[fd].ofd->pos += done;
            arch_tf_set_ret(frame, done);
        }
        break;
    }
    case SYS_CLOSE: {
        uint64_t fd = arch_tf_arg(frame, 0);
        if (fd >= MAX_FD || !fd_table[fd].used) {
            arch_tf_set_ret(frame, (uint64_t)-1);
        } else {
            /* SD の書き込み用 fd は、閉じるときに目録への
             * 書き戻しまで済ませる (書き込み対応 段2/3)。
             * パイプは参照を減らして相手側の待ちを起こす。
             * SD の書き戻しが失敗したら -1 を返す */
            arch_tf_set_ret(frame, (uint64_t)fd_close_entry(&fd_table[fd]));
        }
        break;
    }
    case SYS_READDIR: {
        /* a0 = 番号、a1 = 名前バッファ (32 バイト)、
         * a2 = ディレクトリのパス (NULL なら cwd)。
         * 戻り値: 1 = ファイル、2 = ディレクトリ、
         * 3 = 実行ビットのあるファイル、0 = 終わり、
         * -1 = そのディレクトリは無い。symlink は当面
         * 1 として返す (区別は段2、doc/kosaba-fs-design.md)。
         * バッファには要素名だけが入る */
        char dirbuf[PATH_MAX];
        char abs[PATH_MAX];
        char namebuf[32];
        uint64_t len = 0;
        int type = VFS_TYPE_REG;
        uint32_t mode = 0;
        int r;
        struct vfs_classified c;
        if (arch_tf_arg(frame, 2) != 0) {
            if (uaccess_copy_string(arch_tf_arg(frame, 2), dirbuf,
                                 sizeof(dirbuf)) != 0 ||
                resolve_path(dirbuf, abs) != 0) {
                arch_tf_set_ret(frame, (uint64_t)-1);
                break;
            }
        } else if (resolve_path(".", abs) != 0) {
            arch_tf_set_ret(frame, (uint64_t)-1);
            break;
        }
        vfs_classify(abs, &c);
        r = c.mnt->ops->readdir != 0
                ? c.mnt->ops->readdir(c.mnt, c.rel,
                                      (int)arch_tf_arg(frame, 0),
                                      namebuf, &type, &mode)
                : -1;
        if (r == 0 && c.mnt == &vfs_mounts[0]) {
            /* RAM FS の実体の子が尽きたら、親ディレクトリが
             * 一致するマウント点を合成の子として表の順に
             * 足す。ルートでは dev / etc / usr、/mnt では
             * sd がこれに当たる (doc/namespace-design.md) */
            int count = 0;
            int syn;
            int mi;
            char dummy[32];
            int dt;
            uint32_t dm;
            const char *nm = 0;
            if (c.mnt->ops->readdir(c.mnt, c.rel, 0, dummy,
                                    &dt, &dm) < 0 &&
                !c.is_point) {
                /* ディレクトリ自体が無い */
                arch_tf_set_ret(frame, (uint64_t)-1);
                break;
            }
            while (c.mnt->ops->readdir(c.mnt, c.rel, count, dummy,
                                       &dt, &dm) == 1) {
                count++;
            }
            syn = (int)arch_tf_arg(frame, 0) - count;
            for (mi = 1; mi < VFS_MOUNT_COUNT && syn >= 0; mi++) {
                const char *point = vfs_mounts[mi].point;
                int plen = 0, alen = 0, same = 1, k;
                const char *last = point;
                for (k = 0; point[k] != '\0'; k++) {
                    if (point[k] == '/') {
                        last = point + k;
                    }
                }
                plen = (int)(last - point);
                if (plen == 0) {
                    plen = 1;
                }
                while (abs[alen] != '\0') {
                    alen++;
                }
                if (alen != plen) {
                    continue;
                }
                for (k = 0; k < plen; k++) {
                    if (abs[k] != point[k]) {
                        same = 0;
                        break;
                    }
                }
                if (!same) {
                    continue;
                }
                if (syn == 0) {
                    nm = last + 1;
                    break;
                }
                syn--;
            }
            if (nm == 0) {
                arch_tf_set_ret(frame, 0);
                break;
            }
            {
                int k = 0;
                while (nm[k] != '\0') {
                    namebuf[k] = nm[k];
                    k++;
                }
                namebuf[k] = '\0';
            }
            type = VFS_TYPE_DIR;
            mode = FS_MODE_DIR;
            r = 1;
        }
        if (r <= 0) {
            arch_tf_set_ret(frame, (uint64_t)r);
            break;
        }
        while (namebuf[len] != '\0') {
            len++;
        }
        if (uaccess_copy_to_user(arch_tf_arg(frame, 1),
                         (const unsigned char *)namebuf,
                         len + 1) != 0) {
            arch_tf_set_ret(frame, (uint64_t)-1);
            break;
        }
        arch_tf_set_ret(frame, type == VFS_TYPE_DIR
                              ? 2
                              : ((mode & FS_MODE_X) ? 3 : 1));
        break;
    }
    case SYS_EXEC:
    case SYS_EXEC_ARGV:
        if (uproc_cur_runner() != 0) {
            /* bg ジョブからの exec は作らない (入れ子に
             * しない、doc/jobs-design.md の割り切り) */
            arch_tf_set_ret(frame, (uint64_t)-1);
            break;
        }
        if (uproc_do_exec(frame, num == SYS_EXEC_ARGV)) {
            return 1;  /* sepc は do_exec が子の入口に設定済み */
        }
        break;  /* 失敗時は通常どおり sepc を進めて戻る */
    case SYS_TASKS: {
        char kbuf[1024];
        int n;
        proc_charge_now();  /* カーネルタスクの CPU を精算 */
        uproc_charge_runner();    /* 走者の CPU も精算 */
        n = proc_list(kbuf, sizeof(kbuf));
        n = uproc_tasks_append_runners(kbuf, n, sizeof(kbuf));
        if (uaccess_copy_to_user(arch_tf_arg(frame, 0),
                         (const unsigned char *)kbuf,
                         (uint64_t)n) != 0) {
            arch_tf_set_ret(frame, (uint64_t)-1);
        } else {
            arch_tf_set_ret(frame, (uint64_t)n);
        }
        break;
    }
    case SYS_JOB_RUN:
    case SYS_JOB_RUN_ARGV:
    case SYS_JOB_LIST:
    case SYS_JOB_WAIT:
    case SYS_JOB_KILL:
        /* ジョブ管理はコンソールの前面プログラムだけの
         * 仕事。段4 でシェルは getty の exec の子 (深さ 1)
         * になったので、深さは問わず前面であることを見る。
         * ジョブの中からは使えない */
        if (uproc_cur_runner() != 0) {
            arch_tf_set_ret(frame, (uint64_t)-1);
            break;
        }
        if (num == SYS_JOB_RUN || num == SYS_JOB_RUN_ARGV) {
            uproc_do_job_run(frame, num == SYS_JOB_RUN_ARGV);
        } else if (num == SYS_JOB_LIST) {
            uproc_do_job_list(frame);
        } else if (num == SYS_JOB_KILL) {
            do_job_kill(frame);
        } else if (uproc_do_job_wait(frame)) {
            return 1;  /* 待ちに入って対象へ切り替え済み */
        }
        break;
    case SYS_UNLINK: {
        /* 開いているファイルは消せない (割り切り)。
         * マウント点・名前空間の幹・マウント中の
         * KOSABA.IMG は消せない。操作表に unlink が無い
         * 相手 (dev、読み専用 kfs) は -1 */
        char name[PATH_MAX];
        char abs[PATH_MAX];
        struct vfs_classified c;
        struct vfs_vnode vn;
        if (uaccess_copy_string(arch_tf_arg(frame, 0), name, sizeof(name)) != 0 ||
            resolve_path(name, abs) != 0) {
            arch_tf_set_ret(frame, (uint64_t)-1);
            break;
        }
        vfs_classify(abs, &c);
        if (c.is_point || is_trunk(abs) || is_kfs_image_abs(abs) ||
            c.mnt->ops->unlink == 0 ||
            vfs_lookup_rel(&c, &vn) != 0 ||
            vn.type == VFS_TYPE_DIR || file_is_open(&vn, 0)) {
            arch_tf_set_ret(frame, (uint64_t)-1);
            break;
        }
        arch_tf_set_ret(frame, (uint64_t)c.mnt->ops->unlink(c.mnt, c.rel));
        break;
    }
    case SYS_MKDIR: {
        char name[PATH_MAX];
        char abs[PATH_MAX];
        struct vfs_classified c;
        if (uaccess_copy_string(arch_tf_arg(frame, 0), name, sizeof(name)) != 0 ||
            resolve_path(name, abs) != 0) {
            arch_tf_set_ret(frame, (uint64_t)-1);
            break;
        }
        vfs_classify(abs, &c);
        if (c.is_point || is_trunk(abs) || is_mnt_child(abs) ||
            c.mnt->ops->mkdir == 0) {
            arch_tf_set_ret(frame, (uint64_t)-1);
        } else {
            arch_tf_set_ret(frame, (uint64_t)c.mnt->ops->mkdir(c.mnt, c.rel));
        }
        break;
    }
    case SYS_RMDIR: {
        char name[PATH_MAX];
        char abs[PATH_MAX];
        struct vfs_classified c;
        if (uaccess_copy_string(arch_tf_arg(frame, 0), name, sizeof(name)) != 0 ||
            resolve_path(name, abs) != 0) {
            arch_tf_set_ret(frame, (uint64_t)-1);
            break;
        }
        if (str_eq(abs, proc_cwd())) {
            arch_tf_set_ret(frame, (uint64_t)-1);  /* 自分の cwd は消せない */
            break;
        }
        vfs_classify(abs, &c);
        if (c.is_point || is_trunk(abs) || c.mnt->ops->rmdir == 0) {
            arch_tf_set_ret(frame, (uint64_t)-1);
        } else {
            arch_tf_set_ret(frame, (uint64_t)c.mnt->ops->rmdir(c.mnt, c.rel));
        }
        break;
    }
    case SYS_CHDIR: {
        char name[PATH_MAX];
        char abs[PATH_MAX];
        struct vfs_vnode vn;
        if (uaccess_copy_string(arch_tf_arg(frame, 0), name, sizeof(name)) != 0 ||
            resolve_path(name, abs) != 0 ||
            vfs_lookup_abs(abs, &vn) != 0 ||
            vn.type != VFS_TYPE_DIR) {
            arch_tf_set_ret(frame, (uint64_t)-1);
            break;
        }
        proc_set_cwd(abs);
        arch_tf_set_ret(frame, 0);
        break;
    }
    case SYS_GETCWD: {
        const char *cwd = proc_cwd();
        uint64_t len = 0;
        while (cwd[len] != '\0') {
            len++;
        }
        len++;  /* NUL まで含めた長さ */
        if (arch_tf_arg(frame, 1) < len ||
            uaccess_copy_to_user(arch_tf_arg(frame, 0),
                         (const unsigned char *)cwd, len) != 0) {
            arch_tf_set_ret(frame, (uint64_t)-1);
            break;
        }
        arch_tf_set_ret(frame, len);
        break;
    }
    case SYS_KERNEL_VERSION: {
        /* カーネルのバージョン文字列 (doc/syscalls.md の
         * 35 番)。getcwd と同じ流儀で、NUL 込みの長さを
         * 返す。ブートログの version: 行と同じ文字列で、
         * uname がブート後の確認に使う */
        const char *ver = KERNEL_VERSION_STRING;
        uint64_t len = 0;
        while (ver[len] != '\0') {
            len++;
        }
        len++;  /* NUL まで含めた長さ */
        if (arch_tf_arg(frame, 1) < len ||
            uaccess_copy_to_user(arch_tf_arg(frame, 0),
                         (const unsigned char *)ver, len) != 0) {
            arch_tf_set_ret(frame, (uint64_t)-1);
            break;
        }
        arch_tf_set_ret(frame, len);
        break;
    }
    case SYS_CHMOD: {
        /* モード設定 (60)。操作表に chmod が無い相手
         * (FAT、読み専用 kfs、dev) は -1 */
        char name[PATH_MAX];
        char abs[PATH_MAX];
        struct vfs_classified c;
        if (uaccess_copy_string(arch_tf_arg(frame, 0), name, sizeof(name)) != 0 ||
            resolve_path(name, abs) != 0 ||
            arch_tf_arg(frame, 1) > 0777) {
            arch_tf_set_ret(frame, (uint64_t)-1);
            break;
        }
        vfs_classify(abs, &c);
        if (c.is_point || is_trunk(abs) || c.mnt->ops->chmod == 0) {
            arch_tf_set_ret(frame, (uint64_t)-1);
            break;
        }
        {
            uint64_t r = (uint64_t)c.mnt->ops->chmod(
                c.mnt, c.rel, (uint32_t)arch_tf_arg(frame, 1));
            arch_tf_set_ret(frame, r);
            if (r == 0) {
                /* 開いている実体の写しにも新しいモードを映す */
                struct vfs_vnode vn;
                struct file_entity *ent;
                if (vfs_lookup_rel(&c, &vn) == 0 &&
                    (ent = entity_find(&vn)) != 0) {
                    ent->vn.mode = vn.mode;
                }
            }
        }
        break;
    }
    case SYS_FILE_MODE: {
        /* モード照会 (61)。Nish のコマンド解決が実行できる
         * 候補かを知るための口。FAT 配下は別名から合成 */
        char name[PATH_MAX];
        char abs[PATH_MAX];
        if (uaccess_copy_string(arch_tf_arg(frame, 0), name, sizeof(name)) != 0 ||
            resolve_path(name, abs) != 0) {
            arch_tf_set_ret(frame, (uint64_t)-1);
            break;
        }
        arch_tf_set_ret(frame, (uint64_t)mode_of_abs(abs));
        break;
    }
    case SYS_FSTAT: {
        /* fstat (64、doc/stat-design.md 段1): 開いている fd の
         * ファイル情報を 64 バイト固定レイアウトで書く。
         * 位置は動かさない (代用実装の lseek 往復との差) */
        struct kstat st;
        uint64_t fd = arch_tf_arg(frame, 0);
        if (fd >= MAX_FD || stat_of_fd(&fd_table[fd], &st) != 0 ||
            uaccess_copy_to_user(arch_tf_arg(frame, 1),
                         (const unsigned char *)&st,
                         KSTAT_SIZE) != 0) {
            arch_tf_set_ret(frame, (uint64_t)-1);
            break;
        }
        arch_tf_set_ret(frame, 0);
        break;
    }
    case SYS_STAT: {
        /* stat (65): パスのファイル情報。flags は当面 0 のみ
         * (ビット 0 は将来の lstat 相当用に予約し、未知ビットは
         * 黙って無視せず -1) */
        char name[PATH_MAX];
        char abs[PATH_MAX];
        struct kstat st;
        if (arch_tf_arg(frame, 2) != 0 ||
            uaccess_copy_string(arch_tf_arg(frame, 0), name, sizeof(name)) != 0 ||
            resolve_path(name, abs) != 0 ||
            stat_of_abs(abs, &st) != 0 ||
            uaccess_copy_to_user(arch_tf_arg(frame, 1),
                         (const unsigned char *)&st,
                         KSTAT_SIZE) != 0) {
            arch_tf_set_ret(frame, (uint64_t)-1);
            break;
        }
        arch_tf_set_ret(frame, 0);
        break;
    }
    case SYS_PIPE:
        fd_sys_pipe(frame);
        break;
    case SYS_READV: {
        /* readv (68): a0 = fd、a1 = iovec 配列、
         * a2 = iovcnt。仕様は doc/syscalls.md の
         * readv / writev の節 */
        if (do_readv(frame)) {
            return 1;  /* 走者切り替え済み */
        }
        break;
    }
    case SYS_WRITEV: {
        /* writev (69): 引数は readv と同じ形 */
        if (do_writev(frame)) {
            return 1;  /* 走者切り替え済み */
        }
        break;
    }
    case SYS_CREATE: {
        /* a1 = 方式: 0 = 切り捨て、1 = 追記用に開く
         * (Nish の >> 用)。相手の操作表に create が無ければ
         * -1 (デバイス、読み専用 kfs)。マウント点と
         * マウント中の KOSABA.IMG 自身も開けない。
         * APPEND 旗は付けない (書くたび末尾へ寄せる形は
         * open_ex (86) の APPEND。従来の lseek で末尾へ
         * 寄せてから書く形はそのまま使える) */
        char name[PATH_MAX];
        char abs[PATH_MAX];
        int append;
        int err = 0;
        struct vfs_vnode vn;
        struct vfs_classified c;
        struct ofd *o;
        if (arch_tf_arg(frame, 1) > 1) {
            arch_tf_set_ret(frame, (uint64_t)-1);
            break;
        }
        append = (int)arch_tf_arg(frame, 1);
        if (uaccess_copy_string(arch_tf_arg(frame, 0), name, sizeof(name)) != 0 ||
            resolve_path(name, abs) != 0) {
            arch_tf_set_ret(frame, (uint64_t)-1);
            break;
        }
        vfs_classify(abs, &c);
        if (c.is_point || is_mnt_child(abs) || is_kfs_image_abs(abs) ||
            c.mnt->ops->create == 0 || !fd_slot_available()) {
            arch_tf_set_ret(frame, (uint64_t)-1);
            break;
        }
        if (vfs_lookup_rel(&c, &vn) == 0 &&
            vn.type == VFS_TYPE_REG &&
            entity_find(&vn) != 0) {
            /* 開いているファイル: 実体に対して切り捨てる
             * (相手側の create で鎖を返すと、開いている
             * fd の実体と食い違うため) */
            o = ofd_new_file(&vn, 1, 0, &err);
            if (o == 0) {
                arch_tf_set_ret(frame, (uint64_t)-1);
                break;
            }
            if (!append && entity_truncate(o->ent, 0) != 0) {
                ofd_release(o);
                arch_tf_set_ret(frame, (uint64_t)-1);
                break;
            }
        } else {
            if (c.mnt->ops->create(c.mnt, c.rel, append,
                                   FS_MODE_FILE, &vn) != 0) {
                arch_tf_set_ret(frame, (uint64_t)-1);
                break;
            }
            o = ofd_new_file(&vn, 1, 0, &err);
            if (o == 0) {
                arch_tf_set_ret(frame, (uint64_t)-1);
                break;
            }
        }
        arch_tf_set_ret(frame, (uint64_t)fd_install(o));
        if ((int64_t)arch_tf_arg(frame, 0) < 0) {
            ofd_release(o);
        }
        break;
    }
    case SYS_WRITE: {
        uint64_t fd = arch_tf_arg(frame, 0);
        uint64_t len = arch_tf_arg(frame, 2);
        unsigned char buf[256];
        uint64_t done = 0;
        if (fd >= MAX_FD || !fd_table[fd].used ||
            fd_table[fd].ofd->kind == FD_KIND_CONSOLE_IN ||
            (fd_table[fd].ofd->kind == FD_KIND_DEVICE &&
             fd_table[fd].ofd->access == 0)) {
            /* 読み専用で開いたデバイスへは書けない */
            arch_tf_set_ret(frame, (uint64_t)-1);
            break;
        }
        if (fd_table[fd].ofd->kind == FD_KIND_PIPE) {
            if (do_pipe_write(frame, &fd_table[fd], 0)) {
                return 1;  /* 走者切り替え済み */
            }
            break;
        }
        if (fd_table[fd].ofd->kind == FD_KIND_DEVICE &&
            fd_table[fd].ofd->dev != DEV_CONSOLE) {
            /* /dev/null / /dev/zero への書き込みは捨てて
             * バイト数を返す。ポインタだけは確かめる */
            if (len > 0 && !uaccess_range_ok(arch_tf_arg(frame, 1), len)) {
                arch_tf_set_ret(frame, (uint64_t)-1);
            } else {
                arch_tf_set_ret(frame, len);
            }
            break;
        }
        if (fd_table[fd].ofd->kind == FD_KIND_CONSOLE_OUT ||
            fd_table[fd].ofd->kind == FD_KIND_DEVICE) {
            /* 両用 console もここ (書き側は標準出力と同じ) */
            /* コンソール出力: 全バイトを putc と同じ経路へ
             * 出す。ユーザーメモリから小分けに運ぶ */
            while (done < len) {
                uint64_t chunk = len - done;
                uint64_t k;
                if (chunk > sizeof(buf)) {
                    chunk = sizeof(buf);
                }
                if (uaccess_copy_from_user(buf, arch_tf_arg(frame, 1) + done,
                                   chunk) != 0) {
                    arch_tf_set_ret(frame, (uint64_t)-1);
                    done = (uint64_t)-1;
                    break;
                }
                for (k = 0; k < chunk; k++) {
                    console_putc((char)buf[k]);
                }
                done += chunk;
            }
            if (done != (uint64_t)-1) {
                arch_tf_set_ret(frame, done);
            }
            break;
        }
        if (fd_table[fd].ofd->access == 0) {
            arch_tf_set_ret(frame, (uint64_t)-1);
            break;
        }
        /* APPEND 旗は書く直前に末尾へ寄せる
         * (doc/syscalls.md の 86 の節。バッファの範囲は
         * 先に確かめ、失敗で位置だけ動かさない) */
        if (fd_table[fd].ofd->append && len > 0) {
            if (!uaccess_range_ok(arch_tf_arg(frame, 1), len)) {
                arch_tf_set_ret(frame, (uint64_t)-1);
                break;
            }
            fd_table[fd].ofd->pos =
                fd_table[fd].ofd->ent->vn.size;
        }
        /* ユーザーメモリから小分けに運んでファイルへ書く */
        while (done < len) {
            uint64_t chunk = len - done;
            uint64_t w;
            if (chunk > sizeof(buf)) {
                chunk = sizeof(buf);
            }
            if (uaccess_copy_from_user(buf, arch_tf_arg(frame, 1) + done, chunk) != 0) {
                arch_tf_set_ret(frame, (uint64_t)-1);
                done = (uint64_t)-1;
                break;
            }
            /* 書き先は RAM FS か SD (FAT) かで振り分ける。
             * どちらも「fd の現在位置へ書く」意味づけは同じ
             * (位置指定の書き込み、FS 再設計 段3) */
            w = fd_table[fd].ofd->ent->vn.mnt->ops->write != 0
                    ? fd_table[fd].ofd->ent->vn.mnt->ops->write(
                          &fd_table[fd].ofd->ent->vn,
                          fd_table[fd].ofd->pos + done, buf, chunk)
                    : 0;
            done += w;
            if (w < chunk) {
                break;  /* 容量いっぱい */
            }
        }
        if (done != (uint64_t)-1) {
            fd_table[fd].ofd->pos += done;
            arch_tf_set_ret(frame, done);
        }
        break;
    }
    case SYS_LSEEK: {
        /* a0 = fd、a1 = オフセット (符号付き)、a2 = 基準
         * (0 = 先頭、1 = 現在位置、2 = 末尾)。新しい位置を
         * a0 に返す。結果が負になる移動・基準の不正・fd の
         * 不正は -1 で、そのとき位置は変わらない。末尾より
         * 後にも動かせる (書かずに閉じればファイルは伸び
         * ない)。仕様は doc/syscalls.md の 17 番 */
        uint64_t fd = arch_tf_arg(frame, 0);
        int64_t off = (int64_t)arch_tf_arg(frame, 1);
        int64_t base, np;

        if (fd >= MAX_FD || !fd_table[fd].used ||
            fd_table[fd].ofd->kind != FD_KIND_FILE) {
            /* コンソールの fd に位置は無い */
            arch_tf_set_ret(frame, (uint64_t)-1);
            break;
        }
        if (arch_tf_arg(frame, 2) == 0) {
            base = 0;
        } else if (arch_tf_arg(frame, 2) == 1) {
            base = (int64_t)fd_table[fd].ofd->pos;
        } else if (arch_tf_arg(frame, 2) == 2) {
            base = (int64_t)fd_table[fd].ofd->ent->vn.size;
        } else {
            arch_tf_set_ret(frame, (uint64_t)-1);
            break;
        }
        np = base + off;
        if (np < 0) {
            arch_tf_set_ret(frame, (uint64_t)-1);
            break;
        }
        fd_table[fd].ofd->pos = (uint64_t)np;
        arch_tf_set_ret(frame, (uint64_t)np);
        break;
    }
    case SYS_DUP2: {
        /* dup2 (18): 先の fd の行き先を元の fd と同じに
         * する。同じ OFD への参照を増やすので、位置・
         * APPEND 旗・ロック保持を共有する。
         * 仕様は doc/syscalls.md の 18 番と標準 fd の節 */
        uint64_t oldfd = arch_tf_arg(frame, 0);
        uint64_t newfd = arch_tf_arg(frame, 1);
        if (oldfd >= MAX_FD || newfd >= MAX_FD ||
            !fd_table[oldfd].used) {
            arch_tf_set_ret(frame, (uint64_t)-1);
            break;
        }
        if (oldfd == newfd) {
            arch_tf_set_ret(frame, newfd);  /* そのまま */
            break;
        }
        /* 先にファイルやパイプが入っていたら、差し替え前に
         * 閉じる処理を済ませる (close と同じ) */
        fd_close_entry(&fd_table[newfd]);
        fd_copy_entry(&fd_table[newfd], &fd_table[oldfd]);
        arch_tf_set_ret(frame, newfd);
        break;
    }
    case SYS_FD_KIND: {
        /* fd_kind (19): 行き先の種類 (0 = ファイル、
         * 1 = コンソール入力、2 = コンソール出力、
         * 3 = デバイス、4 = パイプ) を返す。
         * 閉じている fd・範囲外は -1 */
        uint64_t fd = arch_tf_arg(frame, 0);
        if (fd >= MAX_FD || !fd_table[fd].used) {
            arch_tf_set_ret(frame, (uint64_t)-1);
        } else {
            arch_tf_set_ret(frame, (uint64_t)fd_table[fd].ofd->kind);
        }
        break;
    }
    case SYS_SIG_DISPOSITION:
        signal_sys_disposition(frame);
        break;
    case SYS_CONSOLE_MODE:
        console_sys_mode(frame);
        break;
    case SYS_GETPID:
        /* getpid (83): a0 = 0 で自分の PID、1 で親 PID。
         * 根のプログラム (通常は getty) が PID 1 で、
         * 親 PID は 0。それ以外の引数は -1 */
        if (arch_tf_arg(frame, 0) == 0) {
            arch_tf_set_ret(frame, (uint64_t)uproc_cur_pid());
        } else if (arch_tf_arg(frame, 0) == 1) {
            arch_tf_set_ret(frame, (uint64_t)uproc_cur_ppid());
        } else {
            arch_tf_set_ret(frame, (uint64_t)-1);
        }
        break;
    case SYS_KILL:
        /* kill (84): PID でシグナルを送る。前面・ジョブ
         * どちらからでも呼べる (job_kill 23 と違い前面
         * 限定にしない。libc の kill() の写し先) */
        if (do_kill_pid(frame)) {
            return 1;  /* frame は次の走者の文脈 */
        }
        break;
    case SYS_SIG_MASK:
        if (signal_sys_mask(frame)) {
            return 1;
        }
        break;
    case SYS_OPEN_EX: {
        /* open_ex (86): 存在確認・作成・排他・切り捨て・
         * 追加書き・ロック取得を 1 回で行う
         * (doc/syscalls.md の 86〜89 の節) */
        if (do_open_ex(frame)) {
            return 1;  /* ロック待ちで走者切り替え済み */
        }
        break;
    }
    case SYS_FLOCK: {
        /* flock (87): BSD flock 形の助言的ロック
         * (doc/syscalls.md の 87 の節) */
        if (do_flock(frame)) {
            return 1;  /* ロック待ちで走者切り替え済み */
        }
        break;
    }
    case SYS_FSYNC:
        do_fsync(frame);
        break;
    case SYS_FTRUNCATE:
        do_ftruncate(frame);
        break;
    case SYS_MMAP: {
        /* mmap (24): 匿名メモリ領域を割り当てる。
         * a0 = 長さ、a1 = flags (今は 0 のみ有効。ビット 0 は
         * shared 用の予約)。仕様は doc/syscalls.md の 24 番と
         * 匿名 mmap の節、実装は vm.c の vm_mmap */
        uint64_t va = vm_mmap(arch_tf_arg(frame, 0), arch_tf_arg(frame, 1));
        arch_tf_set_ret(frame, va != 0 ? va : (uint64_t)-1);
        break;
    }
    case SYS_MUNMAP: {
        /* munmap (25): mmap で取った領域全体を返す。
         * a0 = 開始アドレス、a1 = 長さ */
        arch_tf_set_ret(frame, (uint64_t)vm_munmap(arch_tf_arg(frame, 0), arch_tf_arg(frame, 1)));
        break;
    }
    case SYS_KLOG_READ: {
        /* a0 = バッファ、a1 = 大きさ、a2 = 読み出し開始
         * オフセット (起動以来の通し位置)。fs_read_at 的な
         * 位置指定読みで、Nish の dmesg が 0 から順に読む。
         * 開始位置が最古の残存位置より前なら最古に丸めて
         * から読み始める (丸めた位置を起点に数える) */
        char kbuf[256];
        uint64_t off = arch_tf_arg(frame, 2);
        uint64_t max = arch_tf_arg(frame, 1);
        uint64_t done = 0;
        if (off < klog_oldest()) {
            off = klog_oldest();
        }
        while (done < max) {
            uint64_t chunk = max - done;
            uint64_t got;
            if (chunk > sizeof(kbuf)) {
                chunk = sizeof(kbuf);
            }
            got = klog_read(off + done, kbuf, chunk);
            if (got == 0) {
                break;  /* 最新まで読んだ */
            }
            if (uaccess_copy_to_user(arch_tf_arg(frame, 0) + done,
                             (const unsigned char *)kbuf, got) != 0) {
                arch_tf_set_ret(frame, (uint64_t)-1);
                done = (uint64_t)-1;
                break;
            }
            done += got;
            if (got < chunk) {
                break;  /* 末尾まで読み切った */
            }
        }
        if (done != (uint64_t)-1) {
            arch_tf_set_ret(frame, done);
        }
        break;
    }
    case SYS_KLOG_WRITE: {
        /* a0 = 文字列、a1 = バイト数 (256 まで)。
         * カーネルログへだけ書く (コンソールには出ない)。
         * 常駐ジョブや getty の起動・診断の行用で、画面に
         * 出すとプロンプトの前後に割り込むが、dmesg では
         * 追えるようにする (doc/syscalls.md の 36 番)。
         * 1 回分をここで一気に写すので、他の走者の記録と
         * 行の途中で混ざらない */
        char kbuf[256];
        uint64_t len = arch_tf_arg(frame, 1);
        uint64_t i;
        if (len > sizeof(kbuf)) {
            arch_tf_set_ret(frame, (uint64_t)-1);
            break;
        }
        if (len > 0 &&
            uaccess_copy_from_user((unsigned char *)kbuf,
                           arch_tf_arg(frame, 0), len) != 0) {
            arch_tf_set_ret(frame, (uint64_t)-1);
            break;
        }
        for (i = 0; i < len; i++) {
            lkputc(kbuf[i]);
        }
        arch_tf_set_ret(frame, len);
        break;
    }
    case SYS_UPTIME:
        /* 引数なし。起動以来のミリ秒を a0 に返す。
         * 実分解能は 100ms (タイマ割り込みの間隔)。
         * 仕様は doc/syscalls.md の 31 番 */
        arch_tf_set_ret(frame, trap_uptime_ms());
        break;
    case SYS_PERF_READ:
        /* a0 = 種類 (0 = サイクル数、1 = 実行命令数)。
         * カウンタの現在値 (64 ビット) を a0 に返す。
         * 不正な種類は -1。仕様は doc/syscalls.md の 33 番 */
        arch_tf_set_ret(frame, arch_perf_read(arch_tf_arg(frame, 0)));
        break;
    case SYS_AUDIO_OPEN:
        audio_sys_open(frame, uproc_cur_level());
        break;
    case SYS_AUDIO_WRITE:
        if (audio_sys_write(frame)) {
            return 1;
        }
        break;
    case SYS_AUDIO_CLOSE:
        if (audio_sys_close(frame)) {
            return 1;
        }
        break;
    case SYS_AUDIO_SET_VOLUME:
        audio_sys_set_volume(frame);
        break;
    case SYS_GFX_INFO: {
        /* a0 = バッファ (16 バイト)。画面と自分の窓の情報を
         * u32 x4 で書く (doc/gfx-design.md) */
        uint32_t out[4];
        gfx_info(uproc_cur_runner(), out);
        if (uaccess_copy_to_user(arch_tf_arg(frame, 0),
                         (const unsigned char *)out, 16) != 0) {
            arch_tf_set_ret(frame, (uint64_t)-1);
        } else {
            arch_tf_set_ret(frame, 0);
        }
        break;
    }
    case SYS_GFX_CLEAR:
        /* a0 = 色 (RGB565)。自分の窓の内容領域を消す */
        gfx_clear(uproc_cur_runner(), (uint32_t)arch_tf_arg(frame, 0));
        arch_tf_set_ret(frame, 0);
        break;
    case SYS_GFX_RECT:
        /* a0 = x | (y<<16)、a1 = w | (h<<16)、a2 = 色。
         * 座標は窓の中の相対座標 (クリップは gfx 側) */
        gfx_rect(uproc_cur_runner(),
                 (int)(arch_tf_arg(frame, 0) & 0xFFFF),
                 (int)(arch_tf_arg(frame, 0) >> 16),
                 (int)(arch_tf_arg(frame, 1) & 0xFFFF),
                 (int)(arch_tf_arg(frame, 1) >> 16),
                 (uint32_t)arch_tf_arg(frame, 2));
        arch_tf_set_ret(frame, 0);
        break;
    case SYS_GFX_TEXT: {
        /* a0 = x | (y<<16)、a1 = 文字列、a2 = 色 |
         * (scale<<16)。文字列はカーネルに写してから描く
         * (最大 48 文字。写せなければ -1) */
        char buf[49];
        if (uaccess_copy_string(arch_tf_arg(frame, 1), buf, sizeof(buf)) != 0) {
            arch_tf_set_ret(frame, (uint64_t)-1);
            break;
        }
        gfx_text(uproc_cur_runner(),
                 (int)(arch_tf_arg(frame, 0) & 0xFFFF),
                 (int)(arch_tf_arg(frame, 0) >> 16),
                 buf,
                 (int)(arch_tf_arg(frame, 2) >> 16),
                 (uint32_t)arch_tf_arg(frame, 2));
        arch_tf_set_ret(frame, 0);
        break;
    }
    case SYS_GFX_LINE:
        /* a0 = x0 | (y0<<16)、a1 = x1 | (y1<<16)、a2 = 色 */
        gfx_line(uproc_cur_runner(),
                 (int)(arch_tf_arg(frame, 0) & 0xFFFF),
                 (int)(arch_tf_arg(frame, 0) >> 16),
                 (int)(arch_tf_arg(frame, 1) & 0xFFFF),
                 (int)(arch_tf_arg(frame, 1) >> 16),
                 (uint32_t)arch_tf_arg(frame, 2));
        arch_tf_set_ret(frame, 0);
        break;
    case SYS_GFX_LAYOUT:
        /* a0 = 要求 (0 = 解放、1 = 帯の窓、2 = 全画面)。
         * 仕様は doc/syscalls.md の 51 番 */
        arch_tf_set_ret(frame, (uint64_t)gfx_layout(uproc_cur_runner(),
                                               (int)arch_tf_arg(frame, 0)));
        break;
    case SYS_SAVER_QUERY:
        /* セーバーの起動要求 (doc/screensaver-design.md)。
         * 起動できるのはコンソールの前面プログラム
         * (getty 配下のシェルを含む) だけ */
        if (uproc_cur_runner() != 0) {
            arch_tf_set_ret(frame, (uint64_t)-1);
        } else {
            arch_tf_set_ret(frame, (uint64_t)saver_query());
        }
        break;
    case SYS_AUDIO_CLOCK:
        audio_sys_clock(frame);
        break;
    case SYS_CONSOLE_SET_OUT:
        console_sys_set_out(frame);
        break;
    case SYS_CONSOLE_READ:
        console_sys_read(frame);
        break;
    case SYS_CONSOLE_UNGETC:
        console_sys_ungetc(frame);
        break;
    case SYS_INPUT_EVENT: {
        /* ポインタイベントの読み出し (doc/wm-design.md
         * 段1)。a0 = int[4] {種類、x、y、ボタン}。
         * 仕様は doc/syscalls.md の 57 番。どの走者から
         * でも呼べる */
        int ev[4];
        if (!input_read_event(ev)) {
            arch_tf_set_ret(frame, 0);
        } else if (uaccess_copy_to_user(arch_tf_arg(frame, 0),
                                (const unsigned char *)ev,
                                sizeof(ev)) != 0) {
            arch_tf_set_ret(frame, (uint64_t)-1);
        } else {
            arch_tf_set_ret(frame, 1);
        }
        break;
    }
    case SYS_OLED_TEXT: {
        /* a0 = 文字列。消去してから描いて転送する
         * (doc/oled-design.md)。最大 175 文字 (8 行 x 21 文字
         * + 改行の合図)。写せなければ -1、OLED が無くても -1 */
        char buf[176];
        if (uaccess_copy_string(arch_tf_arg(frame, 0), buf, sizeof(buf)) != 0) {
            arch_tf_set_ret(frame, (uint64_t)-1);
            break;
        }
        arch_tf_set_ret(frame, (uint64_t)oled_text_multi(buf));
        break;
    }
    case SYS_OLED_CLEAR:
        /* OLED を消去して転送する。無いときは -1 */
        arch_tf_set_ret(frame, (uint64_t)oled_clear_flush());
        break;
    case SYS_OLED_LINE: {
        /* a0 = 行 (0〜7)、a1 = 文字列 (21 文字まで)。
         * その行だけを描いて、そのページだけ転送する
         * (doc/screen-layer-design.md 段2)。OLED が無ければ
         * -1、行が範囲外なら -2、ポインタが範囲外なら -1 */
        char buf[24];
        long row = (long)arch_tf_arg(frame, 0);
        if (uaccess_copy_string(arch_tf_arg(frame, 1), buf, sizeof(buf)) != 0) {
            arch_tf_set_ret(frame, (uint64_t)-1);
            break;
        }
        arch_tf_set_ret(frame, (uint64_t)oled_line((int)row, buf));
        break;
    }
    case SYS_HOST_BRIDGE: {
        /* ホストブリッジの交換 (doc/host-bridge-design.md
         * 段1)。仕様は doc/syscalls.md の 59 番。待ちで
         * 走者を切り替えたら、sepc は保存済みの ecall
         * 位置のまま戻る (再開時にやり直す) */
        if (do_host_bridge(frame)) {
            return 1;  /* 走者切り替え済み */
        }
        break;
    }
    case SYS_FB_CLAIM:
        /* a0 = 1 で表示の持ち主を宣言、0 で解放
         * (WM 段2、doc/wm-design.md 案B)。仕様は
         * doc/syscalls.md の 70 番 */
        arch_tf_set_ret(frame, (uint64_t)gfx_fb_claim(
            uproc_cur_level(), (int)arch_tf_arg(frame, 0)));
        break;
    case SYS_FB_FLUSH: {
        /* a0 = バッファ先頭、a1 = ストライド (バイト)、
         * a2 = x | (y<<16)、a3 = w | (h<<16)。
         * 自分の画面バッファ (RGB565) の矩形を表示へ
         * 送る (WM 段2)。仕様は doc/syscalls.md の 71 番。
         * 画素列は 1 行ずつカーネルへ写してから送る
         * (ユーザーメモリの検証と LCD 送出を同じ流れで
         * やるため。全行の範囲を先に確かめて、途中で
         * 失敗して半分だけ描かれる形を避ける) */
        static unsigned char fb_row[320 * 2];
        int level = uproc_cur_level();
        uint64_t buf = arch_tf_arg(frame, 0);
        uint64_t stride = arch_tf_arg(frame, 1);
        int x = (int)(arch_tf_arg(frame, 2) & 0xFFFF);
        int y = (int)(arch_tf_arg(frame, 2) >> 16);
        int w = (int)(arch_tf_arg(frame, 3) & 0xFFFF);
        int h = (int)(arch_tf_arg(frame, 3) >> 16);
        int r, ok = 1;
        uint64_t fnv = 14695981039346656037ULL;  /* FNV-1a 64bit */

        if (gfx_fb_owner_level() != level) {
            arch_tf_set_ret(frame, (uint64_t)-1);  /* 持ち主以外は送れない */
            break;
        }
        if (stride < (uint64_t)w * 2) {
            arch_tf_set_ret(frame, (uint64_t)-1);
            break;
        }
        /* 画面でクリップする (はみ出しは捨てる) */
        if (x >= gfx_screen_w() || y >= gfx_screen_h() ||
            w == 0 || h == 0) {
            arch_tf_set_ret(frame, 0);   /* 空の矩形は何もしない */
            break;
        }
        if (w > gfx_screen_w() - x) {
            w = gfx_screen_w() - x;
        }
        if (h > gfx_screen_h() - y) {
            h = gfx_screen_h() - y;
        }
        for (r = 0; r < h && ok; r++) {
            uint64_t va = buf + (uint64_t)(y + r) * stride +
                          (uint64_t)x * 2;
            if (!uaccess_range_ok(va, (uint64_t)w * 2)) {
                ok = 0;
            }
        }
        if (!ok) {
            arch_tf_set_ret(frame, (uint64_t)-1);
            break;
        }
        for (r = 0; r < h; r++) {
            uint64_t va = buf + (uint64_t)(y + r) * stride +
                          (uint64_t)x * 2;
            int i;
            uaccess_copy_from_user_bulk(fb_row, va, (uint64_t)w * 2);
            for (i = 0; i < w * 2; i++) {
                fnv ^= fb_row[i];
                fnv *= 1099511628211ULL;
            }
#if BOARD_FEATURE_LCD
            lcd_blit_rect((uint32_t)x, (uint32_t)(y + r),
                          (uint32_t)w, 1,
                          (const uint16_t *)fb_row);
#else
            /* Wasm デモの仮想ディスプレイが居ればそちらへ。
             * 不在 (本物の QEMU) では何もしない (FNV 要約
             * だけが従来どおり残る) */
            display_blit_row(x, y + r, w,
                             (const uint16_t *)fb_row);
#endif
        }
        gfx_fb_flush_log(level, x, y, w, h, fnv);
        arch_tf_set_ret(frame, 0);
        break;
    }
    default:
        kputs("trap: unknown syscall ");
        kput_dec(num);
        kputc('\n');
        arch_tf_set_ret(frame, (uint64_t)-1);
        break;
    }

    /* syscall の次の命令から再開させる */
    arch_tf_advance_syscall(frame);
    return 0;
}


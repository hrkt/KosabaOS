/* trap.c -- トラップ (例外・割り込み) の処理 (riscv64)
 *
 * 流れ: 割り込みや例外が起きる → CPU が stvec の trap_entry
 * (trap.S) に飛ぶ → レジスタを退避して trap_handler (ここ) を
 * 呼ぶ → 戻ると復元されて sret で元の処理に帰る。
 *
 * QEMU virt のタイマは 10MHz (1 秒 = 10,000,000 カウント) で
 * 進む。S モードからはタイマの予約を OpenSBI の Timer 拡張
 * (sbi_set_timer) に頼む: 指定した時刻になると、S モードへ
 * タイマ割り込みが届く。時刻の読み取りは time レジスタ (CSR)。
 *
 * 扱うもの: タイマ割り込み (100ms ごと。ステップ 5
 * のプリエンプティブなタスク切り替え)、ユーザーモードからの
 * システムコール (ステップ 4)、例外 (カーネルのものは原因を
 * 表示して停止、ユーザーのものはそのプログラムだけを終了)。
 */

#include <stdint.h>
#include "trap.h"
#include "arch_trap.h"
#include "uaccess.h"
#include "uart.h"
#include "klog.h"
#include "page.h"
#include "mem.h"
#include "proc.h"
#include "vm.h"
#include "elf.h"
#include "fs.h"
#include "fat.h"
#include "vfs.h" /* VFS 骨格 (kfs 段0) */
#include "gfx.h"
#include "audio.h"
#include "saver.h"   /* 入力活動の記録 (SYS_GETC の成功) */
#include "input.h"   /* 入力の振り分けとポインタイベント (WM 段1) */
#include "ssd1315.h" /* OLED 表示 (syscall 48 / 49) */
#include "traplog.h" /* M シムのトラップ記録の drain (k210) */
#include "panic.h"   /* カーネル例外で止まるときの画面表示 */
#include "smp.h"     /* hart1 再生係との受け渡し (SMP 段2) */
#include "bridge.h"  /* ホストブリッジ (syscall 59、Wasm デモ連携) */
#include "display.h" /* 仮想ディスプレイ (fb_flush の送出先、Wasm デモ連携) */
#include "host_audio.h" /* 仮想オーディオ (audio syscall の送出先、Wasm デモ連携) */
#include "version.h" /* カーネルのバージョン文字列 (syscall 35) */
#if BOARD_FEATURE_LCD
#include "lcd.h"     /* fb_flush (71) の矩形送出先 (WM 段2) */
#endif

#define TIMER_HZ        BOARD_TIMER_HZ  /* CLINT mtime の周波数 (ボード依存) */
/* 割り込み自体は 100ms ごと (ステップ 5 のスケジューラの切り替え
 * 間隔)。10 回に 1 回、秒カウンタ ticks を進める (コンソールへの
 * tick 表示は 2026-12-05 に引退した) */
#define TIMER_INTERVAL  (TIMER_HZ / 10)
static int tick_divider = 0;

#define SIE_STIE   (1ULL << 5)  /* sie のタイマ割り込み許可ビット */
#define SSTATUS_SIE (1ULL << 1) /* sstatus の割り込み許可ビット */

/* --- CSR の読み書き (インラインアセンブラ) --------------------------
 * CSR は汎用レジスタとは別枠の、CPU の状態・設定レジスタ群。
 * C からは直接触れないので、csrr/csrw/csrs 命令を 1 行だけ
 * アセンブラで書く。 */

static inline uint64_t r_scause(void)
{
    uint64_t x;
    asm volatile("csrr %0, scause" : "=r"(x));
    return x;
}

static inline uint64_t r_sepc(void)
{
    uint64_t x;
    asm volatile("csrr %0, sepc" : "=r"(x));
    return x;
}

static inline void w_sepc(uint64_t x)
{
    asm volatile("csrw sepc, %0" : : "r"(x));
}

static inline uint64_t r_sstatus(void)
{
    uint64_t x;
    asm volatile("csrr %0, sstatus" : "=r"(x));
    return x;
}

static inline void w_sstatus(uint64_t x)
{
    asm volatile("csrw sstatus, %0" : : "r"(x));
}

static inline uint64_t r_stval(void)
{
    uint64_t x;
    asm volatile("csrr %0, stval" : "=r"(x));
    return x;
}

static inline uint64_t r_time(void)
{
    uint64_t x;
    asm volatile("csrr %0, time" : "=r"(x));
    return x;
}

static inline void w_stvec(uint64_t x)
{
    asm volatile("csrw stvec, %0" : : "r"(x));
}

static inline void s_sie(uint64_t bits)
{
    asm volatile("csrs sie, %0" : : "r"(bits));
}

static inline void s_sstatus(uint64_t bits)
{
    asm volatile("csrs sstatus, %0" : : "r"(bits));
}

/* --- 浮動小数点の初期化 (プログラム開始時) --------------------------
 * sstatus.FS (bits 14:13) は FPU の状態: 0 = Off (FP 命令は
 * 違法命令)、1 = Initial、2 = Clean、3 = Dirty。ブートチェーン
 * の残した値に任せず、ユーザープログラムへ入る前に必ず
 * Initial にして「FPU が使える」ことを保証する (カーネルから
 * の直接起動は user.S の user_launch 側で同じことをする)。
 * あわせて fcsr (丸めモード等) を 0 に戻す: K210 では ROM が
 * frm に予約値 (111) を残すことが実測されており、そのままだと
 * 浮動小数点演算が違法命令になる。fcsr へのアクセス自体、
 * FS が Off だとできないので FS を先に立てる。
 * FP レジスタの中身は exec をまたいで保存しない (同時に走る
 * ユーザープログラムは 1 本という現行モデルの割り切り。
 * doc/syscalls.md の入口の約束に明記)。 */

#define SSTATUS_FS_MASK (3ULL << 13)
#define SSTATUS_FS_INITIAL (1ULL << 13)

static void user_fp_init(void)
{
    uint64_t s = r_sstatus();
    s = (s & ~SSTATUS_FS_MASK) | SSTATUS_FS_INITIAL;
    w_sstatus(s);
    asm volatile("csrw fcsr, zero");
}

/* OpenSBI の Timer 拡張: 「この時刻になったらタイマ割り込みを
 * ください」とファームウェアに頼む。ecall の約束は a7 = 拡張の
 * ID、a6 = その中の機能の番号 (set_timer は 0)、a0 = 引数。
 * 結果は a0 にエラーコードが返る (0 = 成功)。
 * ID 0x54494D45 は "TIME" の文字コード。 */
#define SBI_EID_TIME 0x54494D45ULL

static long sbi_set_timer(uint64_t when)
{
    register uint64_t a0 asm("a0") = when;
    register uint64_t a6 asm("a6") = 0;
    register uint64_t a7 asm("a7") = SBI_EID_TIME;
    asm volatile("ecall" : "+r"(a0) : "r"(a6), "r"(a7) : "memory");
    return (long)a0;
}

/* --- 小さな表示部品 ------------------------------------------------
 * カーネルのメッセージは klog 経由 (klog.h) で出し、コンソール
 * に出ると同時にログにも残る。数値の表示は klog 側の部品を
 * そのまま使う (put_hex / put_dec はその別名)。 */

#define put_hex kput_hex
#define put_dec kput_dec

/* --- タイマ -------------------------------------------------------- */

static uint64_t next_deadline;  /* 次の割り込みの時刻 */
static uint64_t ticks;          /* 起動以来の秒数 (1 秒に 1 回増える) */

/* klog の接頭辞 [秒] 用: 起動以来の秒数を返す */
uint64_t trap_tick_count(void)
{
    return ticks;
}

/* uptime (31) 用: 起動以来のミリ秒。time CSR (r_time、
 * K210 = 7.8MHz / virt = 10MHz) から直接組み立てるので
 * 分解能は 1ms (読みのたびに進む)。以前は 100ms 間隔の
 * タイマ割り込みで数える ticks + tick_divider から作って
 * いて 100ms 刻みにしか進まなかったが、sleep_ms の期限や
 * getc タイムアウトは既に r_time 基準だったので、読みの
 * 時計もそちらへ揃えた (2026-11-25、SMF プレーヤーの
 * 実時間ペーシングが ms で読める時計を要するため)。
 * ticks の方は klog の [秒] 表示と時計表示が使うので残す */
uint64_t trap_uptime_ms(void)
{
    return r_time() * 1000 / TIMER_HZ;
}

/* perf_read (33) 用: ハードウェアの性能カウンタを読む。
 * 種類 0 = cycle CSR (リセット以来のサイクル数)、1 = instret
 * CSR (実行を終えた命令数)。どちらもマシン全体の通算で、
 * 他のタスクやカーネル、割り込みの分も含む (タスクごとの
 * 集計ではない)。区間の前後で読んで差を取り、かかった
 * サイクル数や命令数を測るのが使い方 (仕様は
 * doc/syscalls.md の 33 番)。種類が不正なら (uint64_t)-1 */
uint64_t arch_perf_read(uint64_t kind)
{
    uint64_t v;

    if (kind == 0) {
        asm volatile("csrr %0, cycle" : "=r"(v));
    } else if (kind == 1) {
        asm volatile("csrr %0, instret" : "=r"(v));
    } else {
        return (uint64_t)-1;
    }
    return v;
}

uint64_t arch_time_raw(void)
{
    return r_time();
}

uint64_t arch_time_freq(void)
{
    return (uint64_t)TIMER_HZ;
}

void arch_timer_rearm(uint64_t deadline)
{
    sbi_set_timer(deadline);
}

/* --- arch_trap.h の riscv64 実装 ------------------------------------
 * trap.S が退避したレジスタ一式 (struct arch_trap_frame) の並び:
 *   ra, gp, tp, t0, t1, t2, s0, s1, a0..a7, s2..s11, t3..t6
 * なので a0 が [8]、a1..a4 が [9..12]、a7 が [15]。 */

#define FRAME_A0 8
#define FRAME_A1 9
#define FRAME_A2 10
#define FRAME_A3 11
#define FRAME_A4 12
#define FRAME_A7 15

extern void user_exit_jump(void);  /* user.S: カーネルの文脈へ戻る */

static inline uint64_t r_sscratch(void)
{
    uint64_t x;
    asm volatile("csrr %0, sscratch" : "=r"(x));
    return x;
}

static inline void w_sscratch(uint64_t x)
{
    asm volatile("csrw sscratch, %0" : : "r"(x));
}

uint64_t arch_tf_syscall_num(const struct arch_trap_frame *tf)
{
    return tf->regs[FRAME_A7];
}

uint64_t arch_tf_arg(const struct arch_trap_frame *tf, int idx)
{
    return tf->regs[FRAME_A0 + idx];
}

void arch_tf_set_ret(struct arch_trap_frame *tf, uint64_t val)
{
    tf->regs[FRAME_A0] = val;
}

void arch_tf_advance_syscall(struct arch_trap_frame *tf)
{
    (void)tf;
    w_sepc(r_sepc() + 4);
}

void arch_tf_setup_entry(struct arch_trap_frame *tf, uint64_t entry,
                         uint64_t sp, uint64_t argc,
                         uint64_t argv, uint64_t envp)
{
    int i;
    for (i = 0; i < 32; i++) {
        tf->regs[i] = 0;
    }
    tf->regs[FRAME_A0] = argc;
    tf->regs[FRAME_A1] = argv;
    tf->regs[FRAME_A2] = envp;
    user_fp_init();
    w_sepc(entry);
    w_sscratch(sp);
}

void arch_user_ctx_save(struct arch_user_ctx *dst,
                        const struct arch_trap_frame *tf)
{
    int i;
    for (i = 0; i < 32; i++) {
        dst->regs[i] = tf->regs[i];
    }
    dst->sepc = r_sepc();
    dst->sp = r_sscratch();
}

void arch_user_ctx_save_syscall_retry(struct arch_user_ctx *dst,
                                      const struct arch_trap_frame *tf)
{
    /* riscv64 の sepc は ecall 自身を指しているのでそのまま保存 */
    arch_user_ctx_save(dst, tf);
}

void arch_user_ctx_save_syscall_next(struct arch_user_ctx *dst,
                                     const struct arch_trap_frame *tf)
{
    arch_user_ctx_save(dst, tf);
    dst->sepc += 4;
}

void arch_user_ctx_save_preempt(struct arch_user_ctx *dst,
                                const struct arch_trap_frame *tf)
{
    /* riscv64 では割り込み・syscall 再実行とも sepc そのまま */
    arch_user_ctx_save(dst, tf);
}

void arch_user_ctx_restore(struct arch_trap_frame *tf,
                           const struct arch_user_ctx *src)
{
    int i;
    for (i = 0; i < 32; i++) {
        tf->regs[i] = src->regs[i];
    }
    w_sepc(src->sepc);
    w_sscratch(src->sp);
}

void arch_user_ctx_set_ret(struct arch_user_ctx *ctx, uint64_t val)
{
    ctx->regs[FRAME_A0] = val;
}

void arch_user_ctx_finish_syscall(struct arch_user_ctx *ctx, uint64_t ret)
{
    ctx->regs[FRAME_A0] = ret;
    ctx->sepc += 4;
}

void arch_user_ctx_init_entry(struct arch_user_ctx *ctx, uint64_t entry,
                              uint64_t sp, uint64_t argc,
                              uint64_t argv, uint64_t envp)
{
    int i;
    for (i = 0; i < 32; i++) {
        ctx->regs[i] = 0;
    }
    ctx->regs[FRAME_A0] = argc;
    ctx->regs[FRAME_A1] = argv;
    ctx->regs[FRAME_A2] = envp;
    ctx->sepc = entry;
    ctx->sp = sp;
}

void arch_user_exit_jump(void)
{
    user_exit_jump();
}

/* fd テーブル (下の方で定義) の初期化: 根の段の表を指させる */
static void fd_table_init(void);

void trap_init(void)
{
    extern void trap_entry(void);  /* trap.S の入口 */

    w_stvec((uint64_t)trap_entry); /* トラップの飛び先を登録
                                    * (住所の下 2 ビット 0 = 全てここへ) */
    s_sie(SIE_STIE);               /* タイマ割り込みを許可 (sie) */
    s_sstatus(SSTATUS_SIE);        /* 全体の割り込み許可 (sstatus) */

    fd_table_init();  /* fd_table を根のプログラムの表に */
    gfx_init();       /* 前面の窓を開く (画面表示、doc/gfx-design.md) */

    next_deadline = r_time() + TIMER_INTERVAL;
    if (sbi_set_timer(next_deadline) != 0) {  /* 最初の 1 回を予約 */
        kputs("trap: sbi_set_timer failed\n");
    }
}

/* --- システムコール (ステップ 4) -------------------------------------
 * 仕様は doc/syscalls.md。トラップフレーム (struct arch_trap_frame) は
 * arch_trap.h のアクセサ経由でのみ読み書きする。 */

#define SYS_PUTC 1
#define SYS_GETC 2
#define SYS_EXIT 3
#define SYS_OPEN 4
#define SYS_READ 5
#define SYS_CLOSE 6
#define SYS_READDIR 7
#define SYS_EXEC 8
#define SYS_CREATE 9
#define SYS_WRITE 10
#define SYS_TASKS 11
#define SYS_UNLINK 12
#define SYS_MKDIR 13
#define SYS_RMDIR 14
#define SYS_CHDIR 15
#define SYS_GETCWD 16
#define SYS_LSEEK 17
#define SYS_DUP2 18
#define SYS_FD_KIND 19
#define SYS_JOB_RUN 20
#define SYS_JOB_LIST 21
#define SYS_JOB_WAIT 22
#define SYS_JOB_KILL 23
#define SYS_MMAP 24
#define SYS_MUNMAP 25
#define SYS_EXEC_ARGV 26
#define SYS_JOB_RUN_ARGV 27
#define SYS_SIG_DISPOSITION 28
#define SYS_CONSOLE_MODE 29
#define SYS_KLOG_READ 30
#define SYS_UPTIME 31
#define SYS_PERF_READ 33
#define SYS_SLEEP_MS 34
#define SYS_KERNEL_VERSION 35
#define SYS_KLOG_WRITE 36
#define SYS_AUDIO_OPEN 40
#define SYS_AUDIO_WRITE 41
#define SYS_AUDIO_CLOSE 42
#define SYS_GFX_INFO 43
#define SYS_GFX_CLEAR 44
#define SYS_GFX_RECT 45
#define SYS_GFX_TEXT 46
#define SYS_GFX_LINE 47
#define SYS_OLED_TEXT 48
#define SYS_OLED_CLEAR 49
#define SYS_AUDIO_SET_VOLUME 50
#define SYS_GFX_LAYOUT 51
#define SYS_SAVER_QUERY 52
#define SYS_AUDIO_CLOCK 53
#define SYS_CONSOLE_SET_OUT 54
#define SYS_CONSOLE_READ 55
#define SYS_OLED_LINE 56
#define SYS_INPUT_EVENT 57
#define SYS_CONSOLE_UNGETC 58
#define SYS_HOST_BRIDGE 59
/* 60〜 はファイル管理の続き (10〜19 が満杯のため。
 * doc/syscalls.md のモードの節) */
#define SYS_CHMOD 60
#define SYS_FILE_MODE 61
/* 62 / 63 は symlink / readlink 用に予約 (doc/rootfs-design.md) */
#define SYS_FSTAT 64
#define SYS_STAT 65
/* 66 は cred_get 候補に予約 (doc/privilege-design.md) */
#define SYS_PIPE 67
#define SYS_READV 68
#define SYS_WRITEV 69
/* 70〜 は表示バッファ (WM 段2、doc/wm-design.md 案B) */
#define SYS_FB_CLAIM 70
#define SYS_FB_FLUSH 71
/* 80〜 はプロセスの続き (doc/fork-design.md)。80 fork /
 * 81 wait / 82 exec_replace は候補に予約し、PID の段で
 * 83 getpid / 84 kill を先に開く */
#define SYS_GETPID 83
#define SYS_KILL 84
#define SYS_SIG_MASK 85
/* 86〜 はファイル管理の続き 2 (doc/file-lock-design.md。
 * doc/syscalls.md の 86〜89 の節が境界仕様の正本) */
#define SYS_OPEN_EX 86
#define SYS_FLOCK 87
#define SYS_FSYNC 88
#define SYS_FTRUNCATE 89

/* 新規 4 本のエラーは負の errno で返す。数値は IwaC
 * libc の errno.h の並びに合わせる (既存 syscall の
 * 「失敗は -1」は変えない) */
#define K_EPERM 1
#define K_ENOENT 2
#define K_EINTR 4
#define K_EIO 5
#define K_EBADF 9
#define K_EWOULDBLOCK 11  /* EAGAIN と同じ値 */
#define K_ENOMEM 12
#define K_EACCES 13
#define K_EFAULT 14
#define K_EEXIST 17
#define K_ENOTDIR 20
#define K_EISDIR 21
#define K_EINVAL 22
#define K_EMFILE 24
#define K_EFBIG 27
#define K_ENOSPC 28
#define K_EROFS 30
#define K_EDEADLK 35
#define K_ENAMETOOLONG 36
#define K_ENOSYS 78

/* open_ex (86) の flags。下位 2 ビットがアクセス方式
 * (0 読み、1 書き、2 両用) で、libc の O_* とは別に
 * 決める (libc が写す) */
#define OPEN_EX_CREAT    (1 << 2)
#define OPEN_EX_EXCL     (1 << 3)
#define OPEN_EX_TRUNC    (1 << 4)
#define OPEN_EX_APPEND   (1 << 5)
#define OPEN_EX_SHLOCK   (1 << 6)
#define OPEN_EX_EXLOCK   (1 << 7)
#define OPEN_EX_NONBLOCK (1 << 8)
#define OPEN_EX_KNOWN    0x1FF

/* ユーザーメモリの読み書きは uaccess.h (arch/<arch>/uaccess.c) へ分離済み */

/* --- ファイルディスクリプタ (ステップ 6) ------------------------------
 * fd テーブルは exec の段ごとに持つ (exec 多段化、doc/
 * exec-multilevel.md)。子は fd 0/1/2 (標準入力・標準出力・
 * 標準エラー) を親から引き継ぎ、3 以降は空のテーブルで
 * 始まる。親のテーブルは親の段にそのまま残るので、子が
 * 終わっても親が開いたファイルは生きている。fd_table は
 * 「今の段」のテーブルを指すポインタで、exec と子の終了
 * (resume_parent) のたびに切り替わる。
 * 標準 fd の約束は doc/syscalls.md の「標準 fd (0/1/2) と
 * stderr」の節 (設計は doc/stderr-design.md 段1)。 */

/* MAX_FD は 8 のまま。0/1/2 の予約でファイル用は実質 5 本に
 * なるが、wc 程度のプログラムには足りる。足りなくなったら
 * ここを増やす (テーブルは段ごとに持つので BSS がその分
 * 増えるだけ) */
#define MAX_FD 8

/* fd の行き先の種類。値は fd_kind syscall (19) の戻り値
 * そのものなので、変えると ABI が壊れる */
#define FD_KIND_FILE 0         /* ファイル (RAM FS / SD) */
#define FD_KIND_CONSOLE_IN 1   /* コンソール入力 (標準入力の初期値) */
#define FD_KIND_CONSOLE_OUT 2  /* コンソール出力 (標準出力・標準エラーの初期値) */
#define FD_KIND_DEVICE 3       /* デバイスファイル (/dev、doc/dev-design.md 段1) */
#define FD_KIND_PIPE 4         /* パイプ (doc/pipe-design.md 段0) */

/* デバイスファイルの実体 (段1 は状態を持たない 3 つだけ)。
 * 読み書き両用の console と null / zero が FD_KIND_DEVICE
 * になり、読み専用 console は 1、書き専用 console は 2 を
 * 返す (libc の isatty 相当を従来どおり働かせるため) */
#define DEV_CONSOLE 0
#define DEV_NULL 1
#define DEV_ZERO 2

struct file_entity;
struct ofd;

/* fd は OFD への参照だけを持つ。used = 0 のとき
 * ofd は 0。標準 fd (0/1/2) も同じ形で、閉じた番号は
 * open 系では再利用せず dup2 でだけ埋め直せる */
struct fd_entry {
    struct ofd *ofd;
    int used;
};

static struct fd_entry fd_tables[VM_LEVELS][MAX_FD];  /* exec の段 + ジョブの段 */
static struct fd_entry *fd_table;  /* trap_init で fd_tables[0] を指す */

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
#define FILE_ENTITY_MAX 64
#define OFD_MAX 192

/* ロックの種類 (OFD の保持と flock の変換用) */
#define LOCK_NONE 0
#define LOCK_SHARED 1
#define LOCK_EXCLUSIVE 2

struct file_entity {
    int used;
    int refs;               /* この実体を指す OFD の数 */
    struct vfs_vnode vn;    /* 相手ごとの開いた状態を含む写し */
    int lock_shared;        /* 共有ロックを持つ OFD の数 */
    struct ofd *lock_ex;    /* 排他ロックを持つ OFD (無ければ 0) */
};

struct ofd {
    int used;
    int refs;               /* この OFD を指す fd の数 */
    struct file_entity *ent;  /* 通常ファイルの実体 (他は 0) */
    uint64_t pos;           /* 読み書き位置 (通常ファイル) */
    int kind;               /* FD_KIND_* (行き先の種類) */
    int dev;                /* DEV_* (デバイスのとき。でなければ -1) */
    int access;             /* 0 = 読み、1 = 書き、2 = 両用 */
    int pipe;               /* パイプ実体の番号 (他は -1) */
    int append;             /* open_ex の APPEND 旗 */
    int lock;               /* LOCK_* (保持中のロック) */
};

static struct file_entity file_entities[FILE_ENTITY_MAX];
static struct ofd ofds[OFD_MAX];

/* ロック待ち中の open_ex が作った OFD (段ごと)。
 * 待ちで走者を切り替えた後の syscall やり直しで、
 * 作成からやり直さずこの OFD から再開する。
 * 段の終了時後始末 (clear_fds) で解放する */
static struct ofd *pending_open[VM_LEVELS];

/* ロック解放で待ち手を起こす (実体はジョブの節。
 * 待ち状態の持ち主がそちらにあるため) */
static void lock_wake_entity(int ent_index);

/* 実体の表の番号 (ロック待ちの照合用) */
static int entity_index(struct file_entity *ent)
{
    return (int)(ent - file_entities);
}

/* vnode と同じ実体を探す (無ければ 0)。同定は
 * ボリューム (操作表) と inode 相当で、ino が 0 の
 * ものは実体を持たない */
static struct file_entity *entity_find(const struct vfs_vnode *vn)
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
static struct ofd *ofd_alloc(int kind, int dev, int access,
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
static int ofd_release(struct ofd *o)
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
static int fd_slot_available(void)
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
static int fd_install(struct ofd *o)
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
#define PIPE_MAX 16
#define PIPE_CAPACITY 4096

struct pipe {
    int used;
    uint64_t page;   /* ページプールから借りた 1 ページ (物理アドレス) */
    int head;        /* 次に読む位置 */
    int tail;        /* 次に書く位置 */
    int count;       /* 溜まっているバイト数 */
    int readers;     /* 読み端の参照数 */
    int writers;     /* 書き端の参照数 */
    uint64_t id;     /* fstat の inode 相当用、再利用で増える */
};
static struct pipe pipes[PIPE_MAX];
static uint64_t pipe_next_id = 1;

/* パイプ待ちの走者を起こす (実体はジョブの節。待ち状態の
 * 持ち主がそちらにあるため)。for_write = 1 なら書き待ち、
 * 0 なら読み待ちを起こす */
static void pipe_wake(int idx, int for_write);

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
static int fd_close_entry(struct fd_entry *e)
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

static void fd_table_init(void)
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
static void fd_copy_entry(struct fd_entry *dst, struct fd_entry *src)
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
static void fd_inherit_std(struct fd_entry *dst, struct fd_entry *src)
{
    int i;
    for (i = 0; i < 3; i++) {
        fd_copy_entry(&dst[i], &src[i]);
    }
}

/* --- パスの解決と正規化 (FS 再設計 段4) -------------------------------
 * ユーザーから渡されたパス (相対でも絶対でも) を、現在の
 * タスクの cwd から解決して正規化済みの絶対パスにする。
 * '//' と '.' は畳み、'..' は親へ (ルートの親はルート)。
 * 要素 1 つの上限は 31 文字、パス全体の上限は PATH_MAX。
 * 失敗したら -1 (長すぎる、要素が長すぎる)。 */

#define PATH_MAX 128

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

static int resolve_path(const char *in, char *out)
{
    char combined[PATH_MAX * 2 + 2];
    const char *comp[PATH_MAX / 2];
    int lens[PATH_MAX / 2];
    int ncomp = 0;
    int i = 0, n = 0;
    const char *cwd = proc_cwd();

    /* 相対パスは cwd を前に付けて 1 本にする */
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

    /* 要素に割りながら '.' と '..' を処理する */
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
                ncomp--;  /* 親へ (ルートではそのまま) */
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

    /* '/a/b/c' の形に組み直す (要素が無ければ "/") */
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

/* --- 名前空間の保護とマウント表 -------------------------------------
 * マウント表と振り分け (classify) は VFS 骨格 (vfs.c) へ
 * 移した (kfs 段0)。ここには名前空間の幹の保護だけ残す。
 *   /        RAM FS、/dev デバイス、/etc FAT の ETC/、
 *   /mnt/sd  FAT 全体、/usr kfs (KOSABA.IMG) か FAT KOSABA/ */

/* 名前空間の幹 (/mnt と /tmp) か。RAM FS の実ディレクトリだが、
 * 消えたりモードが変わったりすると幹が欠けるので、unlink /
 * rmdir / chmod から守る (doc/namespace-design.md 4 節) */
static int is_trunk(const char *abs)
{
    return str_eq(abs, "/mnt") || str_eq(abs, "/tmp");
}

/* /mnt 直下の名前か (/mnt/sd 自身はマウント点として別に守る)。
 * 直下への作成を許すと将来のマウント点 (/mnt/usb 等) と
 * 衝突し得るので、create / mkdir を -1 とする */
static int is_mnt_child(const char *abs)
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


/* マウント中の kfs イメージ自身か。外側から切り捨て・削除
 * されると内側が壊れるので、create / unlink 等で弾く
 * (PC 側の操作は止められないので起動時検査が最後の砦)。
 * FAT の名前照合は大文字小文字を区別しない */
static int is_kfs_image_abs(const char *abs)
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

/* --- stat (64 / 65、doc/stat-design.md 段1) ----------------------
 * 結果はカーネル固定レイアウトの 64 バイトで、libc が
 * struct stat へ写す。レイアウトの正本は doc/syscalls.md の
 * stat の節で、ここでは同じ並びの構造体で組み立てる
 * (lp64 では自然な配置がそのまま表のオフセットに一致する) */
#define KSTAT_SIZE 64
#define KSTAT_S_IFREG 0100000
#define KSTAT_S_IFDIR 0040000
#define KSTAT_S_IFCHR 0020000
#define KSTAT_S_IFIFO 0010000
#define KSTAT_FLAG_MTIME 1  /* flags ビット 0 = 更新時刻が有効 */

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

/* デバイス番号。マウントごとの値は vfs.c の表が持ち
 * (RAM 1 / dev 2 / FAT 3 / kfs 5)、ここはパイプだけ */
#define KSTAT_DEV_DEV 2
#define KSTAT_DEV_PIPE 4

static void kstat_init(struct kstat *st, uint32_t mode, uint32_t dev)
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

/* デバイスファイルとコンソールの stat。標準 fd の初期値も
 * /dev/console と揃えて S_IFCHR・0666 とする */
static void kstat_device(struct kstat *st, int dev_id)
{
    kstat_init(st, KSTAT_S_IFCHR | 0666, KSTAT_DEV_DEV);
    st->ino = (uint64_t)dev_id + 1;  /* console=1, null=2, zero=3 */
}

/* vnode の写しから stat を組み立てる。uid / gid は予約領域の
 * 先頭 2 欄 (オフセット 48 / 52) に置く (権限メモの案。
 * kfs では実物、RAM / FAT では 0) */
static void kstat_from_vnode(struct kstat *st, const struct vfs_vnode *vn)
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

/* 解決済み絶対パスの stat。相手によらず vnode の写しから
 * 組み立てる。マウント点自身は、メディアやイメージが
 * 無くても 0755 のディレクトリとして見せる (配下の操作は
 * 失敗として返す。空に見せると「中身が消えた」のか
 * 「カードが無い」のか区別できないため)。
 * 成功 0、無ければ -1 */
static int stat_of_abs(const char *abs, struct kstat *st)
{
    struct vfs_classified c;
    struct vfs_vnode vn;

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
    /* 開いているファイルは実体の現在の大きさを映す
     * (目録項の確定前でも、別 fd が伸ばした分が見える) */
    {
        struct file_entity *ent = entity_find(&vn);
        if (ent != 0) {
            vn.size = ent->vn.size;
        }
    }
    kstat_from_vnode(st, &vn);
    return 0;
}

/* 解決済み絶対パスのモード (9 ビット)。stat の下位と常に
 * 一致するよう stat_of_abs へ寄せる。file_mode (61) と
 * Nish のコマンド解決で使う */
static long mode_of_abs(const char *abs)
{
    struct kstat st;
    if (stat_of_abs(abs, &st) != 0) {
        return -1;
    }
    return (long)(st.mode & 0777);
}

/* 開いている fd の stat。ファイルは現在の大きさ (書き込み中
 * でも fd 側の値) を返し、位置は動かさない。コンソールと
 * デバイスは文字デバイスとして返す。成功 0、閉じた fd は -1 */
static int stat_of_fd(struct fd_entry *e, struct kstat *st)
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
static void clear_fds(struct fd_entry *t)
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

/* --- exec の積み重ね (ステップ 6 → exec 多段化) -----------------------
 * 親が exec を呼んだら、親の trapframe・sepc・sp・cwd を
 * exec_stack へ退避し、子のページ台帳をページ表へ反映して子を
 * 起動する。物理メモリは段ごとにページ単位で割り当てるので
 * (vm.c の台帳)、親のメモリはプールに残ったまま凍結される。
 * 子が exit / 保護違反で終わったら、子のページをプールへ返し、
 * 退避した親の状態を現在の trapframe に書き戻して、親は exec
 * から戻った形で再開する。exec_depth が「今動いている
 * プログラムの段」で、0 がカーネルから直接起動された根の
 * プログラム。深さの上限は sanity の EXEC_MAX_DEPTH で、
 * それより先はプールの残量が実質の上限になる。 */

static struct {
    struct arch_user_ctx ctx;
    char cwd[PATH_MAX];  /* 親の cwd (子が chdir しても戻せるように) */
} exec_stack[EXEC_MAX_DEPTH];

static int exec_depth = 0;  /* 今動いているプログラムの段 */

/* 子のプログラムから親へ戻る共通処理: 子のページを返し、
 * 1 段降りて親の状態 (レジスタ・写像・cwd・fd テーブル) を
 * 復元する。result は親の exec の戻り値になる */
/* 走者の CPU 精算 (実体は走者の退避場所の後ろ) */
static void exec_charge_push(const char *path);
static void exec_charge_pop(void);

/* シグナル終了の後始末 (実体はジョブとオーディオの節)。
 * 段・ジョブが終わる経路は全部ここを通す */
static void sig_level_cleanup(int level, int runner);
static void audio_force_close_level(int level);
static void bridge_reset_owner(int runner);
static void sig_inherit(int dst_level, int src_level);
static void env_record_clear(int level);  /* 実体は環境の節 */

static void resume_parent(struct arch_trap_frame *frame, uint64_t result)
{
    gfx_fb_release_level(exec_depth);  /* 表示の持ち主なら返す (WM 段2) */
    sig_level_cleanup(exec_depth, 0);
    exec_charge_pop();  /* 子の CPU を精算してから段を戻す */
    /* 子が閉じ忘れた SD 書き込みはここで締め、パイプの
     * 参照も解放する (子の fd テーブルはこの後しばらく
     * 残るが、目録の書き戻しはプログラムの終了時点で
     * 済ませるのが約束。パイプの EOF も終了時点で相手へ
     * 届く必要がある) */
    clear_fds(fd_tables[exec_depth]);
    vm_pages_release(exec_depth);  /* 子のページをプールへ返す */
    env_record_clear(exec_depth);  /* 子の envp 台帳も消す */
    exec_depth--;
    arch_user_ctx_set_ret(&exec_stack[exec_depth].ctx, result);
    arch_user_ctx_restore(frame, &exec_stack[exec_depth].ctx);
    vm_apply_pages(exec_depth);  /* 親の台帳をページ表へ戻す */
    proc_set_cwd(exec_stack[exec_depth].cwd);
    fd_table = fd_tables[exec_depth];  /* 親の fd テーブルに戻す */
}

/* exec の引数 (a1 で渡される空白区切りの文字列) の上限 */
#define EXEC_ARGS_MAX 512
#define EXEC_ARGC_MAX 16

/* --- 環境変数と argv 配列 (段0・段1、doc/env-design.md) -------
 * 入口 ABI は a0 = argc、a1 = argv、a2 = envp。起動 syscall
 * exec (8) / job_run (20) の a2 と、新設 exec_argv (26) /
 * job_run_argv (27) の a2 は envp 配列 (呼び出し元のメモリに
 * ある NULL 終端の char * 配列) で、意味は 3 通り:
 *   a2 = NULL     呼び出し元の起動時環境を引き継ぐ
 *   a2 = 空配列   空の環境で起動する
 *   a2 = 配列     その環境で起動する (明示渡しが正)
 * 引き継ぎのために各実行単位の envp の所在 (VA・要素数・
 * 合計バイト数) だけを台帳に記録し、文字列そのものの写しは
 * カーネルに持たない。NULL のときは台帳から読み直して子へ
 * 写す。setenv 等でプログラム側の表を変えた分は含まれない
 * (libc / Nish が現在の環境を明示的に渡す)。
 * 検証は厳しくし、重複名・不正な要素・上限超過・読めない
 * ポインタは黙って切り捨てず起動を -1 で失敗させる。
 * 上限は doc/syscalls.md が正本: 環境は要素 64、合計 4096
 * バイト (NUL 込み)、1 要素 1024 バイト (NUL 込み)、名前は
 * [A-Za-z_][A-Za-z0-9_]*。argv 配列は要素 32、合計 4096
 * バイト (NUL 込み)、1 要素 1024 バイト (NUL 込み)。
 * 初期スタック 16KiB に対して argv + envp の文字列と両配列で
 * 最大約 8.8KiB で、残りがプログラムの初期スタックになる
 * (不足分は従来どおり fault で伸びる)。
 * 読み取り先の作業領域は静的確保にする。起動 syscall の
 * 処理中に別の起動が割り込むことは無く (子が走る前に子の
 * スタックへ写し終える)、入れ子の exec では親の分は既に
 * 子のスタックと台帳へ移っているので、使い回してよい。
 * 大きな局所変数でカーネルスタックを踏まないためでもある */
#define ENV_MAX_COUNT 64
#define ENV_MAX_TOTAL 4096
#define ENV_MAX_ELEM 1024
#define ARGV_ARRAY_MAX_COUNT 32
#define ARGV_ARRAY_MAX_TOTAL 4096
#define ARGV_ARRAY_MAX_ELEM 1024

static char env_scratch[ENV_MAX_TOTAL];
static const char *env_scratch_tokens[ENV_MAX_COUNT];
static int env_scratch_count;
static int env_scratch_total;
static char argv_scratch[ARGV_ARRAY_MAX_TOTAL];
static const char *argv_scratch_tokens[ARGV_ARRAY_MAX_COUNT];

/* 実行単位ごとの envp 所在の台帳 (段番号で引く。前面は
 * exec の段、ジョブはジョブの段) */
static struct {
    uint64_t va;   /* envp 配列の仮想アドレス (0 = 記録なし) */
    int count;     /* 要素数 */
    int total;     /* 文字列の合計バイト数 (NUL 込み) */
} env_records[VM_LEVELS];

static void env_record_set(int level, uint64_t va)
{
    env_records[level].va = va;
    env_records[level].count = env_scratch_count;
    env_records[level].total = env_scratch_total;
}

static void env_record_clear(int level)
{
    env_records[level].va = 0;
    env_records[level].count = 0;
    env_records[level].total = 0;
}

/* 根のプログラムの envp 所在を記録する。kernel.c の
 * start_user_named が user_launch の直前に呼ぶ */
void trap_fg_root_env(uint64_t envp_va, int count, int total)
{
    env_records[0].va = envp_va;
    env_records[0].count = count;
    env_records[0].total = total;
}

/* copy_user_ptr / copy_user_string_strict は uaccess.h へ分離済み */

static int env_name_start(char c)
{
    return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
           c == '_';
}

static int env_name_char(char c)
{
    return env_name_start(c) || (c >= '0' && c <= '9');
}

/* NAME=value の名前部分の長さを返す。形が不正なら -1 */
static int env_name_len(const char *s)
{
    int i;
    if (!env_name_start(s[0])) {
        return -1;
    }
    for (i = 1; env_name_char(s[i]); i++) {
    }
    if (s[i] != '=') {
        return -1;
    }
    return i;
}

/* envp 配列 (va) を検証しながら env_scratch へ読み込む。
 * expected >= 0 なら要素数は台帳の記録どおり expected 個
 * (NULL 引き継ぎで、自分のスタック上の配列を読み直す形)、
 * expected < 0 なら NULL 終端まで数える (明示渡し)。
 * 成功 0、不正・上限超過・読めないポインタは -1 */
static int parse_env_array(uint64_t va, int expected)
{
    int count = 0;
    int total = 0;

    for (;;) {
        uint64_t ptr;
        int len, nlen, limit, i;

        if (expected >= 0 && count >= expected) {
            break;
        }
        if (uaccess_copy_ptr(va + (uint64_t)count * 8, &ptr) != 0) {
            return -1;
        }
        if (ptr == 0) {
            if (expected >= 0) {
                return -1;  /* 台帳の要素数より先に NULL */
            }
            break;
        }
        if (count >= ENV_MAX_COUNT) {
            return -1;
        }
        limit = ENV_MAX_TOTAL - total;
        if (limit > ENV_MAX_ELEM) {
            limit = ENV_MAX_ELEM;
        }
        if (limit <= 0 ||
            uaccess_copy_string_strict(ptr, env_scratch + total,
                                    limit, &len) != 0) {
            return -1;
        }
        nlen = env_name_len(env_scratch + total);
        if (nlen < 0) {
            return -1;
        }
        /* 重複名は後勝ちで畳まず失敗させる (半分だけ渡る
         * 形が一番分かりにくいため。Nish / libc 側では
         * 常に重複なしに保つ) */
        for (i = 0; i < count; i++) {
            const char *prev = env_scratch_tokens[i];
            int plen = env_name_len(prev);
            int j;
            if (plen != nlen) {
                continue;
            }
            for (j = 0; j < nlen; j++) {
                if (prev[j] != env_scratch[total + j]) {
                    break;
                }
            }
            if (j == nlen) {
                return -1;
            }
        }
        env_scratch_tokens[count] = env_scratch + total;
        count++;
        total += len;
    }
    env_scratch_count = count;
    env_scratch_total = total;
    return 0;
}

/* 起動 syscall の a2 (envp) を解釈して env_scratch へ。
 * 呼び出し元は前面プログラムだけ (exec / job_run とも
 * cur_runner == 0 のときだけ通る) なので、引き継ぎ元は
 * 前面の今の段 exec_depth の台帳である */
static int parse_env_arg(uint64_t a2)
{
    if (a2 != 0) {
        return parse_env_array(a2, -1);
    }
    if (env_records[exec_depth].va == 0) {
        env_scratch_count = 0;  /* 記録が無ければ空の環境 */
        env_scratch_total = 0;
        return 0;
    }
    return parse_env_array(env_records[exec_depth].va,
                           env_records[exec_depth].count);
}

/* argv 配列 (exec_argv / job_run_argv の a1) を検証しながら
 * argv_scratch へ読み込む。a1 = NULL と空配列は、従来の
 * 文字列形式で引数が無い場合と同じく argv[0] = プログラム名
 * に落とす。空文字列の要素はそのまま 1 要素として渡す
 * (Nish の展開結果を再分割しないため)。成功 0、失敗 -1 */
static int parse_argv_array(uint64_t va, const char *name,
                            const char **tokens, int *argc_out)
{
    int count = 0;
    int total = 0;

    if (va == 0) {
        tokens[0] = name;
        *argc_out = 1;
        return 0;
    }
    for (;;) {
        uint64_t ptr;
        int len, limit;

        if (uaccess_copy_ptr(va + (uint64_t)count * 8, &ptr) != 0) {
            return -1;
        }
        if (ptr == 0) {
            break;
        }
        if (count >= ARGV_ARRAY_MAX_COUNT) {
            return -1;
        }
        limit = ARGV_ARRAY_MAX_TOTAL - total;
        if (limit > ARGV_ARRAY_MAX_ELEM) {
            limit = ARGV_ARRAY_MAX_ELEM;
        }
        if (limit <= 0 ||
            uaccess_copy_string_strict(ptr, argv_scratch + total,
                                    limit, &len) != 0) {
            return -1;
        }
        argv_scratch_tokens[count] = argv_scratch + total;
        tokens[count] = argv_scratch_tokens[count];
        count++;
        total += len;
    }
    if (count == 0) {
        tokens[0] = name;
        count = 1;
    }
    *argc_out = count;
    return 0;
}

/* 従来の空白区切り引数文字列 (exec / job_run の a1) を割る。
 * 上限 (511 バイト、16 要素) と切り捨ての振る舞いは従来
 * どおりで、互換のため変えない。厳密な検証が要る経路は
 * argv 配列形式 (26 / 27) を使う */
static void parse_args_string(uint64_t a1, const char *name,
                              char *argsbuf, const char **tokens,
                              int *argc_out)
{
    int argc = 0;
    char *p;

    argsbuf[0] = '\0';
    if (a1 != 0 &&
        uaccess_copy_string(a1, argsbuf, EXEC_ARGS_MAX) != 0) {
        argsbuf[0] = '\0';
    }
    p = argsbuf;
    while (*p != '\0' && argc < EXEC_ARGC_MAX) {
        while (*p == ' ' || *p == '\t') {
            p++;
        }
        if (*p == '\0') {
            break;
        }
        tokens[argc++] = p;
        while (*p != '\0' && *p != ' ' && *p != '\t') {
            p++;
        }
        if (*p != '\0') {
            *p = '\0';
            p++;
        }
    }
    if (argc == 0) {
        tokens[0] = name;  /* 引数が無ければ argv[0] = 名前 */
        argc = 1;
    }
    *argc_out = argc;
}

/* 起動 syscall の引数 (argv と envp) をまとめて検証し、
 * カーネル側の作業領域へ読み込む。argv_form = 1 なら
 * a1 は argv 配列、0 なら空白区切り文字列。envp は
 * env_scratch へ入る。成功 0、失敗 -1 (起動しない) */
static int prepare_launch_args(struct arch_trap_frame *frame, int argv_form,
                               const char *name, char *argsbuf,
                               const char **tokens, int *argc_out)
{
    if (argv_form) {
        if (parse_argv_array(arch_tf_arg(frame, 1), name, tokens,
                             argc_out) != 0) {
            return -1;
        }
    } else {
        parse_args_string(arch_tf_arg(frame, 1), name, argsbuf, tokens,
                          argc_out);
    }
    return parse_env_arg(arch_tf_arg(frame, 2));
}


/* elf_load_src へ渡す読み口。相手によらず vnode の
 * 操作表の read を呼ぶ (VFS 骨格) */
static uint64_t vnode_read_adapter(void *file, uint64_t pos,
                                   unsigned char *dst, uint64_t n)
{
    struct vfs_vnode *vn = (struct vfs_vnode *)file;
    if (vn->mnt->ops->read == 0) {
        return 0;
    }
    return vn->mnt->ops->read(vn, pos, dst, n);
}

/* ファイルがどこかの段かジョブで開かれているか (exec と
 * unlink の点検用)。writable_only = 1 なら書き込み用だけ。
 * 実体はジョブの節に置く (ジョブの fd テーブルも見るため) */
static int file_is_open(const struct vfs_vnode *target,
                        int writable_only);

/* 戻り値: 1 = sepc は処理済みなので進めない、0 = 通常どおり進める */
/* exec (8) と exec_argv (26) の共通本体。argv_form = 1 なら
 * a1 は argv 配列、0 なら従来の空白区切り文字列。どちらも
 * a2 は envp 配列 (NULL = 起動時環境の引き継ぎ) */
static int do_exec(struct arch_trap_frame *frame, int argv_form)
{
    char name[PATH_MAX];
    char abs[PATH_MAX];
    char argsbuf[EXEC_ARGS_MAX];
    const char *tokens[ARGV_ARRAY_MAX_COUNT];
    int argc = 0;
    struct vfs_vnode vn;
    struct user_pages *up;
    uint64_t entry;
    int i;

    if (uaccess_copy_string(arch_tf_arg(frame, 0), name, sizeof(name)) != 0) {
        arch_tf_set_ret(frame, (uint64_t)-1);
        return 0;
    }
    if (exec_depth >= EXEC_MAX_DEPTH) {
        /* sanity 上限。これ以上は積み重ねない (仕様として
         * syscalls.md に明記)。戻り値の -1 だけでは理由が
         * 分からないので、ログに理由を残す (klog) */
        kputs("exec: denied, depth limit: ");
        kputs(name);
        kputc('\n');
        arch_tf_set_ret(frame, (uint64_t)-1);
        return 0;
    }
    if (resolve_path(name, abs) != 0) {
        arch_tf_set_ret(frame, (uint64_t)-1);
        return 0;
    }
    /* 引数 (a1) と環境 (a2) を親のメモリから検証して読む。
     * 不正な envp / argv 配列は、ファイルを引く前に -1 で
     * 弾く (半分だけ渡して起動しない) */
    if (prepare_launch_args(frame, argv_form, name, argsbuf,
                            tokens, &argc) != 0) {
        kputs("exec: bad argv/env: ");
        kputs(name);
        kputc('\n');
        arch_tf_set_ret(frame, (uint64_t)-1);
        return 0;
    }
    /* 相手によらず vnode で引く。実行ビットはモードの実物
     * (FAT は別名 .ELF から合成、kfs は inode の値)。
     * 書き込み用に開かれているファイルは、書き戻しが
     * close まで済んでいないので実行しない (決め事4) */
    if (vfs_lookup_abs(abs, &vn) != 0 || vn.type != VFS_TYPE_REG) {
        arch_tf_set_ret(frame, (uint64_t)-1);
        return 0;
    }
    if (!(vn.mode & FS_MODE_X)) {
        kputs("exec: not executable: ");
        kputs(name);
        kputc('\n');
        arch_tf_set_ret(frame, (uint64_t)-1);
        return 0;
    }
    if (file_is_open(&vn, 1)) {
        kputs("exec: file open for writing: ");
        kputs(name);
        kputc('\n');
        arch_tf_set_ret(frame, (uint64_t)-1);
        return 0;
    }
    /* 子の段の台帳へ ELF を読み、スタックの初期分 (16KB) を
     * 用意する。どちらか失敗したら、取ったページを返して
     * 起動失敗 (-1) にする */
    up = vm_pages(exec_depth + 1);
    vm_pages_release(exec_depth + 1);  /* 前の残りがあれば返す */
    entry = elf_load_src(&vn, vnode_read_adapter, up);
    if (entry == 0 || vm_stack_prepare(up, 16384) != 0) {
        /* 失敗の具体的な理由 (プール枯渇、ELF の形など) は
         * elf.c / vm.c 側がログに残す。ここでは対象だけ残す */
        kputs("exec: cannot load: ");
        kputs(name);
        kputc('\n');
        vm_pages_release(exec_depth + 1);
        arch_tf_set_ret(frame, (uint64_t)-1);
        return 0;
    }

    /* 親の状態を退避スタックへ積む (復帰時は exec の次命令から再開) */
    arch_user_ctx_save_syscall_next(&exec_stack[exec_depth].ctx, frame);
    /* cwd は子へ引き継ぐ (そのまま)。親の分は退避しておき、
     * 子が chdir しても resume_parent で戻す */
    {
        const char *cwd = proc_cwd();
        int i2 = 0;
        while (cwd[i2] != '\0' && i2 < PATH_MAX - 1) {
            exec_stack[exec_depth].cwd[i2] = cwd[i2];
            i2++;
        }
        exec_stack[exec_depth].cwd[i2] = '\0';
    }
    exec_charge_push(name);  /* 親の CPU を精算し、子の名前と
                              * CPU を新しい段に用意する */
    sig_inherit(exec_depth + 1, exec_depth);
    exec_depth++;
    /* 子は fd 0/1/2 を親から引き継ぎ、3 以降は空で始める。
     * 親のテーブルは親の段に残るので、子の終了後に親の fd が
     * そのまま使える (標準 fd の引き継ぎは stderr 設計 段1) */
    fd_table = fd_tables[exec_depth];
    clear_fds(fd_table);
    fd_inherit_std(fd_table, fd_tables[exec_depth - 1]);
    vm_apply_pages(exec_depth);  /* 子の台帳をページ表へ反映 */

    /* 引数と環境は子のスタック末尾に置く (台帳経由の書き込み
     * なのでページ表の切り替え前後どちらでもよい)。置けな
     * ければ積んだものを巻き戻して起動失敗にする */
    {
        uint64_t argv_va, envp_va;
        uint64_t sp = user_stack_setup_argv_env(
            up, argc, tokens, env_scratch_count,
            env_scratch_tokens, &argv_va, &envp_va);
        if (sp == 0) {
            /* 実質プール枯渇のときだけ到達する経路 */
            kputs("exec: cannot place argv/env: ");
            kputs(name);
            kputc('\n');
            resume_parent(frame, (uint64_t)-1);
            return 1;  /* sepc は resume_parent が親側に設定済み */
        }
        /* レジスタは汚れたまま渡さないようゼロにしておく。
         * 入口の約束どおり argc / argv / envp を渡し、
         * FPU も使える状態で始める。envp の所在は台帳へ記録し、
         * 子が a2 = NULL で孫を起動したときの引き継ぎ元にする */
        arch_tf_setup_entry(frame, entry, sp, (uint64_t)argc,
                            argv_va, envp_va);
        env_record_set(exec_depth, envp_va);
    }
    /* 前面の窓のタイトルを実行したプログラム名へ
     * (画面表示 段B。do_exec は前面からしか呼ばれない。
     * 戻っても戻さない割り切り) */
    gfx_fg_title(name);
    return 1;
}

/* --- ジョブ (スケジューラ段3、doc/jobs-design.md) -------------------
 * exec の「親が凍結する」モデルを広げ、ユーザープログラムを
 * バックグラウンドのジョブとして常駐・並行実行させる仕組み。
 *
 * 「走者 (runner)」が単位: 前面の走者 1 つ (根のプログラムと
 * exec の段の流れ。番号 0) と、ジョブの走者 最大 JOB_MAX 本
 * (番号 1〜JOB_MAX = ジョブ番号)。同時に CPU を使うのは
 * 1 つだけで、切り替えはトラップの区切りでだけ起きる:
 *   - タイマ割り込み (ユーザーモードから): ラウンドロビン
 *   - getc: 持ち主の待ちでジョブへ / bg ジョブは停止
 *   - ジョブの exit / フォルト: 次の走者へ (待つ前面がいれば
 *     ステータスを渡して起こす)
 *   - job_wait: 前面が待ちに入り、対象に番が回る
 * 各ジョブはページ台帳・fd テーブル・cwd を専用に持ち、
 * 切り替えでは相手のものを差し替える (resume_parent の
 * 一般化)。前面の走者にも、ジョブへ番を渡している間の
 * 文脈の退避場所 (fg_save) を 1 組持つ。
 * exec_depth は前面の走者の中だけの話で、ジョブが走って
 * いる間は値が残っているだけで参照されない (syscall の
 * 振り分けは cur_runner で行う)。 */

#define JOB_FREE 0
#define JOB_RUNNING 1  /* 実行可能 (走っている最中も含む) */
#define JOB_STOPPED 2  /* 入力待ちで停止 (bg の getc) */
#define JOB_DONE 3     /* 終わった (回収待ち、status が有効) */
#define JOB_SLEEPING 4 /* sleep_ms で寝ている (sleep_until まで) */
#define JOB_PIPE_WAIT 5 /* パイプの読み書き待ち (pipe_wait の実体) */
#define JOB_LOCK_WAIT 6 /* flock のロック待ち (lock_wait の実体番号) */

struct job_slot {
    struct arch_user_ctx ctx; /* 退避したレジスタ・PC・ユーザー sp */
    uint64_t status;      /* JOB_DONE のときの終了ステータス */
    int pid;              /* プロセス ID (上限で一周し、空きを再利用) */
    int ppid;             /* 起動した前面プログラムの PID */
    int state;
    char name[32];        /* jobs 表示用 (起動時に渡された名前) */
    char cwd[PATH_MAX];
    uint64_t cpu;         /* 使った CPU 時間の積算 (time CSR の刻み) */
    uint64_t sleep_until; /* JOB_SLEEPING の起床時刻 (time CSR) */
    int pipe_wait;        /* JOB_PIPE_WAIT のパイプ実体番号 (-1 = なし) */
    int pipe_wait_write;  /* 1 = 書き待ち、0 = 読み待ち */
    int lock_wait;        /* JOB_LOCK_WAIT のファイル実体番号 (-1 = なし) */
};

static struct job_slot jobs[JOB_MAX];

/* 前面の走者の退避場所。valid は「退避中」を表し、その間は
 * ジョブのどれかが走っている。blocked は job_wait で
 * 待っている状態で、wait_job のジョブが終わるまで前面は
 * 実行可能にならない */
static struct {
    struct arch_user_ctx ctx;
    char cwd[PATH_MAX];
    int valid;
    int blocked;
    int wait_job;  /* 待ち対象のジョブ番号 (0 = なし) */
    int sleeping;  /* sleep_ms で寝ている */
    uint64_t sleep_until; /* 前面の起床時刻 (time CSR) */
    uint64_t getc_until;  /* getc タイムアウトの期限 (0 = 無限) */
    int pipe_wait;        /* パイプ待ちの実体番号 (-1 = なし) */
    int pipe_wait_write;  /* 1 = 書き待ち、0 = 読み待ち */
    int lock_wait;        /* ロック待ちのファイル実体番号 (-1 = なし) */
} fg_save = { .pipe_wait = -1, .lock_wait = -1 };

static int cur_runner = 0;     /* 今走っている走者 (0 = 前面) */
static int console_owner = 0;  /* コンソールの持ち主 (0 = 前面) */

/* 今走っているプログラムの段 (vm.h の台帳番号)。
 * 前面は exec の深さ、ジョブはジョブの段。表示の
 * 持ち主 (fb_claim 70) の区別に使う。走者番号だけでは
 * 前面の親 (シェル) と子 (wm) を取り違えるため */
static int cur_level(void)
{
    return cur_runner == 0 ? exec_depth
                           : JOB_LEVEL_BASE + cur_runner - 1;
}

/* --- シグナル (doc/signal-design.md 段0〜2、段3の一部) --------------
 * SIGINT (2) / SIGKILL (9) / SIGTERM (15) の3つだけを持つ。
 * 動作 (既定 / 無視 / 捕捉) と保留は実行単位ごと、つまり
 * vm の段ごと (前面は exec の段、ジョブはジョブの段) に持つ。
 * 捕捉は非同期ハンドラではなく、保留フラグと待ちの
 * -4 (EINTR) で気づく形。既定動作と SIGKILL はカーネルが
 * 対象を終了させる。終了ステータスは -(100 + 番号)。
 * 検出は入力層: cooked では Ctrl-C (0x03) を文字として
 * 配らず、コンソールの持ち主への SIGINT にする。
 * raw では文字として配る。モードはセッションに1つで、
 * 設定した段が終わったら cooked へ戻る */

#define SIG_INT 2
#define SIG_KILL 9
#define SIG_TERM 15
#define SIG_ACT_DFL 0
#define SIG_ACT_IGN 1
#define SIG_ACT_CATCH 2
#define SIG_EINTR (-4)  /* 待ちの打ち切り戻り値 (EINTR 相当) */

static int sig_disp[VM_LEVELS][2];     /* [段][0=INT, 1=TERM] */
static int sig_pending[VM_LEVELS];     /* ビット 0=INT、1=TERM。
                                        * マスク中の保留もここに
                                        * 覚える (解除で届ける) */
static int sig_mask[VM_LEVELS];        /* シグナルマスク。
                                        * ビットは pending と同じ
                                        * 並び (0=INT、1=TERM)。
                                        * syscall 85 の外向き表現
                                        * (ビット位置 = 番号) とは
                                        * 変換して渡す */
static int console_raw;                /* 1 = raw モード */
static int console_raw_level = -1;     /* raw にした段 (-1 = なし) */

static int sig_index(int sig)
{
    return sig == SIG_INT ? 0 : sig == SIG_TERM ? 1 : -1;
}

/* マスクの外向き表現 (syscall 85、doc/syscalls.md):
 * 64 ビットのビット列で、ビット位置はシグナル番号
 * そのもの (SIGINT = 1<<2、SIGTERM = 1<<15)。
 * SIGKILL (1<<9) と存在しないシグナルのビットは
 * 入力では黙って無視し、出力にも現れない
 * (POSIX sigprocmask: SIGKILL は止められない。
 * sigfillset の全ビット指定をそのまま受けるため) */
#define SIG_MASK_BIT(sig) (1ULL << (sig))

static int sig_mask_from_user(uint64_t bits)
{
    int m = 0;
    if (bits & SIG_MASK_BIT(SIG_INT)) {
        m |= 1 << 0;
    }
    if (bits & SIG_MASK_BIT(SIG_TERM)) {
        m |= 1 << 1;
    }
    return m;
}

static uint64_t sig_mask_to_user(int m)
{
    uint64_t bits = 0;
    if (m & (1 << 0)) {
        bits |= SIG_MASK_BIT(SIG_INT);
    }
    if (m & (1 << 1)) {
        bits |= SIG_MASK_BIT(SIG_TERM);
    }
    return bits;
}

static int level_of_runner(int runner)
{
    return runner == 0 ? exec_depth
                       : JOB_LEVEL_BASE + runner - 1;
}

/* 段のシグナル状態を消す。raw モードの持ち主なら
 * cooked へ戻し、オーディオとホストブリッジの
 * 所有もここで片付ける (終了経路共通の後始末) */
static void sig_level_cleanup(int level, int runner)
{
    sig_disp[level][0] = SIG_ACT_DFL;
    sig_disp[level][1] = SIG_ACT_DFL;
    sig_pending[level] = 0;
    sig_mask[level] = 0;
    if (console_raw_level == level) {
        console_raw = 0;
        console_raw_level = -1;
    }
    audio_force_close_level(level);
    bridge_reset_owner(runner);
}

/* exec の子・job_run のジョブへの継承: 無視は引き継ぎ、
 * 捕捉は既定へ戻す (Unix の約束)。マスクも引き継ぐ
 * (POSIX の exec の約束)。保留は引き継がない */
static void sig_inherit(int dst_level, int src_level)
{
    int i;
    for (i = 0; i < 2; i++) {
        sig_disp[dst_level][i] =
            sig_disp[src_level][i] == SIG_ACT_IGN
                ? SIG_ACT_IGN : SIG_ACT_DFL;
    }
    sig_pending[dst_level] = 0;
    sig_mask[dst_level] = sig_mask[src_level];
}

/* 今の走者に捕捉済みの保留があるか (待ちの打ち切り判定)。
 * あれば消して 1 を返す。マスク中の保留は数えない
 * (解除されるまで待ちを -4 で打ち切らない。
 * POSIX sigprocmask の約束) */
static int sig_take_pending_cur(void)
{
    int level = cur_level();
    int ready = sig_pending[level] & ~sig_mask[level];
    if (ready != 0) {
        sig_pending[level] &= ~ready;
        return 1;
    }
    return 0;
}

/* セッションの putc の行き先 (VT 週末版 W1)。
 * 0 = UART、1 = LCD キュー、2 = 両方。既定 0。
 * カーネル自身の kputs は従来どおり UART 固定 */
static int session_out_mode = 0;

/* LCD 行きの putc を溜めるリング (vtcon が 55 で
 * drain する)。作り手を止めないため、満杯なら捨てて
 * 数えるだけにする (realtime 原則 1) */
#define LCD_CON_RING_SIZE 4096
static char lcd_con_ring[LCD_CON_RING_SIZE];
static int lcd_con_head = 0;  /* 次に書く位置 */
static int lcd_con_tail = 0;  /* 次に読む位置 */
static uint64_t lcd_con_dropped = 0;

static void lcd_con_put(char c)
{
    int next = lcd_con_head + 1;
    if (next >= LCD_CON_RING_SIZE) {
        next = 0;
    }
    if (next == lcd_con_tail) {
        lcd_con_dropped++;  /* 満杯: 捨てる */
        return;
    }
    lcd_con_ring[lcd_con_head] = c;
    lcd_con_head = next;
}

/* コンソール出力 1 文字。セッションの行き先
 * (session_out_mode) で UART / LCD キューへ振り分ける。
 * putc syscall と、コンソール出力 fd への write の共通経路。
 * カーネル自身の kputs はここを通らない (UART 固定) */
static void console_putc(char c)
{
    if (session_out_mode != 1) {
        uart_putc(c);
    }
    if (session_out_mode != 0) {
        lcd_con_put(c);
    }
}

/* 前面の持ち主が SYS_GETC の待ちの中にいるか
 * (スクリーンセーバーの段2 判定用、doc/screensaver-
 * design.md)。持ち主の getc ポーリングループの入口で
 * 立て、文字が返るときに落とす。ジョブへ番を渡して
 * 止まっている間も立ったまま (前面は getc の中、という
 * 事実は変わらないため) */
static int fg_getc_wait;

/* --- 走者の CPU 時間と名前 (top の材料) ------------------------------
 * 走者が切り替わる地点 (restore_runner、exec の段の出入り)
 * で、前回の精算からの分を今の走者へ足す。前面は exec の
 * 段ごとに名前と CPU を持つ (段 0 = 根のプログラム)。
 * 前面が getc の待ちに入っている間と、止まっている
 * ジョブの分は数えない (待機は CPU 使用ではない) */
/* 前面の段ごとの表示名。根 (段 0) は起動したプログラムの
 * 名前を trap_fg_root_name で受け取る (旧実装は "nish"
 * 決め打ちで、段4 で getty が根になってから実態とずれた) */
static char fg_name[EXEC_MAX_DEPTH + 1][32];
static uint64_t fg_cpu[EXEC_MAX_DEPTH + 1];

/* --- PID (doc/fork-design.md 段0の先行分) --------------------------
 * 実行単位 (前面の exec の各段とジョブ) ごとに PID を
 * 割り当てる。最初に起動する根のプログラム (通常は
 * getty) が PID 1 になる。番号は順に増え、上限
 * KOSABA_PID_MAX に達したら 1 へ戻って空いている
 * 番号を探す (使用中の PID は飛ばすので、常駐や
 * 前面の祖先と衝突しない。終わった番号は一周後に
 * 再利用される)。上限の既定値は BSD 系 (OpenBSD /
 * FreeBSD の sys/sys/proc.h の PID_MAX) と同じ 99999
 * で、ビルド時の環境変数 KOSABA_PID_MAX で変えられる
 * (build.sh が -DKOSABA_PID_MAX=... で渡す)。起動時
 * パラメータの仕組みは現行カーネルに無いので、当面は
 * ビルド時パラメータだけである。親 PID (ppid) は
 * exec の親・job_run の起動元の PID で、根は 0。
 * fork 自体は次段で、ここでは番号と対象指定だけを
 * 先に入れる */
#ifndef KOSABA_PID_MAX
#define KOSABA_PID_MAX 99999
#endif
/* 同時に存在しうる実行単位は前面の全段
 * (EXEC_MAX_DEPTH + 1) とジョブ (JOB_MAX) の合計まで
 * なので、上限がそれ以下だと空きが無くなりうる。
 * 余裕を見て 32 未満はビルド時に弾く */
#if KOSABA_PID_MAX < 32
#error "KOSABA_PID_MAX must be at least 32"
#endif
static int fg_pid[EXEC_MAX_DEPTH + 1];
static int fg_ppid[EXEC_MAX_DEPTH + 1];
static int next_pid = 1;

/* その PID が今使われているか (前面の全段と、回収待ちを
 * 含むジョブ。終わって消えた段・枠の pid は 0 に
 * 戻してあるので当たらない) */
static int pid_in_use(int pid)
{
    int i;
    for (i = 0; i <= EXEC_MAX_DEPTH; i++) {
        if (fg_pid[i] == pid) {
            return 1;
        }
    }
    for (i = 0; i < JOB_MAX; i++) {
        if (jobs[i].state != JOB_FREE && jobs[i].pid == pid) {
            return 1;
        }
    }
    return 0;
}

static int pid_alloc(void)
{
    int pid = next_pid;
    while (pid_in_use(pid)) {
        pid = pid >= KOSABA_PID_MAX ? 1 : pid + 1;
    }
    next_pid = pid >= KOSABA_PID_MAX ? 1 : pid + 1;
    return pid;
}

/* 今走っている実行単位の PID / 親 PID */
static int cur_pid(void)
{
    return cur_runner == 0 ? fg_pid[exec_depth]
                           : jobs[cur_runner - 1].pid;
}

static int cur_ppid(void)
{
    return cur_runner == 0 ? fg_ppid[exec_depth]
                           : jobs[cur_runner - 1].ppid;
}
static uint64_t runner_charge_last;
static int runner_charge_started;

static void copy_str(char *dst, const char *src, int max);

static void charge_runner(void)
{
    uint64_t now = arch_time_raw();
    if (!runner_charge_started) {
        runner_charge_started = 1;
        runner_charge_last = now;
        return;
    }
    if (cur_runner == 0) {
        if (!fg_getc_wait && !fg_save.blocked && !fg_save.sleeping &&
            fg_save.pipe_wait < 0 &&
            fg_save.lock_wait < 0) {
            fg_cpu[exec_depth] += now - runner_charge_last;
        }
    } else {
        struct job_slot *j = &jobs[cur_runner - 1];
        if (j->state == JOB_RUNNING) {
            j->cpu += now - runner_charge_last;
        }
    }
    runner_charge_last = now;
}

/* パスの最後の要素だけを取り出す (表示用の名前) */
static const char *base_name(const char *path)
{
    const char *b = path;
    const char *p;
    for (p = path; *p != '\0'; p++) {
        if (*p == '/') {
            b = p + 1;
        }
    }
    return b;
}

/* 根のプログラム (カーネルが直接起動する前面) の表示名を
 * 記録する。kernel.c の start_user_named が user_launch の
 * 直前に呼ぶ (ps の run 0 行が実態の名前で出るように) */
void trap_fg_root_name(const char *name)
{
    copy_str(fg_name[0], base_name(name), sizeof(fg_name[0]));
    fg_pid[0] = pid_alloc();  /* 最初の根 (getty) が PID 1 */
    fg_ppid[0] = 0;
    fg_cpu[0] = 0;
}

/* バッファへの追記ヘルパ (SYS_TASKS の走者行用) */
static int buf_put_ch(char *buf, int n, int max, char c)
{
    if (n < max) {
        buf[n++] = c;
    }
    return n;
}

static int buf_puts(char *buf, int n, int max, const char *s)
{
    while (*s != '\0') {
        n = buf_put_ch(buf, n, max, *s++);
    }
    return n;
}

static int buf_put_dec(char *buf, int n, int max, uint64_t v)
{
    char rev[20];
    int m = 0;
    if (v == 0) {
        rev[m++] = '0';
    }
    while (v > 0) {
        rev[m++] = (char)('0' + (v % 10));
        v /= 10;
    }
    while (m > 0) {
        n = buf_put_ch(buf, n, max, rev[--m]);
    }
    return n;
}

/* 走者の行をタスク一覧の後ろへ足す (SYS_TASKS から)。
 * 形は "pid N: 名前 状態 cpu=ミリ秒 ppid=M" で、前面は
 * exec の全段 (根から最深まで。最深以外は親として
 * 凍結中なので waiting)、ジョブは末尾に job=K を付ける */
static int tasks_append_runners(char *buf, int n, int max)
{
    int r, d;
    for (d = 0; d <= exec_depth; d++) {
        n = buf_puts(buf, n, max, "pid ");
        n = buf_put_dec(buf, n, max, (uint64_t)fg_pid[d]);
        n = buf_puts(buf, n, max, ": ");
        n = buf_puts(buf, n, max, fg_name[d]);
        n = buf_put_ch(buf, n, max, ' ');
        n = buf_puts(buf, n, max,
                     d < exec_depth ? "waiting" :
                     fg_save.blocked ? "waiting" :
                     fg_save.sleeping ? "sleeping" :
                     fg_save.pipe_wait >= 0 ? "pipe" :
                     fg_save.lock_wait >= 0 ? "lock" :
                     fg_getc_wait ? "input" : "running");
        n = buf_puts(buf, n, max, " cpu=");
        n = buf_put_dec(buf, n, max,
                        fg_cpu[d] / (arch_time_freq() / 1000));
        n = buf_puts(buf, n, max, " ppid=");
        n = buf_put_dec(buf, n, max, (uint64_t)fg_ppid[d]);
        n = buf_put_ch(buf, n, max, '\n');
    }
    for (r = 1; r <= JOB_MAX; r++) {
        struct job_slot *j = &jobs[r - 1];
        if (j->state == JOB_FREE) {
            continue;
        }
        n = buf_puts(buf, n, max, "pid ");
        n = buf_put_dec(buf, n, max, (uint64_t)j->pid);
        n = buf_puts(buf, n, max, ": ");
        n = buf_puts(buf, n, max, j->name);
        n = buf_put_ch(buf, n, max, ' ');
        n = buf_puts(buf, n, max,
                     j->state == JOB_RUNNING ? "running" :
                     j->state == JOB_STOPPED ? "stopped" :
                     j->state == JOB_SLEEPING ? "sleeping" :
                     j->state == JOB_PIPE_WAIT ? "pipe" :
                     j->state == JOB_LOCK_WAIT ? "lock" : "done");
        n = buf_puts(buf, n, max, " cpu=");
        n = buf_put_dec(buf, n, max, j->cpu / (arch_time_freq() / 1000));
        n = buf_puts(buf, n, max, " ppid=");
        n = buf_put_dec(buf, n, max, (uint64_t)j->ppid);
        n = buf_puts(buf, n, max, " job=");
        n = buf_put_dec(buf, n, max, (uint64_t)r);
        n = buf_put_ch(buf, n, max, '\n');
    }
    return n;
}

/* exec の段の出入り (do_exec / resume_parent から)。
 * push: 親の分を精算し、新しい段の名前と CPU を用意する。
 * pop: 子の分を精算する (名前と CPU は段に残るが、次に
 * その段へ入るとき push で用意し直す) */
static void exec_charge_push(const char *path)
{
    charge_runner();
    copy_str(fg_name[exec_depth + 1], base_name(path),
             sizeof(fg_name[0]));
    fg_cpu[exec_depth + 1] = 0;
    fg_pid[exec_depth + 1] = pid_alloc();
    fg_ppid[exec_depth + 1] = fg_pid[exec_depth];
}

static void exec_charge_pop(void)
{
    charge_runner();
    fg_pid[exec_depth] = 0;  /* 終わった子の PID は消す */
    fg_ppid[exec_depth] = 0;
}

/* 文字列を固定長バッファへ写す (末尾は必ず NUL) */
static void copy_str(char *dst, const char *src, int max)
{
    int i = 0;
    while (src[i] != '\0' && i < max - 1) {
        dst[i] = src[i];
        i++;
    }
    dst[i] = '\0';
}

/* 今の走者の文脈 (レジスタ・PC・ユーザー sp・cwd) を
 * その走者の退避場所へ保存する。mode:
 *   0 = 割り込みで中断した現在位置そのまま (ラウンドロビン用)
 *   1 = syscall 再実行位置 (ブロック待ち用)
 *   2 = 割り込み・syscall 待ちのどちらでも続行できる位置 (先取り用) */
static void save_runner_mode(struct arch_trap_frame *frame, int mode)
{
    struct arch_user_ctx *dst;
    if (cur_runner == 0) {
        dst = &fg_save.ctx;
        copy_str(fg_save.cwd, proc_cwd(), PATH_MAX);
        fg_save.valid = 1;
    } else {
        struct job_slot *j = &jobs[cur_runner - 1];
        dst = &j->ctx;
        copy_str(j->cwd, proc_cwd(), PATH_MAX);
    }
    if (mode == 0) {
        arch_user_ctx_save(dst, frame);
    } else if (mode == 1) {
        arch_user_ctx_save_syscall_retry(dst, frame);
    } else {
        arch_user_ctx_save_preempt(dst, frame);
    }
}

static void save_runner_interrupt(struct arch_trap_frame *frame)
{
    save_runner_mode(frame, 0);
}

static void save_runner_syscall_retry(struct arch_trap_frame *frame)
{
    save_runner_mode(frame, 1);
}

static void save_runner_preempt(struct arch_trap_frame *frame)
{
    save_runner_mode(frame, 2);
}

/* 走者 runner の退避済み文脈を今のトラップの frame へ戻し、
 * ページ台帳・fd テーブル・cwd をその走者のものに切り替える。
 * この後のトラップ復帰で、その走者の続きが走る */
static void restore_runner(struct arch_trap_frame *frame, int runner)
{
    charge_runner();  /* 切り替わる前に今の走者へ精算する */
    if (runner == 0) {
        arch_user_ctx_restore(frame, &fg_save.ctx);
        proc_set_cwd(fg_save.cwd);
        fg_save.valid = 0;
        fd_table = fd_tables[exec_depth];  /* 前面の今の段の表 */
        vm_apply_pages(exec_depth);
    } else {
        struct job_slot *j = &jobs[runner - 1];
        int level = JOB_LEVEL_BASE + (runner - 1);
        if (j->state == JOB_SLEEPING) {
            j->state = JOB_RUNNING;  /* 寝ていたジョブの再開 */
        }
        arch_user_ctx_restore(frame, &j->ctx);
        proc_set_cwd(j->cwd);
        fd_table = fd_tables[level];
        vm_apply_pages(level);
    }
    cur_runner = runner;
}

/* 走者が「実行可能」か。前面は job_wait で待っている間だけ
 * 実行可能でない。ジョブは RUNNING のときだけ */
static int runner_runnable(int r)
{
    if (r == 0) {
        if (fg_save.blocked || fg_save.pipe_wait >= 0 ||
            fg_save.lock_wait >= 0) {
            return 0;
        }
        /* 寝ている前面は、起床時刻を過ぎたら実行可能に戻る */
        return !fg_save.sleeping || arch_time_raw() >= fg_save.sleep_until;
    }
    if (jobs[r - 1].state == JOB_SLEEPING) {
        return arch_time_raw() >= jobs[r - 1].sleep_until;
    }
    return jobs[r - 1].state == JOB_RUNNING;
}

/* ラウンドロビン: 今の走者の次から順に実行可能な走者を探す。
 * 誰もいなければ今の走者を返す */
static int pick_next_runner(void)
{
    int k, r;
    for (k = 1; k <= JOB_MAX; k++) {
        r = (cur_runner + k) % (JOB_MAX + 1);
        if (runner_runnable(r)) {
            return r;
        }
    }
    return cur_runner;
}

/* パイプ待ちの走者を起こす (pipe_ref_dec と読み書きの
 * 完了から呼ぶ)。該当する待ち全員を起こしてよい。最初に
 * 走った者が条件を消費し、他は syscall のやり直しで
 * 待ち直す。公平さの保証は当面しない */
static void pipe_wake(int idx, int for_write)
{
    int i;
    if (fg_save.pipe_wait == idx &&
        fg_save.pipe_wait_write == for_write) {
        fg_save.pipe_wait = -1;
    }
    for (i = 0; i < JOB_MAX; i++) {
        struct job_slot *j = &jobs[i];
        if (j->state == JOB_PIPE_WAIT && j->pipe_wait == idx &&
            j->pipe_wait_write == for_write) {
            j->pipe_wait = -1;
            j->state = JOB_RUNNING;
        }
    }
}

/* ロック解放で待ち手を起こす (lock_release_ofd と
 * 降格変換から呼ぶ)。該当する待ち全員を起こして
 * よい。最初に走った者が取り、他は syscall の
 * やり直しで待ち直す (パイプ待ちと同じ割り切りで、
 * 公平さは約束しない) */
static void lock_wake_entity(int ent_index)
{
    int i;
    if (fg_save.lock_wait == ent_index) {
        fg_save.lock_wait = -1;
    }
    for (i = 0; i < JOB_MAX; i++) {
        struct job_slot *j = &jobs[i];
        if (j->state == JOB_LOCK_WAIT &&
            j->lock_wait == ent_index) {
            j->lock_wait = -1;
            j->state = JOB_RUNNING;
        }
    }
}

/* 生きているジョブ (FREE でないスロット) があるか */
static int jobs_any_active(void)
{
    int i;
    for (i = 0; i < JOB_MAX; i++) {
        if (jobs[i].state != JOB_FREE) {
            return 1;
        }
    }
    return 0;
}

/* 指定した走者を除いて、生きているジョブがあるか。
 * セーバーの環境判定用: 帯の窓の持ち主 (時計) は常駐
 * ジョブなので、数に入れるとセーバーが永遠に起きない */
/* セーバーの判定用: 常駐の基盤ジョブを除いて、通常の
 * ジョブが 1 つでも居るか。基盤ジョブは getty が Nish
 * より先に起こすもの (帯の窓の持ち主 = 時計と、LCD 側の
 * 端末エミュレータ vtcon) で、居ること自体は「人が
 * 使っている」合図にならない。基盤が増えたらここに足す */
static int jobs_any_active_except_residents(void)
{
    int i;
    int strip = gfx_strip_runner();
    for (i = 0; i < JOB_MAX; i++) {
        if (jobs[i].state == JOB_FREE) {
            continue;
        }
        if (strip >= 1 && i == strip - 1) {
            continue;
        }
        if (str_eq(jobs[i].name, "/sbin/vtcon")) {
            continue;
        }
        return 1;
    }
    return 0;
}

/* スクリーンセーバー (saver.c) への走者状態の公開
 * (doc/screensaver-design.md の段2 の定義)。前面が
 * シェルの入力待ちとは「持ち主が前面で、前面の段が
 * 根 (exec_depth == 0) で、その根が getc の待ちの中に
 * いる」こと。子プログラムの入力待ちは数に入らない */
int trap_saver_env(void)
{
    int env = 0;
    if (jobs_any_active_except_residents()) {
        env |= TRAP_SAVER_JOBS_PRESENT;
    }
    if (console_owner == 0 && cur_runner == 0 && exec_depth == 0 &&
        fg_getc_wait) {
        env |= TRAP_SAVER_FG_SHELL_WAIT;
    }
    return env;
}

/* タイマ割り込みからのラウンドロビン (trap_handler が
 * ユーザーモードからの割り込みで呼ぶ)。ジョブが 1 つも
 * 無ければ従来の挙動と完全に同じ (何もしない) */
static void job_round_robin(struct arch_trap_frame *frame)
{
    int next;
    if (!jobs_any_active()) {
        return;
    }
    next = pick_next_runner();
    if (next != cur_runner) {
        save_runner_interrupt(frame);
        restore_runner(frame, next);
    }
}

/* 符号つき 10 進をログ専用で残す (終了ステータスは
 * -2 もありうる)。ジョブの終了は普段の画面には出さず、
 * dmesg で追える形にする。前面やパイプラインの結果表示は
 * Nish が持ち、-v のときだけ各段の終了も出す */
static void lkput_sdec(uint64_t v)
{
    int64_t sv = (int64_t)v;
    if (sv < 0) {
        lkputc('-');
        lkput_dec((uint64_t)(-sv));
    } else {
        lkput_dec(v);
    }
}

/* ジョブを終わらせる共通処理 (exit / フォルト / シグナル)。
 * ページを返し、fd を締めて、ログに 1 行残す。job_wait で
 * 待っている前面がいれば、ステータスを渡して前面を起こし、
 * スロットは回収済み (FREE) にする。いなければ done として
 * 残す。戻り値: 1 = frame に次の走者の文脈が入っている
 * (呼び出し側はそのままトラップから戻る)、0 = frame は
 * 呼び出し側のまま (他ジョブの後始末だけした) */
static int terminate_job(struct arch_trap_frame *frame, int jobno,
                         uint64_t status)
{
    struct job_slot *j = &jobs[jobno - 1];
    int level = JOB_LEVEL_BASE + (jobno - 1);

    sig_level_cleanup(level, jobno);
    gfx_fb_release_level(level);  /* 表示の持ち主なら返す (WM 段2) */
    gfx_window_done(jobno);  /* ジョブの窓を終了の見た目に (段B) */

    clear_fds(fd_tables[level]);  /* SD 書き込みの締めも含む */
    vm_pages_release(level);
    env_record_clear(level);
    lkputs("job: done ");
    lkputs(j->name);
    lkputs(" status=");
    lkput_sdec(status);
    lkputc('\n');
    j->pipe_wait = -1;
    j->lock_wait = -1;
    j->sleep_until = 0;

    if (fg_save.blocked && fg_save.wait_job == jobno) {
        j->state = JOB_FREE;
        arch_user_ctx_finish_syscall(&fg_save.ctx, status);
        fg_save.blocked = 0;
        fg_save.wait_job = 0;
        console_owner = 0;
        gfx_window_close(jobno);  /* 回収まで済んだので窓も消す */
        gfx_set_focus(0);         /* フォーカスは前面へ戻る */
        if (cur_runner != 0) {
            if (cur_runner != jobno) {
                save_runner_preempt(frame);
            }
            restore_runner(frame, 0);
            return 1;
        }
        return 0;
    }
    j->state = JOB_DONE;
    j->status = status;
    if (console_owner == jobno) {
        console_owner = 0;
    }
    if (cur_runner == jobno) {
        int next = pick_next_runner();
        if (next == jobno) {
            /* 起こせる相手が本当にいない場合の保険
             * (通常は待つ前面か対象ジョブが必ず実行可能) */
            next = 0;
        }
        restore_runner(frame, next);
        return 1;
    }
    return 0;
}

/* 今走っているジョブを終わらせる (exit / フォルト共通) */
static void job_finish(struct arch_trap_frame *frame, uint64_t status)
{
    terminate_job(frame, cur_runner, status);
}

/* 全ジョブを終わらせる (根のプログラムの終了 / フォルト時)。
 * ジョブはシェルのセッションと運命を共にする */
static void jobs_kill_all(void)
{
    int i;
    for (i = 0; i < JOB_MAX; i++) {
        if (jobs[i].state != JOB_FREE) {
            int level = JOB_LEVEL_BASE + i;
            sig_level_cleanup(level, i + 1);
            gfx_fb_release_level(level);  /* 表示の持ち主なら返す */
            clear_fds(fd_tables[level]);
            vm_pages_release(level);
            env_record_clear(level);
            jobs[i].state = JOB_FREE;
            gfx_window_close(i + 1);  /* ジョブの窓も消す (段B) */
        }
    }
    fg_save.valid = 0;
    fg_save.blocked = 0;
    fg_save.wait_job = 0;
    fg_save.sleeping = 0;
    fg_save.sleep_until = 0;
    fg_save.getc_until = 0;
    fg_save.pipe_wait = -1;
    fg_save.lock_wait = -1;
    console_owner = 0;
    cur_runner = 0;
    console_raw = 0;
    console_raw_level = -1;
    gfx_set_focus(0);
    /* 走者の CPU と名前もセッションごとに戻す */
    for (i = 0; i <= EXEC_MAX_DEPTH; i++) {
        fg_cpu[i] = 0;
        fg_name[i][0] = '\0';
        fg_pid[i] = 0;
        fg_ppid[i] = 0;
    }
    for (i = 0; i < JOB_MAX; i++) {
        jobs[i].pid = 0;
        jobs[i].ppid = 0;
    }
    runner_charge_started = 0;
}

/* ファイルが開かれているか (実体の有無で見る)。
 * exec の「書き込み中は実行しない」と unlink の
 * 「開いているものは消せない」の点検に使う。
 * writable_only = 1 なら、書き・両用の OFD があるか、
 * 目録確定が要る (dirty) 実体の場合に 1 を返す
 * (書き手が閉じても読み手が残っていれば確定は
 * 先送りされるため、その間も実行は止める) */
static int file_is_open(const struct vfs_vnode *target,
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

/* job_run (20) と job_run_argv (27): プログラムをジョブ
 * として起動する。do_exec と同じ約束 (argv_form で a1 の
 * 形が変わり、a2 は envp) で、違うのは親を凍らせるのでは
 * なく、文脈を用意して RUNNING にするだけなこと。
 * 実際の開始は次の切り替えのタイミング */
static void do_job_run(struct arch_trap_frame *frame, int argv_form)
{
    char name[PATH_MAX];
    char abs[PATH_MAX];
    char argsbuf[EXEC_ARGS_MAX];
    const char *tokens[ARGV_ARRAY_MAX_COUNT];
    int argc = 0;
    struct vfs_vnode vn;
    int i, slot = -1;

    if (uaccess_copy_string(arch_tf_arg(frame, 0), name, sizeof(name)) != 0 ||
        resolve_path(name, abs) != 0) {
        arch_tf_set_ret(frame, (uint64_t)-1);
        return;
    }
    /* 引数 (a1) と環境 (a2) の検証は do_exec と同じ */
    if (prepare_launch_args(frame, argv_form, name, argsbuf,
                            tokens, &argc) != 0) {
        kputs("job: bad argv/env: ");
        kputs(name);
        kputc('\n');
        arch_tf_set_ret(frame, (uint64_t)-1);
        return;
    }
    if (vfs_lookup_abs(abs, &vn) != 0 || vn.type != VFS_TYPE_REG ||
        !(vn.mode & FS_MODE_X) || file_is_open(&vn, 1)) {
        arch_tf_set_ret(frame, (uint64_t)-1);
        return;
    }
    for (i = 0; i < JOB_MAX; i++) {
        if (jobs[i].state == JOB_FREE) {
            slot = i;
            break;
        }
    }
    if (slot < 0) {
        kputs("job: table full: ");
        kputs(name);
        kputc('\n');
        arch_tf_set_ret(frame, (uint64_t)-1);
        return;
    }
    {
        int level = JOB_LEVEL_BASE + slot;
        struct user_pages *up = vm_pages(level);
        struct job_slot *j = &jobs[slot];
        uint64_t entry, argv_va, envp_va, sp;

        vm_pages_release(level);  /* 前の残りがあれば返す */
        entry = elf_load_src(&vn, vnode_read_adapter, up);
        if (entry == 0 || vm_stack_prepare(up, 16384) != 0) {
            kputs("job: cannot load: ");
            kputs(name);
            kputc('\n');
            vm_pages_release(level);
            arch_tf_set_ret(frame, (uint64_t)-1);
            return;
        }
        sp = user_stack_setup_argv_env(up, argc, tokens,
                                       env_scratch_count,
                                       env_scratch_tokens,
                                       &argv_va, &envp_va);
        if (sp == 0) {
            vm_pages_release(level);
            arch_tf_set_ret(frame, (uint64_t)-1);
            return;
        }
        clear_fds(fd_tables[level]);  /* ジョブの表を初期化し、 */
        fd_inherit_std(fd_tables[level], fd_table);
        /* 標準 fd (0/1/2) は前面の今の段から引き継ぐ */
        arch_user_ctx_init_entry(&j->ctx, entry, sp, (uint64_t)argc,
                                 argv_va, envp_va);
        env_record_set(level, envp_va);  /* envp 所在の台帳 */
        j->status = 0;
        j->pid = pid_alloc();
        j->ppid = fg_pid[exec_depth];  /* 起動元は前面の最深の段 */
        copy_str(j->name, name, sizeof(j->name));
        copy_str(j->cwd, proc_cwd(), PATH_MAX);  /* cwd は引き継ぐ */
        j->cpu = 0;
        j->sleep_until = 0;
        j->pipe_wait = -1;
        j->pipe_wait_write = 0;
        j->lock_wait = -1;
        sig_inherit(level, cur_level());
        j->state = JOB_RUNNING;
        gfx_window_open(slot + 1, j->name);  /* ジョブの窓 (段B) */
        arch_tf_set_ret(frame, (uint64_t)(slot + 1));
    }
}

/* job_list (21) の 1 行を作る部品 (proc_list と同じ流儀)。
 * 形は "job N: pid=P <名前> running / done status=S" */
static int job_line(char *buf, int max, int n, int idx)
{
    const struct job_slot *j = &jobs[idx];

    n = buf_puts(buf, n, max, "job ");
    n = buf_put_dec(buf, n, max, (uint64_t)(idx + 1));
    n = buf_puts(buf, n, max, ": pid=");
    n = buf_put_dec(buf, n, max, (uint64_t)j->pid);
    n = buf_put_ch(buf, n, max, ' ');
    n = buf_puts(buf, n, max, j->name);
    n = buf_put_ch(buf, n, max, ' ');
    n = buf_puts(buf, n, max,
                 j->state == JOB_RUNNING ? "running"
                 : j->state == JOB_STOPPED ? "stopped"
                 : j->state == JOB_SLEEPING ? "sleeping"
                 : j->state == JOB_PIPE_WAIT ? "pipe"
                 : j->state == JOB_LOCK_WAIT ? "lock"
                                             : "done status=");
    if (j->state == JOB_DONE) {
        int64_t sv = (int64_t)j->status;
        if (sv < 0) {
            n = buf_put_ch(buf, n, max, '-');
            n = buf_put_dec(buf, n, max, (uint64_t)(-sv));
        } else {
            n = buf_put_dec(buf, n, max, (uint64_t)sv);
        }
    }
    n = buf_put_ch(buf, n, max, '\n');
    return n;
}

static void do_job_list(struct arch_trap_frame *frame)
{
    char kbuf[256];
    int n = 0;
    int i;
    for (i = 0; i < JOB_MAX; i++) {
        if (jobs[i].state != JOB_FREE) {
            n = job_line(kbuf, (int)sizeof(kbuf), n, i);
        }
    }
    if (uaccess_copy_to_user(arch_tf_arg(frame, 0),
                     (const unsigned char *)kbuf, (uint64_t)n) != 0) {
        arch_tf_set_ret(frame, (uint64_t)-1);
    } else {
        arch_tf_set_ret(frame, (uint64_t)n);
    }
}

/* job_wait (22): 対象が終わっていれば即座にステータスを
 * 返して回収する。実行中なら、そのジョブをコンソールの
 * 持ち主にして、前面は待ちに入る (戻り値 1 = frame に
 * 対象ジョブの文脈を入れて切り替え済み)。完了は
 * job_finish が待ち前面の保存済み frame へ書き込む */
static int do_job_wait(struct arch_trap_frame *frame)
{
    uint64_t num = arch_tf_arg(frame, 0);
    struct job_slot *j;

    if (num < 1 || num > JOB_MAX) {
        arch_tf_set_ret(frame, (uint64_t)-1);
        return 0;
    }
    j = &jobs[num - 1];
    if (j->state == JOB_FREE) {
        arch_tf_set_ret(frame, (uint64_t)-1);
        return 0;
    }
    if (j->state == JOB_DONE) {
        arch_tf_set_ret(frame, j->status);
        j->state = JOB_FREE;  /* 回収 */
        gfx_window_close((int)num);  /* 窓も消す (段B) */
        return 0;
    }
    console_owner = (int)num;
    if (j->state == JOB_STOPPED) {
        j->state = JOB_RUNNING;  /* 持ち主になるので再開 */
    }
    if (j->state == JOB_PIPE_WAIT) {
        /* 持ち主として再開し、パイプ syscall をやり直させる。
         * 条件がまだ整っていなければ、そちらで待ち直して
         * 相手の段へ番が回る */
        j->pipe_wait = -1;
        j->state = JOB_RUNNING;
    }
    if (j->state == JOB_LOCK_WAIT) {
        /* ロック待ちも同じくやり直させる (前面が job_wait で
         * 待つ形になったことで、死活検出の判定も変わる) */
        j->lock_wait = -1;
        j->state = JOB_RUNNING;
    }
    save_runner_syscall_retry(frame);  /* ecall の位置で退避 */
    fg_save.blocked = 1;
    fg_save.wait_job = (int)num;
    restore_runner(frame, (int)num);
    gfx_set_focus((int)num);  /* 持ち主の窓にフォーカス (段B) */
    return 1;
}

/* シグナルを送る (doc/signal-design.md)。対象は走者番号
 * (0 = 前面の最深の段、1〜JOB_MAX = ジョブ)。
 * 無視なら捨て、捕捉なら保留を立てて待ちを起こす。
 * 既定と SIGKILL は対象を終了させる。
 * 戻り値: 1 = frame に次の走者の文脈が入っている、
 * 0 = frame は呼び出し側のまま */
static int send_signal(struct arch_trap_frame *frame, int runner, int sig)
{
    int level = level_of_runner(runner);
    int idx = sig_index(sig);
    uint64_t status = (uint64_t)(-(100 + sig));

    if (sig != SIG_KILL && idx >= 0) {
        int disp = sig_disp[level][idx];
        if (disp == SIG_ACT_IGN) {
            return 0;
        }
        if (sig_mask[level] & (1 << idx)) {
            /* マスク中 (syscall 85): 届けず保留として
             * 覚えるだけ。ジョブも起こさない。解除
             * (sig_mask の UNBLOCK / SETMASK) の時点で
             * 動作に従って届ける。SIGKILL はここへ
             * 来ない (マスクできない) */
            sig_pending[level] |= (1 << idx);
            return 0;
        }
        if (disp == SIG_ACT_CATCH) {
            sig_pending[level] |= (1 << idx);
            if (runner != 0) {
                /* 待ちで止まっているジョブを起こし、
                 * EINTR (-4) で気づけるようにする */
                struct job_slot *j = &jobs[runner - 1];
                if (j->state == JOB_STOPPED ||
                    j->state == JOB_SLEEPING ||
                    j->state == JOB_PIPE_WAIT ||
                    j->state == JOB_LOCK_WAIT) {
                    j->pipe_wait = -1;
                    j->lock_wait = -1;
                    j->state = JOB_RUNNING;
                }
            }
            return 0;
        }
    }
    /* 既定動作 / SIGKILL: 終了させる */
    if (runner != 0) {
        return terminate_job(frame, runner, status);
    }
    if (exec_depth == 0) {
        /* 根のプログラム自体が対象 (シェルが根で捕捉を
         * 設定していない場合など)。セッションを終わらせる */
        sig_level_cleanup(0, 0);
        gfx_fb_release_level(0);
        jobs_kill_all();
        clear_fds(fd_table);
        arch_user_exit_jump();
        return 1;
    }
    if (cur_runner != 0) {
        /* 前面の子が凍結したままジョブが走っている間。
         * 今のジョブを退避し、前面へ戻してから親へ返す */
        save_runner_preempt(frame);
        restore_runner(frame, 0);
    }
    /* sleep / getc 待ちの途中で止めた子の待ち印を消す。
     * 残すと親 (Nish) が寝ている扱いになり、ラウンド
     * ロビンが前面へ戻らなくなる */
    fg_save.sleeping = 0;
    fg_save.sleep_until = 0;
    fg_save.getc_until = 0;
    fg_save.pipe_wait = -1;
    fg_save.lock_wait = -1;
    fg_getc_wait = 0;
    resume_parent(frame, status);
    return 1;
}

/* 入力を回収し、cooked モードで Ctrl-C が来ていたら
 * コンソールの持ち主へ SIGINT を送る。タイマ割り込みと
 * 待ちの合間で呼ぶ。通常文字はキューに残り、配送は
 * 遅れない。Ctrl-C の時点でキューにあった未読文字は
 * 破棄する。戻り値: 1 = frame に次の走者の文脈が
 * 入っている、0 = そのまま続けてよい */
static int signal_poll_input(struct arch_trap_frame *frame)
{
    int target, level;
    input_poll();
    if (console_raw || !input_queue_has(0x03)) {
        return 0;
    }
    target = console_owner;
    level = level_of_runner(target);
    input_queue_flush();
    if (sig_disp[level][0] == SIG_ACT_IGN) {
        return 0;  /* 無視: エコーも出さない */
    }
    console_putc('^');
    console_putc('C');
    console_putc('\n');
    saver_note_activity();
    return send_signal(frame, target, SIG_INT);
}

/* ジョブへシグナルを送る共通処理 (job_kill 23 と
 * kill 84 の両方から)。sig は解決済み (2 / 9 / 15)。
 * SIGKILL は、前面から送られた場合は従来どおり即座に
 * 強制終了して回収する。ジョブから送られた場合と
 * 自分自身が対象の場合は、job_wait で待つ前面への
 * 受け渡しと Done 通知を壊さないよう terminate_job
 * 経由で done として残す (ステータス -109)。
 * SIGINT / SIGTERM は対象の動作設定に従い、既定なら
 * 終了させて done として残す。終わっているジョブへの
 * SIGKILL は回収だけし、SIGINT / SIGTERM は -1。
 * 戻り値: 1 = frame に次の走者の文脈が入っている、
 * 0 = frame は呼び出し側のまま (a0 は設定済み) */
static int kill_job(struct arch_trap_frame *frame, int num, int sig)
{
    struct job_slot *j = &jobs[num - 1];
    int level;

    if (j->state == JOB_FREE) {
        arch_tf_set_ret(frame, (uint64_t)-1);
        return 0;
    }
    if (j->state == JOB_DONE) {
        if (sig != SIG_KILL) {
            arch_tf_set_ret(frame, (uint64_t)-1);
            return 0;
        }
        j->state = JOB_FREE;  /* 回収だけ */
        j->pid = 0;
        j->ppid = 0;
        sig_level_cleanup(JOB_LEVEL_BASE + (num - 1), num);
        gfx_fb_release_level(JOB_LEVEL_BASE + (num - 1));
        gfx_window_close(num);
        arch_tf_set_ret(frame, 0);
        return 0;
    }
    if (sig != SIG_KILL) {
        if (!send_signal(frame, num, sig)) {
            arch_tf_set_ret(frame, 0);
            return 0;
        }
        return 1;
    }
    if (cur_runner != 0) {
        /* ジョブからの SIGKILL (自分自身を含む) */
        return terminate_job(frame, num, (uint64_t)-109);
    }
    level = JOB_LEVEL_BASE + (num - 1);
    sig_level_cleanup(level, num);
    gfx_fb_release_level(level);  /* 表示の持ち主なら返す (WM 段2) */
    clear_fds(fd_tables[level]);
    vm_pages_release(level);
    j->state = JOB_FREE;
    j->pid = 0;
    j->ppid = 0;
    j->pipe_wait = -1;
    j->lock_wait = -1;
    j->sleep_until = 0;
    if (console_owner == num) {
        console_owner = 0;
    }
    gfx_window_close(num);
    gfx_set_focus(0);
    lkputs("job: killed ");
    lkputs(j->name);
    lkputc('\n');
    arch_tf_set_ret(frame, 0);
    return 0;
}

/* job_kill (23): ジョブ番号でシグナルを送る旧来の口。
 * a1 = シグナル番号で、0 は従来どおり SIGKILL。
 * PID で送る kill (84) が本命で、こちらは互換として
 * 残す (Nish の nikill %N と既存プログラム用)。
 * 呼べるのは前面プログラムだけ (dispatch 側で制限) */
static void do_job_kill(struct arch_trap_frame *frame)
{
    uint64_t num = arch_tf_arg(frame, 0);
    uint64_t sig = arch_tf_arg(frame, 1);

    if (sig == 0) {
        sig = SIG_KILL;
    }
    if (num < 1 || num > JOB_MAX ||
        (sig != SIG_INT && sig != SIG_KILL && sig != SIG_TERM)) {
        arch_tf_set_ret(frame, (uint64_t)-1);
        return;
    }
    kill_job(frame, (int)num, (int)sig);
}

/* kill (84): PID でシグナルを送る (doc/fork-design.md
 * 段0の先行分)。a0 = PID、a1 = シグナル番号
 * (0 = 存在確認、2 / 9 / 15)。対象はジョブと前面の
 * 最深の段。前面の祖先 (exec で凍結中の親、getty や
 * Nish) は、子が走っている間は対象にできない
 * (fork 段で親子が並行に走るようになってから)。
 * 存在確認 (a1 = 0) は祖先も含めて 0 を返す。
 * 自分自身への送信もできる (raise 相当)。
 * 戻り値: 1 = frame に次の走者の文脈が入っている、
 * 0 = frame は呼び出し側のまま (a0 は設定済み) */
static int do_kill_pid(struct arch_trap_frame *frame)
{
    int pid = (int)arch_tf_arg(frame, 0);
    int sig = (int)arch_tf_arg(frame, 1);
    int i, d;

    if (pid <= 0 ||
        (sig != 0 && sig != SIG_INT && sig != SIG_KILL &&
         sig != SIG_TERM)) {
        arch_tf_set_ret(frame, (uint64_t)-1);
        return 0;
    }
    for (i = 0; i < JOB_MAX; i++) {
        if (jobs[i].state != JOB_FREE && jobs[i].pid == pid) {
            if (sig == 0) {
                arch_tf_set_ret(frame, 0);
                return 0;
            }
            return kill_job(frame, i + 1, sig);
        }
    }
    for (d = 0; d <= exec_depth; d++) {
        if (fg_pid[d] == pid) {
            if (sig == 0) {
                arch_tf_set_ret(frame, 0);
                return 0;
            }
            if (d < exec_depth) {
                /* 凍結中の祖先は対象にできない */
                arch_tf_set_ret(frame, (uint64_t)-1);
                return 0;
            }
            if (!send_signal(frame, 0, sig)) {
                arch_tf_set_ret(frame, 0);
                return 0;
            }
            return 1;
        }
    }
    arch_tf_set_ret(frame, (uint64_t)-1);
    return 0;
}

/* --- オーディオ (デバイス、40〜42) ----------------------------------
 * 仕様は doc/syscalls.md (Ikesu 段2の確定仕様。Ikesu 側の
 * doc/audio-syscall.md が原案)。カーネルは「サンプルの流れを
 * デバイスへ渡す」ことだけを知り、形式は符号付き 16bit
 * リトルエンディアン、インターリーブ固定。同時に開ける
 * 流れは 1 本だけ。
 *
 * 実体はボードで違う (doc/audio-driver-design.md):
 *   - virt: 仮想オーディオデバイスが居れば (Wasm デモ)
 *     PCM FIFO へ送り、満杯ではホストの再生に合わせて
 *     待つ (doc/wasm-audio-design.md)。居なければ
 *     (本物の QEMU) ダミーで、待たずに全部受け付ける
 *   - K210: kernel/boards/k210/i2s.c の I2S ドライバが実デバイス
 *     へ送る (再生のペーシングで待つ)
 * どちらのボードでも、受けたバイト列の FNV-1a 64bit
 * ハッシュと総サンプル数をここで貯めておき、audio_close
 * のときにカーネルログへ 1 行残す。テストは Nish の
 * dmesg 経由でこの行を照合する (テスト専用 syscall は
 * 作らない)。rate の対応可否はボード側が決める: ダミーは
 * 検証せず任意の rate を受け、K210 のドライバは対応
 * できない組み合わせで -1 を返し、open 自体が失敗する。 */

#define FNV1A64_OFFSET 14695981039346656037ULL /* 0xcbf29ce484222325 */
#define FNV1A64_PRIME 1099511628211ULL         /* 0x100000001b3 */

static int audio_open_flag;      /* 1 = 開いている */
static int audio_host_flag;      /* 1 = 仮想オーディオへ送る
                                  * ストリーム (virt + デモ) */
static int audio_owner_level = -1;  /* 開いた段 (終了時の
                                     * 強制後始末用。-1 = なし) */
static uint64_t audio_rate;      /* audio_open の a0 の保持 */

/* audio.h の口: 再生中かどうかを共通コードへ返す */
int audio_is_open(void)
{
    return audio_open_flag;
}
static uint64_t audio_channels;  /* 1 または 2 */
static uint64_t audio_fnv;       /* 受けたバイト列の FNV-1a 64bit */
static uint64_t audio_samples;   /* 受け付けた総サンプル数 */
static int audio_vol_shift = 1;  /* 音量シフト (syscall 50、既定は半分) */
#define AUDIO_VOL_MUTE 5  /* シフト値 5 = ミュート (全サンプル 0、
                           * 2026-11-26 追加。音を出さない実機
                           * 計測用: 経路と帳簿は通常どおり動く) */

#if BOARD_FEATURE_AUDIO
/* --- リングバッファと供給 (追補3 + DMA 化) --------------------------
 * I2S の FIFO は 8 フレーム (約 0.18ms) しかなく、書き手が
 * 少しでも手を止めると枯れる。そこで audio_write はまず
 * カーネルのリングへ写すだけにして即座に戻り、FIFO への
 * 供給は汲み手が担う。
 *
 * リングの中身は DMA の語列 (1 ワード = 1 チャンネル
 * サンプル、下位 16 ビットにサンプル)。1 フレーム =
 * 2 ワード = 8 バイトで、モノラルは投入側で左右へ複製
 * してから入れる。divide_16 の詰め形 (1 ワードに左右)
 * は使わず、SDK の 32 ビット経路と同じ形に揃えた。
 *
 * 汲み手は 2 形態 (ストリームごとに open で選ぶ):
 *   - DMA 供給 (通常、doc/audio-dma-design.md): DMAC が
 *     リングを直接読む。管理 (ブロックの完了確認と次の
 *     装填) は、段1 案B (2026-12-04) からは hart1 の
 *     供給係が一手に担う (hart0 の syscall 状態と独立に
 *     回るので、長い SIE 落ち syscall を跨いでも装填が
 *     遅れない)。hart1 が使えない場合は従来どおり hart0
 *     がタイマ割り込み (100µs) と syscall 文脈 (write の
 *     待ち・close の drain) から回す。CPU がサンプルを
 *     運ばないので、補充の窓による周期クリックが消えた
 *     (2026-11-21 実測)
 *   - 割り込みフィーダ (落としどころ): タイマ割り込みが
 *     100µs ごとに try_push で汲む。AUDIO_DMA_OFF の
 *     ビルドや DMA が使えない場合用
 *
 * 索引は head (食べ手だけが書く) と tail (作り手だけが
 * 書く) の 2 本で、入っている量は差分で出す (共有の
 * count は持たない)。満杯と空の混同を避けるため、使える
 * のは全容量 - 8 バイトまで。
 * DMAC はキャッシュを見ないので、DMA 形態の公開は
 * 「データを書く → 追い出す → tail を進める」。管理は
 * tail が進んだ分しか装填しないので、装填時点でデータ
 * は必ずメモリにある */
#define AUDIO_RING_BYTES 65536u  /* 2 の冪。8192 フレーム = 約 186ms 分 */
#define AUDIO_RING_MASK  (AUDIO_RING_BYTES - 1)
#define AUDIO_FEED_TICKS (arch_time_freq() / 10000)  /* フィード間隔 100µs */

static unsigned char audio_ring[AUDIO_RING_BYTES]
    __attribute__((aligned(8)));
static volatile uint64_t audio_ring_head;  /* 食べ手の読み位置 */
static volatile uint64_t audio_ring_tail;  /* 作り手の書き位置 */
static volatile uint64_t audio_underruns;  /* 無音を流したフレーム数 */
static int audio_stream_live;      /* 1 フレームでも流れたら 1 */

static int audio_dma_active;  /* このストリームは DMA が汲む */

/* hart1 供給係 (段1 案B) との受け渡し。実体と作法は
 * audio_dma_step の後の節に書いた。request は hart0 が
 * 書き hart1 が読み、acked はその逆。gen と hart1 フラグ
 * は hart0 だけが触る */
static volatile uint64_t audio_feed_request; /* 0 = 停止要求 */
static volatile uint64_t audio_feed_acked;   /* 0 = 停止済み */
static uint64_t audio_feed_gen;              /* open のたびに増やす */
static int audio_feed_hart1;  /* このストリームは hart1 が供給 */

/* DMA 管理の状態。dma_head は DMA が読み終えた位置で、
 * ブロック完了のたびに audio_ring_head へ写す (head =
 * 消費済みの印。作り手の満杯判定は head で見る)。
 * ブロックは最大 1024 フレーム (約 23ms) で、リングの
 * 折り返しは跨がない */
#define AUDIO_DMA_BLOCK_FRAMES 1024
/* 無音ブロックは短くする。長くすると、その間に届いた
 * 実データがブロックの終わりまで待たされ、作り手と
 * 食べ手の位相がずれて空転が自己持続する (2026-11-21
 * の nami 実測: 1024 フレームの無音を 206 回 = 約 4.8 秒
 * 分挟んだ)。64 フレーム (約 1.5ms) なら待ちは聞こえず、
 * 位相もすぐ戻る */
#define AUDIO_SILENCE_FRAMES 64
static uint32_t audio_silence_block[AUDIO_DMA_BLOCK_FRAMES];
static uint64_t dma_head;
static int dma_block_active;   /* 張っているブロックがある */
static int dma_block_silence;  /* 張っているのは無音ブロック */
static uint64_t dma_block_frames;
static int dma_started;        /* 実データを 1 回でも流した */
static int audio_dma_closing;  /* close の drain 中 */

/* 装填遅れ (late) の計装 (doc/realtime-audio-design.md
 * 段0、doc/audio-dma-design.md 追補)。張ったブロックが
 * 再生を終えるはずの時刻 (dma_block_due) に対して、
 * 完了の観測がどれだけ遅れたかを数える。観測は
 * audio_dma_step が担うが、syscall の実行中 (SIE 落ち)
 * は誰も step を回さないので、長い syscall を跨いだ
 * ブロックは観測が遅れ、その間に I2S FIFO が枯れて
 * 音が途切れても under には乗らない。その見えない
 * 途切れを数字にするための計装で、再生の挙動は変えない。
 * 遅れが FIFO の残量 (約 8 フレーム ≒ 180µs) 以内なら
 * DAC は飢えないので、それを超えた分だけを数える:
 *   late     = 閾値を超えて遅れたブロックの数
 *   late_us  = 超過分の合計 (µs)。DAC が飢えた時間の見積り
 *   late_max = 1 ブロックの最大の遅れ (µs、閾値引き前) */
#define AUDIO_LATE_FIFO_US 180
static uint64_t dma_block_due;     /* 張ったブロックの完了予定 (board_audio_now) */
static uint64_t audio_late_count;  /* 閾値を超えて遅れたブロック数 */
static uint64_t audio_late_us;     /* 超過分の合計 (µs) */
static uint64_t audio_late_max_us; /* 最大の遅れ (µs) */

/* 出力側の帳簿 (段0.5、2026-11-26)。under と late は
 * 「数えられる途切れ」しか見ておらず、リングが空の
 * 時間に DAC が何を出したか (ブロックとして流れた分
 * 以外) はどのカウンタにも乗らなかった (synth 実機
 * 計測: 供給 30 秒分 + under=0 で壁 133 秒)。分けて
 * 数える:
 *   out          = 完了したブロック (実データ + 無音)
 *                  のフレーム総数。ブロックとして実際に
 *                  クロックアウトされた分の下限
 *   span_ms      = 最初の装填から close までの壁時間。
 *                  I2S のクロックは open 中流れ続ける
 *                  ので、span_ms × 実効レートが「保持や
 *                  無音も含めクロックアウトされた総
 *                  フレーム数」の見積りになる。曲の
 *                  伸び = その総時間 − 楽譜の曲長
 *   step_gap_max = audio_dma_step の最大呼び出し間隔
 *                  (µs)。観測がどれだけ止まっていたか
 *                  (late の量子化の裏取り) */
static uint64_t audio_out_frames;    /* 完了ブロックのフレーム総数 */
static uint64_t audio_first_arm;     /* 最初の装填の r_time (0 = まだ) */
static uint64_t audio_step_last;     /* 前回の step の r_time (0 = まだ) */
static uint64_t audio_step_gap_max_us; /* step 間隔の最大 (µs) */

/* ブロックを張る時に完了予定を立てる。所要時間は
 * ボードの実効レート (K210 では 44010Hz) で計算する。
 * 要求レート (44100) で計算すると 1 ブロックあたり
 * 約 46µs の系統誤差が late に混ざるので、必ず実効
 * レートを使う (不明な時だけ要求レートで代用) */
static void dma_arm_set_due(uint64_t frames)
{
    uint64_t rate = board_audio_actual_rate();
    if (rate == 0) {
        rate = audio_rate;
    }
    if (rate == 0) {
        dma_block_due = 0;
        return;
    }
    /* マネージャの時計は board_audio_now (hart1 の S からも
     * 読める口。csrr time は使わない、audio.h 参照) */
    dma_block_due = board_audio_now() + frames * arch_time_freq() / rate;
}

/* ブロックの完了を観測した時に遅れを帳簿へ入れる */
static void dma_note_late(void)
{
    uint64_t now = board_audio_now();
    uint64_t late_us;
    if (dma_block_due == 0 || now <= dma_block_due) {
        return;
    }
    late_us = (now - dma_block_due) * 1000000 / arch_time_freq();
    if (late_us <= AUDIO_LATE_FIFO_US) {
        return;
    }
    audio_late_count++;
    audio_late_us += late_us - AUDIO_LATE_FIFO_US;
    if (late_us > audio_late_max_us) {
        audio_late_max_us = late_us;
    }
}

/* リングに入っているバイト数 (索引の差分) */
static uint64_t ring_used(void)
{
    return (audio_ring_tail - audio_ring_head) & AUDIO_RING_MASK;
}

/* 次にタイマを張る時刻: 本来の 100ms 刻みとフィード刻みの
 * 早い方。フィード刻みは DMA 管理と割り込みフィーダの
 * 両方が要る */
static uint64_t timer_arm_value(void)
{
    uint64_t feed = arch_time_raw() + AUDIO_FEED_TICKS;
    /* hart1 供給係の担当中は、供給のための 100µs 刻みは
     * 要らない (hart0 は本刻みだけでよい) */
    if (audio_open_flag && !audio_feed_hart1 && feed < next_deadline) {
        return feed;
    }
    return next_deadline;
}

/* リングの先頭 1 フレームを読む (位置は進めない)。
 * リングは語列 (1 ワード = 1 チャンネルサンプル) なので
 * 1 フレーム = 8 バイト。サンプルは各ワードの下位
 * 16 ビット。1 フレーム分に足りなければ 0 */
static int ring_peek_frame(uint16_t *l, uint16_t *r)
{
    uint64_t h = audio_ring_head;
    if (ring_used() < 8) {
        return 0;
    }
    *l = (uint16_t)audio_ring[h];
    *l |= (uint16_t)((uint16_t)audio_ring[(h + 1) &
                                          AUDIO_RING_MASK] << 8);
    *r = (uint16_t)audio_ring[(h + 4) & AUDIO_RING_MASK];
    *r |= (uint16_t)((uint16_t)audio_ring[(h + 5) &
                                          AUDIO_RING_MASK] << 8);
    return 1;
}

/* 先頭 1 フレームを捨てる (流し終えた分) */
static void ring_drop_frame(void)
{
    audio_ring_head = (audio_ring_head + 8) & AUDIO_RING_MASK;
}

/* リングから 1 フレームを取り出す */
static int ring_pop_frame(uint16_t *l, uint16_t *r)
{
    if (!ring_peek_frame(l, r)) {
        return 0;
    }
    ring_drop_frame();
    return 1;
}

/* DMA 管理: 完了したブロックの後始末と、次のブロックの
 * 装填。実行の担い手は 1 本に保つ: hart1 供給係の担当中
 * は hart1 (audio_hart1_feed_poll) だけ、それ以外は
 * hart0 のタイマ割り込み (audio_feed) と syscall 文脈
 * (write の待ち、close の drain)。切り替えは open /
 * close の静止点でだけ行うので、二重に回ることはない */
static void audio_dma_step(void)
{
    /* step 間隔の帳簿 (段0.5): 観測の担い手がどれだけ
     * 止まっていたかを測る。ブロックが飛んでいる /
     * リングにデータがある時に限る (何も無い間の間隔は
     * 遅れにならない) */
    {
        uint64_t now = board_audio_now();
        if (audio_step_last != 0 &&
            (dma_block_active || ring_used() >= 8)) {
            uint64_t gap_us =
                (now - audio_step_last) * 1000000 / arch_time_freq();
            if (gap_us > audio_step_gap_max_us) {
                audio_step_gap_max_us = gap_us;
            }
        }
        audio_step_last = now;
    }
    if (dma_block_active) {
        if (!board_audio_dma_done()) {
            return;
        }
        dma_note_late();
        audio_out_frames += dma_block_frames;
        if (dma_block_silence) {
            audio_underruns += dma_block_frames;
        } else {
            dma_head = (dma_head + dma_block_frames * 8) &
                       AUDIO_RING_MASK;
            audio_ring_head = dma_head;
            board_audio_dma_note_frames(dma_block_frames);
            audio_stream_live = 1;
        }
        dma_block_active = 0;
    }
    if (ring_used() >= 8) {
        uint64_t frames = ring_used() / 8;
        uint64_t contig = (AUDIO_RING_BYTES - dma_head) / 8;
        /* 最初の装填だけは 1 ブロック分たまるまで待つ
         * (作り手に先行量を持たせる)。close の drain
         * では端数でも流す */
        if (!dma_started && !audio_dma_closing &&
            frames < AUDIO_DMA_BLOCK_FRAMES) {
            return;
        }
        if (frames > contig) {
            frames = contig;
        }
        if (frames > AUDIO_DMA_BLOCK_FRAMES) {
            frames = AUDIO_DMA_BLOCK_FRAMES;
        }
        board_audio_dma_arm(
            (const uint32_t *)(audio_ring + dma_head), frames * 2);
        dma_block_active = 1;
        dma_block_silence = 0;
        dma_block_frames = frames;
        dma_arm_set_due(frames);
        if (audio_first_arm == 0) {
            audio_first_arm = board_audio_now();
        }
        dma_started = 1;
    } else if (dma_started && !audio_dma_closing) {
        /* 実データが流れ始めた後の空転は無音でつなぐ
         * (DAC を飢えさせない)。無音の分は完了時に
         * アンダーランとして数える */
        board_audio_dma_arm(audio_silence_block,
                            AUDIO_SILENCE_FRAMES * 2);
        dma_block_active = 1;
        dma_block_silence = 1;
        dma_block_frames = AUDIO_SILENCE_FRAMES;
        dma_arm_set_due(AUDIO_SILENCE_FRAMES);
    }
}

/* --- hart1 供給係 (段1 案B、doc/realtime-audio-design.md) --------
 * DMA 形態では、open から close までの間、audio_dma_step
 * の実行を hart1 が一手に担う。hart0 は syscall の実行中
 * (SIE 落ち) に長い時間止まることがあり、その間にブロッ
 * ク境界を跨ぐと次の装填が遅れて DAC が飢える (段0 の
 * late 計装で実測)。hart1 は割り込みも syscall も受けな
 * いので、hart0 の状態と独立に装填が回る。
 *
 * 協調は 2 本の共有フラグ (世代カウンタ) で行う:
 *   audio_feed_request: hart0 → hart1。0 = 停止要求、
 *     それ以外 = 担当してほしい世代 (open のたびに増える)
 *   audio_feed_acked: hart1 → hart0。担当中の世代。
 *     0 = 停止済み
 * 世代で受けるのは、close の停止待ちが間に合わなかった
 * 場合でも、次の open の要求を古い担当と取り違えない
 * ため。
 *
 * キャッシュの作法 (K210 はハート間非コヒーレント):
 *   - hart0 は管理状態を初期化して追い出してから、
 *     request を書いて追い出す (hart1 が request を見た
 *     時点で管理状態はメモリにある)
 *   - hart1 は毎周の頭で追い出してから request と管理
 *     状態を読む (自分の書き戻しと相手の読み直しを兼ねる。
 *     smp.c の hart1_main が担う)
 *   - 停止時: hart1 は最後の step の後に追い出してから
 *     acked = 0 を書き、次の周の追い出しでメモリへ出る。
 *     hart0 は acked == 0 を見てから追い出して、管理状態
 *     と帳簿 (late 等、ボード側の stat_frames) を読み直す
 *
 * 有効化は open の時に限る: DMA 形態 (ボード側の判定
 * board_audio_dma_active()) かつ hart1 が生きていて事故
 * 印が無いこと。満たさなければ従来どおり hart0 が駆動
 * する (フォールバック)。virt は BOARD_FEATURE_AUDIO=0
 * で供給自体が無く、この分担は起きない。フラグ変数の
 * 定義は管理状態の並び (audio_dma_active の直後) にある */

/* hart1 側の入口 (smp.c の hart1_main から毎周呼ばれる)。
 * 担当中なら 1 回分の判断と step を行い 1 を返す。担当
 * でない/停止に応じた周は 0 を返す。キャッシュの追い
 * 出しは呼び手 (hart1_main) が周の頭で担う (この関数が
 * 書いた分は次の周の頭でメモリへ出る) ので、ここでは
 * しない */
int audio_hart1_feed_poll(void)
{
    uint64_t req = audio_feed_request;
    if (req == 0) {
        if (audio_feed_acked != 0) {
            audio_feed_acked = 0;  /* 停止済みを返す */
        }
        return 0;
    }
    if (audio_feed_acked != req) {
        audio_feed_acked = req;    /* この世代の担当開始 */
    }
    audio_dma_step();
    return 1;
}

/* hart0 側: 供給係の停止を確認する (close の drain の前)。
 * request = 0 を publish し、hart1 が acked = 0 を返す
 * のを待つ。hart1 が事故で駐車している場合は待ちようが
 * ないので即座に進む (管理状態は最後に publish された
 * 分が正)。上限 (100ms) を超えたら見切って進む (close
 * は必ず完了させる)。戻る時点で hart1 の最終更新は
 * メモリに出ていて、自分のキャッシュは捨ててある */
static void audio_feed_stop_hart1(void)
{
    uint64_t t0 = arch_time_raw();
    audio_feed_request = 0;
    smp_evict_cache();
    while (audio_feed_acked != 0 && smp_hart1_fault == 0) {
        if (arch_time_raw() - t0 > (uint64_t)arch_time_freq() / 10) {
            kputs("audio: hart1 feeder stop timeout\n");
            break;
        }
        sched_poll();
        smp_evict_cache();
    }
    smp_evict_cache();  /* 帳簿の最終値を読み直せるように */
    audio_feed_hart1 = 0;
}

/* フィーダ (タイマ割り込み文脈): FIFO に空きがある間、
 * リングから流す。リングが空で、既に流れ始めているなら
 * 無音を 1 フレームだけ流して DAC を飢えさせず、
 * アンダーランとして数える。DMA 形態では管理だけ回す */
static void audio_feed(void)
{
    int i;
    if (audio_dma_active) {
        /* hart1 供給係の担当中は hart0 は step しない
         * (管理状態の書き手は 1 本に保つ) */
        if (!audio_feed_hart1) {
            audio_dma_step();
        }
        return;
    }
    for (i = 0; i < 32; i++) {
        uint16_t l, r;
        if (ring_peek_frame(&l, &r)) {
            if (!board_audio_try_push(l, r)) {
                break;  /* FIFO は満ちている (フレームは残す) */
            }
            ring_drop_frame();
            audio_stream_live = 1;
        } else {
            if (audio_stream_live &&
                board_audio_try_push(0, 0)) {
                audio_underruns++;
            }
            break;
        }
    }
}

/* ポンプ (syscall 文脈): リングから最大 32 フレームを、
 * FIFO の空きを待ちながら流す。待ちでは sched_poll() で
 * カーネルタスクへ番を渡す (従来の i2s_push_frame と
 * 同じ作法)。戻り値は流したフレーム数 */
static int ring_pump_some(void)
{
    int done = 0;
    while (done < 32) {
        uint16_t l, r;
        uint32_t spin = 0;
        if (!ring_pop_frame(&l, &r)) {
            break;
        }
        while (!board_audio_try_push(l, r)) {
            if ((++spin & 0x3FF) == 0) {
                sched_poll();
            }
        }
        audio_stream_live = 1;
        done++;
    }
    return done;
}

/* 塊をリングへ入れる。満杯なら自分で汲み出して空きを
 * 作る (syscall 文脈ではフィーダが走らないので、待つ
 * だけでは空かない)。割り込みフィーダ形態専用 */
static void ring_enqueue(const unsigned char *buf, uint64_t n)
{
    uint64_t i;
    for (i = 0; i < n; i++) {
        while (ring_used() >= AUDIO_RING_BYTES - 8) {
            if (ring_pump_some() == 0) {
                sched_poll();
            }
        }
        audio_ring[audio_ring_tail] = buf[i];
        audio_ring_tail = (audio_ring_tail + 1) & AUDIO_RING_MASK;
    }
}

/* 塊をリングへ入れる (DMA 形態)。汲むのは DMAC なので、
 * 満杯なら head (DMA の消費位置) が進むのを待つ。待ちの
 * 間は管理を自分で回す (syscall 文脈ではタイマ側の管理
 * が走らない)。
 * 共有の tail はここでは進めない: データだけをローカル
 * な書き位置 (audio_tail_local) で書き進め、公開は
 * 呼び手 (SYS_AUDIO_WRITE) が「追い出す → tail を
 * 進める」の順で行う。こうすると、管理が新しい tail を
 * 見た時点でデータは必ずメモリにある (DMAC は
 * キャッシュを見ない) */
static uint64_t audio_tail_local;

static void ring_enqueue_dma(const unsigned char *buf, uint64_t n)
{
    uint64_t i;
    for (i = 0; i < n; i++) {
        while (((audio_tail_local - audio_ring_head) &
                AUDIO_RING_MASK) >= AUDIO_RING_BYTES - 8) {
            if (audio_feed_hart1) {
                /* 供給は hart1 の担当。ここでは head の
                 * 進みを待つだけ (step はしない)。head は
                 * hart1 が書くので、自分のキャッシュを
                 * 追い出して読み直す。hart1 が事故で駐車
                 * していたら、二度と step されないので
                 * 供給を hart0 へ取り戻す (駐車した hart1
                 * と競合することはない) */
                if (smp_hart1_fault != 0) {
                    audio_feed_hart1 = 0;
                    audio_feed_request = 0;
                    smp_evict_cache();
                    audio_dma_step();
                } else {
                    sched_poll();
                    smp_evict_cache();
                }
            } else {
                audio_dma_step();
                sched_poll();
            }
        }
        audio_ring[audio_tail_local] = buf[i];
        audio_tail_local = (audio_tail_local + 1) & AUDIO_RING_MASK;
    }
}

/* 音量の下げ幅 (ビットシフト)。基板2 のアンプは素の
 * 振幅だと大きすぎるので、投入側で一律に落とす
 * (2026-11-21、ユーザーの希望)。1 = 半分 (約 -6dB)。
 * 2026-11-23 からは syscall 50 (audio_set_volume) で
 * 実行時に変えられる (表口は vol)。既定は 1。
 * FNV の帳簿はユーザーの元のバイト列で数える (write
 * 側) ので、検証値には影響しない。
 * 変数そのものは上の状態変数の並び (BOARD_FEATURE_AUDIO
 * の外) に置く: virt (ダミー) でも syscall 50 は受ける */

/* ユーザーの塊 (サンプル列) をリングの形 (語列) に
 * して入れる。1 サンプル = 1 ワード (下位 16 ビット)、
 * モノラルは左右へ複製し、音量シフトを全サンプルに
 * かける。塊のバイト数は常に偶数 (write の区切りが
 * 偶数) */
static void ring_enqueue_packed(const unsigned char *buf, uint64_t chunk)
{
    unsigned char pbuf[1024];
    uint64_t j;
    int mute = (audio_vol_shift == AUDIO_VOL_MUTE);
    if (audio_channels == 1) {
        for (j = 0; j < chunk; j += 2) {
            int16_t s = (int16_t)((uint16_t)buf[j] |
                                  ((uint16_t)buf[j + 1] << 8));
            s = mute ? 0 : (int16_t)(s >> audio_vol_shift);
            pbuf[j * 4] = (unsigned char)(s & 0xFF);
            pbuf[j * 4 + 1] = (unsigned char)((s >> 8) & 0xFF);
            pbuf[j * 4 + 2] = 0;
            pbuf[j * 4 + 3] = 0;
            pbuf[j * 4 + 4] = pbuf[j * 4];
            pbuf[j * 4 + 5] = pbuf[j * 4 + 1];
            pbuf[j * 4 + 6] = 0;
            pbuf[j * 4 + 7] = 0;
        }
        if (audio_dma_active) {
            ring_enqueue_dma(pbuf, chunk * 4);
        } else {
            ring_enqueue(pbuf, chunk * 4);
        }
    } else {
        for (j = 0; j < chunk; j += 2) {
            int16_t s = (int16_t)((uint16_t)buf[j] |
                                  ((uint16_t)buf[j + 1] << 8));
            s = mute ? 0 : (int16_t)(s >> audio_vol_shift);
            pbuf[j * 2] = (unsigned char)(s & 0xFF);
            pbuf[j * 2 + 1] = (unsigned char)((s >> 8) & 0xFF);
            pbuf[j * 2 + 2] = 0;
            pbuf[j * 2 + 3] = 0;
        }
        if (audio_dma_active) {
            ring_enqueue_dma(pbuf, chunk * 2);
        } else {
            ring_enqueue(pbuf, chunk * 2);
        }
    }
}

#endif /* BOARD_FEATURE_AUDIO */

/* 音声時計 (syscall 53、doc/realtime-audio-design.md 段3)
 * の材料。書いたフレーム数と、実際に再生された
 * フレーム数。アプリの描画ループが音の進みに同期する
 * ための口で、xmas が「画面が音より先に終わる」問題
 * (2026-12-25) の手当てに使う: ホスト側の再生キューに
 * 数秒分溜まるため、書き終わりと鳴り終わりがずれる。
 *   - 仮想オーディオ (Wasm デモ): ホストが書き戻す
 *     再生済みフレーム数 (host_audio_played)
 *   - K210: リングの残りを引いた分 (DMA で装填中の
 *     ブロック分だけ実際より先行する近似)
 *   - ダミー (QEMU): 音の出口が無いので即座に全部
 *     再生されたものとする (残り 0) */
static uint64_t audio_written_frames(void)
{
    if (audio_channels == 0) {
        return 0;
    }
    return audio_samples / audio_channels;
}

static uint64_t audio_played_frames(void)
{
    uint64_t written = audio_written_frames();
    uint64_t played;
    if (audio_host_flag) {
        played = host_audio_played();
    } else {
#if BOARD_FEATURE_AUDIO
        uint64_t queued = ring_used() / 8; /* 1 フレーム 8 バイト */
        played = (written > queued) ? written - queued : 0;
#else
        played = written;
#endif
    }
    return (played > written) ? written : played;
}

#if !BOARD_FEATURE_AUDIO
/* 音の実体の無いボード (virt) では供給係の仕事は無い。
 * hart1 はハートビートだけを回す */
int audio_hart1_feed_poll(void)
{
    return 0;
}
#endif

/* 待ちのポーリングで回す周期仕事と、その優先の並び
 * (doc/realtime-design.md 原則1・原則5)。trap 文脈では
 * タイマ割り込みが入らないので、sleep や getc の待ちの
 * 間はこの口が周期仕事の担い手になる。
 * 何を先に回すかは「目の前の目的」のプロファイルで
 * 決める。プロファイルは優先順の仕事番号の列で、
 * 差し替えられる形にしてある (今は装填だけの既定
 * プロファイルのみ。MIDI 受信 (段4) など、将来の
 * 周期仕事は同じ列に乗る)。呼び出しは sched_poll()
 * の前に置く (音の経路が先、画面などの更新は後)。
 * virt (ダミー) では装填の実体がないので何もしない */
#define POLL_WORK_AUDIO 0  /* オーディオ装填 */
#define POLL_WORK_COUNT 1

static const int poll_profile_default[POLL_WORK_COUNT] = {
    POLL_WORK_AUDIO,
};
static const int *poll_profile = poll_profile_default;
static int poll_profile_len = POLL_WORK_COUNT;

static void trap_poll_priority(void)
{
    int i;
    for (i = 0; i < poll_profile_len; i++) {
        switch (poll_profile[i]) {
        case POLL_WORK_AUDIO:
#if BOARD_FEATURE_AUDIO
            /* hart1 供給係の担当中は hart0 は step しない */
            if (audio_open_flag && !audio_feed_hart1) {
                audio_dma_step();
            }
#endif
            break;
        default:
            break;
        }
    }
}

/* 16 進 16 桁 (小文字、ゼロ埋め、0x なし) をログへ出す。
 * kput_hex は 0x 接頭辞が付くので fnv の表示には使えない */
static void kput_hex16(uint64_t x)
{
    int i;
    for (i = 60; i >= 0; i -= 4) {
        int d = (int)((x >> i) & 0xF);
        kputc((char)(d < 10 ? '0' + d : 'a' + (d - 10)));
    }
}

/* オーディオの強制後始末 (doc/signal-design.md 段1)。
 * 所有者 (audio_open した段) が閉じずに終わったら、
 * リングの残りを捨てて即座に止める。通常の
 * audio_close の流し切りとは分け、要約行に
 * interrupted と残す。次の audio_open が使用中で
 * 失敗し続ける穴を塞ぐためのもの */
static void audio_force_close_level(int level)
{
    if (!audio_open_flag || audio_owner_level != level) {
        return;
    }
#if BOARD_FEATURE_AUDIO
    if (audio_dma_active) {
        if (audio_feed_hart1) {
            audio_feed_stop_hart1();
        }
        board_audio_dma_stop();
        dma_block_active = 0;
        audio_dma_active = 0;
    }
    audio_ring_head = audio_ring_tail;
    audio_tail_local = audio_ring_tail;
    audio_stream_live = 0;
#endif
    audio_open_flag = 0;
    audio_owner_level = -1;
#if BOARD_FEATURE_AUDIO
    board_audio_close();
#endif
    if (audio_host_flag) {
        /* 強制終了ではホスト側に積まれた再生分も捨てる
         * (Ctrl-C で音も止める)。通常 close の
         * 流し切りとは分ける */
        host_audio_flush();
        audio_host_flag = 0;
    }
    kputs("audio: close interrupted rate=");
    kput_dec(audio_rate);
    kputs(" channels=");
    kput_dec(audio_channels);
    kputs(" samples=");
    kput_dec(audio_samples);
    kputs(" fnv=");
    kput_hex16(audio_fnv);
    kputc('\n');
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
static int iov_validate(struct arch_trap_frame *frame, uint64_t *total_out)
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
struct iov_iter {
    uint64_t iov_va;
    int cnt;
    int idx;        /* 今のバッファの番号 */
    uint64_t off;   /* 今のバッファの中の位置 */
    uint64_t base;  /* 今のバッファのアドレス (読み込み済み) */
    uint64_t len;   /* 今のバッファの長さ (同上) */
    int loaded;     /* base / len が有効か */
};

static void iov_iter_init(struct iov_iter *it, struct arch_trap_frame *frame)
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
static int iov_scatter(struct iov_iter *it,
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
static int iov_gather(struct iov_iter *it,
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

static int pipe_wait_block(struct arch_trap_frame *frame, int idx, int is_write)
{
    int next;
    charge_runner();  /* 待ちに入る前に走っていた分を精算 */
    if (cur_runner == 0) {
        fg_save.pipe_wait = idx;
        fg_save.pipe_wait_write = is_write;
    } else {
        struct job_slot *j = &jobs[cur_runner - 1];
        j->pipe_wait = idx;
        j->pipe_wait_write = is_write;
        j->state = JOB_PIPE_WAIT;
    }
    next = pick_next_runner();
    if (next == cur_runner) {
        /* 起こせる相手が居ない: 待ち印を戻して呼び出し側の
         * ポーリングへ落とす */
        if (cur_runner == 0) {
            fg_save.pipe_wait = -1;
        } else {
            struct job_slot *j = &jobs[cur_runner - 1];
            j->pipe_wait = -1;
            j->state = JOB_RUNNING;
        }
        return 0;
    }
    save_runner_syscall_retry(frame);  /* ecall の位置で退避 */
    restore_runner(frame, next);
    return 1;
}

/* パイプから読む。is_getc = 1 は getc (1 バイト、EOF は -1)、
 * 0 は read (a1 = バッファ、a2 = 最大バイト数、EOF は 0)。
 * 戻り値: 1 = 走者を切り替えた、0 = 完了 (a0 に結果) */
static int do_pipe_read(struct arch_trap_frame *frame, struct fd_entry *e,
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
        if (pipe_wait_block(frame, e->ofd->pipe, 0)) {
            return 1;
        }
        if (signal_poll_input(frame)) {
            return 1;
        }
        if (sig_take_pending_cur()) {
            arch_tf_set_ret(frame, (uint64_t)SIG_EINTR);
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
static int do_pipe_write(struct arch_trap_frame *frame, struct fd_entry *e,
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
        if (pipe_wait_block(frame, e->ofd->pipe, 1)) {
            return 1;
        }
        if (signal_poll_input(frame)) {
            return 1;
        }
        if (sig_take_pending_cur()) {
            arch_tf_set_ret(frame, is_putc ? 0 : (uint64_t)SIG_EINTR);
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
        if (pipe_wait_block(frame, e->ofd->pipe, 0)) {
            return 1;
        }
        if (signal_poll_input(frame)) {
            return 1;
        }
        if (sig_take_pending_cur()) {
            arch_tf_set_ret(frame, (uint64_t)SIG_EINTR);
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
        if (pipe_wait_block(frame, e->ofd->pipe, 1)) {
            return 1;
        }
        if (signal_poll_input(frame)) {
            return 1;
        }
        if (sig_take_pending_cur()) {
            arch_tf_set_ret(frame, (uint64_t)SIG_EINTR);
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
static struct ofd *ofd_new_file(const struct vfs_vnode *vn,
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
static struct ofd *ofd_new_device(int dev, int access, int *err)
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

/* 絶対パスの親ディレクトリ部分を out へ書く
 * ("/a/b" -> "/a"、"/a" -> "/") */
static void parent_abs(const char *abs, char *out)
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
static long entity_truncate(struct file_entity *ent, uint64_t length)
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
        int stuck;
        if (cur_runner == 0) {
            stuck = level <= exec_depth;
        } else {
            stuck = level == cur_level() ||
                    (fg_save.blocked &&
                     fg_save.wait_job == cur_runner &&
                     level <= exec_depth);
        }
        if (!stuck) {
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

/* ロック待ちに入る (pipe_wait_block と同じ約束:
 * 1 = 走者を切り替えた、0 = 誰も走れないので
 * 呼び出し側のポーリングへ) */
static int lock_wait_block(struct arch_trap_frame *frame, int ent_index)
{
    int next;
    charge_runner();  /* 待ちに入る前に走っていた分を精算 */
    if (cur_runner == 0) {
        fg_save.lock_wait = ent_index;
    } else {
        struct job_slot *j = &jobs[cur_runner - 1];
        j->lock_wait = ent_index;
        j->state = JOB_LOCK_WAIT;
    }
    next = pick_next_runner();
    if (next == cur_runner) {
        if (cur_runner == 0) {
            fg_save.lock_wait = -1;
        } else {
            struct job_slot *j = &jobs[cur_runner - 1];
            j->lock_wait = -1;
            j->state = JOB_RUNNING;
        }
        return 0;
    }
    save_runner_syscall_retry(frame);  /* ecall の位置で退避 */
    restore_runner(frame, next);
    return 1;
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
        if (lock_wait_block(frame, entity_index(o->ent))) {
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
static int do_flock(struct arch_trap_frame *frame)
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
        pending_open[cur_level()] = o;
        if (lock_acquire(frame, o, want,
                         (flags & OPEN_EX_NONBLOCK) != 0,
                         &result)) {
            return 1;  /* 待ち: pending から再開する */
        }
        pending_open[cur_level()] = 0;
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
static int do_open_ex(struct arch_trap_frame *frame)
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
    if (pending_open[cur_level()] != 0) {
        /* ロック待ちからの再開。作成・存在確認は
         * 済んでいるので、作った OFD から仕上げる */
        return open_ex_finish(frame,
                              pending_open[cur_level()],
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
static void do_fsync(struct arch_trap_frame *frame)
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
static void do_ftruncate(struct arch_trap_frame *frame)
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

/* コンソール入力の読み (getc syscall と、コンソール入力 fd
 * への read の共通経路。仕様は doc/syscalls.md の 2 番と
 * 5 番)。is_read = 0 は getc: a1 = タイムアウト (ミリ秒、
 * 0 = 無限)、戻り値は文字か -1 (タイムアウト)。
 * is_read = 1 は read: a1 = バッファ、a2 = 最大バイト数
 * (1 以上、範囲確認済みを呼び出し側が保証)。最初の 1 文字
 * が届くまで待ち、届いた時点で手元にある分を最大バイト数
 * までまとめて返し、戻り値はバイト数。タイムアウトは無い。
 * iov_total > 0 は readv (68) で、a1 = iovec 配列、
 * 合計長 iov_total 分までをバッファの並びに分けて返す
 * (検証済みを呼び出し側が保証。1 回の上限 256 バイトは
 * read と同じ)。待ちと仲裁は read とまったく同じ経路を
 * 使うため、ここに相乗りさせる。
 * どちらもコンソール仲裁 (doc/jobs-design.md) に従い、
 * 持ち主でないジョブは入力待ちで停止する。
 * 戻り値: 1 = 走者を切り替えた (sepc は処理済み)、
 * 0 = 完了した (frame の a0 に結果が入っている) */
static int do_console_read(struct arch_trap_frame *frame, int is_read,
                           uint64_t iov_total)
{
    if (sig_take_pending_cur()) {
        arch_tf_set_ret(frame, (uint64_t)SIG_EINTR);
        return 0;
    }
    /* コンソール仲裁: 文字は持ち主にだけ配る。ジョブが
     * 無ければ従来とまったく同じ待ちになる (ポーリングの
     * 流儀はそのまま) */
    if (cur_runner != console_owner) {
        /* bg ジョブの読み: 入力待ちで停止する。文脈は
         * ecall の位置で保存するので、持ち主になって
         * 再開されたときに読みがやり直される */
        int next;
        save_runner_syscall_retry(frame);
        jobs[cur_runner - 1].state = JOB_STOPPED;
        if (runner_runnable(console_owner)) {
            next = console_owner;
        } else {
            next = pick_next_runner();
        }
        restore_runner(frame, next);
        return 1;
    }
    charge_runner();  /* 待ちに入る前に走っていた分を精算 */
    fg_getc_wait = 1;
    /* タイムアウト (getc の a1 ミリ秒、0 = 無限) は持ち主の
     * 待ちにだけ付ける。期限は fg_save に持ち、ジョブへ
     * 番が移って戻ってきても数え直さない。read には
     * タイムアウトが無い */
    if (!is_read && arch_tf_arg(frame, 1) != 0 && fg_save.getc_until == 0) {
        fg_save.getc_until = arch_time_raw() +
            arch_tf_arg(frame, 1) * (arch_time_freq() / 1000);
    }
    for (;;) {
        int c;
        if (signal_poll_input(frame)) {
            fg_getc_wait = 0;
            fg_save.getc_until = 0;
            return 1;
        }
        if (sig_take_pending_cur()) {
            fg_getc_wait = 0;
            fg_save.getc_until = 0;
            arch_tf_set_ret(frame, (uint64_t)SIG_EINTR);
            return 0;
        }
        c = input_try_getc();
        if (c >= 0) {
            charge_runner();  /* 待ちの間は数えない (旗が
                               * 立っている間に精算する) */
            fg_getc_wait = 0;
            fg_save.getc_until = 0;
            /* 入力活動 (スクリーンセーバーの物差し。
             * セーバーが入っていれば、ここで終わって
             * 画面が戻ってから文字が配られる) */
            saver_note_activity();
            if (!is_read) {
                arch_tf_set_ret(frame, (uint64_t)(unsigned char)c);
            } else {
                /* read: 1 文字目を置き、手元にある分を
                 * 最大バイト数まで待たずに集める */
                unsigned char buf[256];
                uint64_t max = iov_total > 0 ? iov_total
                                             : arch_tf_arg(frame, 2);
                uint64_t n = 0;
                int copy_failed;
                buf[n++] = (unsigned char)c;
                while (n < max && n < sizeof(buf)) {
                    int c2 = input_try_getc();
                    if (c2 < 0) {
                        break;
                    }
                    buf[n++] = (unsigned char)c2;
                }
                if (iov_total > 0) {
                    struct iov_iter it;
                    iov_iter_init(&it, frame);
                    copy_failed = iov_scatter(&it, buf, n) != 0;
                } else {
                    copy_failed =
                        uaccess_copy_to_user(arch_tf_arg(frame, 1), buf, n) != 0;
                }
                if (copy_failed) {
                    arch_tf_set_ret(frame, (uint64_t)-1);
                } else {
                    arch_tf_set_ret(frame, n);
                }
            }
            return 0;
        }
        if (!is_read && fg_save.getc_until != 0 &&
            arch_time_raw() >= fg_save.getc_until) {
            charge_runner();  /* 待ちの間は数えない */
            fg_getc_wait = 0;
            fg_save.getc_until = 0;
            arch_tf_set_ret(frame, (uint64_t)-1);
            return 0;
        }
        /* 文字が無い間は、実行可能なジョブに番を回す。
         * 自分の文脈は ecall の位置で保存しておき、
         * 戻ってきたら読みを再実行する */
        {
            int k, n, target = 0;
            for (k = 0; k < JOB_MAX; k++) {
                n = (cur_runner + k) % JOB_MAX + 1;
                if (n != cur_runner && runner_runnable(n)) {
                    target = n;
                    break;
                }
            }
            if (target != 0) {
                save_runner_syscall_retry(frame);
                restore_runner(frame, target);
                return 1;
            }
        }
        /* ジョブが無い / 誰も走れない: 待ちの間も
         * スケジューラを回し、寝ているタスク (時計) が
         * 起きられるようにする (スケジューラ段2)。ここは
         * トラップ文脈で割り込みが入らない間なので、
         * タイマ割り込みはこの待ちを助けてくれない。
         * 代わりにポーリングの合間に sched_poll() で
         * 番を回す (割り込み状態に触る yield() は
         * ここでは使えない)。装填も同じ合間に回す
         * (realtime-design 原則1、trap_poll_priority) */
        trap_poll_priority();
        sched_poll();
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
static void bridge_reset_owner(int runner)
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
    if (bridge_xfer.busy && bridge_xfer.owner != cur_runner) {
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
        bridge_xfer.owner = cur_runner;
        bridge_xfer.deadline = arch_time_raw() +
            timeout_ms * (arch_time_freq() / 1000);
        bridge_xfer.resp_va = resp_va;
        bridge_xfer.resp_cap = resp_cap;
        bridge_xfer.resp_stored = 0;
        charge_runner();  /* 待ちに入る前に走っていた分を精算 */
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
        {
            int k, n, target = -1;
            for (k = 0; k < JOB_MAX; k++) {
                n = (cur_runner + k) % JOB_MAX + 1;
                if (n != cur_runner && runner_runnable(n)) {
                    target = n;
                    break;
                }
            }
            if (target < 0 && cur_runner != 0 &&
                runner_runnable(0)) {
                target = 0;
            }
            if (target >= 0) {
                save_runner_syscall_retry(frame);
                restore_runner(frame, target);
                return 1;
            }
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

/* readv (68) 本体。fd の向きの検査と引数の検証を
 * 転送前に済ませ、行き先ごとの経路へ振り分ける。
 * 向きの規則は SYS_READ と同じ。戻り値: 1 = 走者を
 * 切り替えた、0 = 完了 (a0 に結果) */
static int do_readv(struct arch_trap_frame *frame)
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
static int do_writev(struct arch_trap_frame *frame)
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

static int do_syscall(struct arch_trap_frame *frame)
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
    case SYS_SLEEP_MS: {
        /* 走者を寝かせる (doc/top-design.md 段2)。前面は
         * getc 待ちと同じ作法 (文脈は ecall の位置で保存
         * し、再開時に syscall をやり直す)。ジョブは
         * JOB_SLEEPING で止める。寝ている間は CPU 積算に
         * 数えない (charge_runner が旗と状態を見て外す) */
        uint64_t ms = arch_tf_arg(frame, 0);
        if (sig_take_pending_cur()) {
            if (cur_runner == 0) {
                fg_save.sleeping = 0;
                fg_save.sleep_until = 0;
            } else {
                jobs[cur_runner - 1].sleep_until = 0;
                jobs[cur_runner - 1].state = JOB_RUNNING;
            }
            arch_tf_set_ret(frame, (uint64_t)SIG_EINTR);
            break;
        }
        if (ms == 0) {
            arch_tf_set_ret(frame, 0);
            break;
        }
        if (cur_runner == 0) {
            if (!fg_save.sleeping) {
                charge_runner();  /* 寝る前に走っていた分を精算 */
                fg_save.sleep_until = arch_time_raw() +
                    ms * (arch_time_freq() / 1000);
                fg_save.sleeping = 1;
            }
            for (;;) {
                int k, n, target = 0;
                if (arch_time_raw() >= fg_save.sleep_until) {
                    charge_runner();  /* 寝ていた間は数えない */
                    fg_save.sleeping = 0;
                    fg_save.sleep_until = 0;
                    arch_tf_set_ret(frame, 0);
                    break;
                }
                for (k = 0; k < JOB_MAX; k++) {
                    n = k + 1;
                    if (runner_runnable(n)) {
                        target = n;
                        break;
                    }
                }
                if (target != 0) {
                    save_runner_syscall_retry(frame);
                    restore_runner(frame, target);
                    return 1;
                }
                if (signal_poll_input(frame)) {
                    return 1;
                }
                if (sig_take_pending_cur()) {
                    fg_save.sleeping = 0;
                    fg_save.sleep_until = 0;
                    arch_tf_set_ret(frame, (uint64_t)SIG_EINTR);
                    break;
                }
                trap_poll_priority();
                sched_poll();
            }
            break;
        }
        {
            struct job_slot *j = &jobs[cur_runner - 1];
            int next;
            if (j->sleep_until == 0) {
                charge_runner();  /* 寝る前に走っていた分を精算 */
                j->sleep_until = arch_time_raw() +
                    ms * (arch_time_freq() / 1000);
            }
            if (arch_time_raw() >= j->sleep_until) {
                j->sleep_until = 0;
                arch_tf_set_ret(frame, 0);
                break;
            }
            if (console_owner != cur_runner &&
                runner_runnable(console_owner)) {
                next = console_owner;
            } else {
                next = pick_next_runner();
            }
            if (next != cur_runner) {
                save_runner_syscall_retry(frame);
                j->state = JOB_SLEEPING;
                restore_runner(frame, next);
                return 1;
            }
            /* 誰も走れない: その場でポーリングしながら
             * 待つ。ただし自分の期限だけを見る待ちには
             * しない (doc/realtime-design.md 原則1)。
             * 待ちの間に (a) オーディオの装填を回し、
             * (b) 他の走者が実行可能になったら (前面の
             * 起床など) 番を渡して抜ける — 再開時に
             * sleep が再実行され、残りを寝直す。
             * 以前は自走者の起床まで回り続けて、装填も
             * 前面の起床確認も最長で sleep の全期間
             * (実測約0.45秒) 止まっていた */
            j->state = JOB_SLEEPING;
            for (;;) {
                int next2;
                if (arch_time_raw() >= j->sleep_until) {
                    break;
                }
                if (console_owner != cur_runner &&
                    runner_runnable(console_owner)) {
                    next2 = console_owner;
                } else {
                    next2 = pick_next_runner();
                }
                if (next2 != cur_runner) {
                    save_runner_syscall_retry(frame);
                    restore_runner(frame, next2);
                    return 1;
                }
                if (signal_poll_input(frame)) {
                    return 1;
                }
                if ((sig_pending[cur_level()] &
                     ~sig_mask[cur_level()]) != 0) {
                    break;  /* マスク中の保留では起きない */
                }
                trap_poll_priority();
                sched_poll();
            }
            j->state = JOB_RUNNING;
            j->sleep_until = 0;
            arch_tf_set_ret(frame, sig_take_pending_cur()
                ? (uint64_t)SIG_EINTR : 0);
            break;
        }
    }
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
        if (cur_runner != 0) {
            /* ジョブの終了: そのジョブだけを終わらせ、
             * 次の走者へ移る (job_finish が frame を差し替える) */
            job_finish(frame, arch_tf_arg(frame, 0));
            return 1;
        }
        if (exec_depth > 0) {
            /* a0 = 終了ステータス。そのまま親の exec の戻り値に
             * なる (0 が正常。-1 / -2 は exec 自身の失敗と
             * 保護違反用に予約されているので、ステータスは
             * 0 以上を使う約束) */
            uint64_t status = arch_tf_arg(frame, 0);
            resume_parent(frame, status);  /* 親の exec へ戻る */
            return 1;
        }
        /* 根のプログラムの終了: ジョブはセッションと運命を
         * 共にするので全部終わらせ、閉じ忘れた SD 書き込みが
         * あれば締めてから戻る (fd 自体の後始末は従来どおり
         * テーブルに残す) */
        sig_level_cleanup(0, 0);
        gfx_fb_release_level(0);  /* 表示の持ち主なら返す (WM 段2) */
        jobs_kill_all();
        clear_fds(fd_table);  /* SD の締めとパイプ参照の解放 */
        arch_user_exit_jump();  /* ここからは戻ってこない */
        break;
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
        if (cur_runner != 0) {
            /* bg ジョブからの exec は作らない (入れ子に
             * しない、doc/jobs-design.md の割り切り) */
            arch_tf_set_ret(frame, (uint64_t)-1);
            break;
        }
        if (do_exec(frame, num == SYS_EXEC_ARGV)) {
            return 1;  /* sepc は do_exec が子の入口に設定済み */
        }
        break;  /* 失敗時は通常どおり sepc を進めて戻る */
    case SYS_TASKS: {
        char kbuf[1024];
        int n;
        proc_charge_now();  /* カーネルタスクの CPU を精算 */
        charge_runner();    /* 走者の CPU も精算 */
        n = proc_list(kbuf, sizeof(kbuf));
        n = tasks_append_runners(kbuf, n, sizeof(kbuf));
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
        if (cur_runner != 0) {
            arch_tf_set_ret(frame, (uint64_t)-1);
            break;
        }
        if (num == SYS_JOB_RUN || num == SYS_JOB_RUN_ARGV) {
            do_job_run(frame, num == SYS_JOB_RUN_ARGV);
        } else if (num == SYS_JOB_LIST) {
            do_job_list(frame);
        } else if (num == SYS_JOB_KILL) {
            do_job_kill(frame);
        } else if (do_job_wait(frame)) {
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
    case SYS_PIPE: {
        /* pipe (67): パイプを作り、読み端・書き端の fd を
         * 結果バッファ (u32 x2) へ書く。flags は当面 0 のみ
         * 有効で、未知のビットは黙って無視せず -1
         * (doc/pipe-design.md 段0、doc/syscalls.md の
         * パイプの節)。空き fd が 2 本無い・実体の上限・
         * ページ不足では片方だけ作らずに -1 */
        uint32_t fds[2];
        int i, rfd = -1, wfd = -1, idx = -1;
        uint64_t page;
        if (arch_tf_arg(frame, 1) != 0 ||
            !uaccess_range_ok(arch_tf_arg(frame, 0), sizeof(fds))) {
            arch_tf_set_ret(frame, (uint64_t)-1);
            break;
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
            break;
        }
        {
            /* OFD が 2 つ取れることを先に見る
             * (片方だけ作らないため) */
            int free_ofd = 0;
            for (i = 0; i < OFD_MAX && free_ofd < 2; i++) {
                if (!ofds[i].used) {
                    free_ofd++;
                }
            }
            if (free_ofd < 2) {
                arch_tf_set_ret(frame, (uint64_t)-1);
                break;
            }
        }
        page = page_alloc();
        if (page == 0) {
            arch_tf_set_ret(frame, (uint64_t)-1);
            break;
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
            e->used = 1;  /* OFD の空きは確認済み */
        }
        fds[0] = (uint32_t)rfd;
        fds[1] = (uint32_t)wfd;
        if (uaccess_copy_to_user(arch_tf_arg(frame, 0),
                         (const unsigned char *)fds,
                         sizeof(fds)) != 0) {
            /* 範囲は確認済みなので通常来ない。来たら巻き戻す */
            fd_close_entry(&fd_table[rfd]);
            fd_close_entry(&fd_table[wfd]);
            arch_tf_set_ret(frame, (uint64_t)-1);
            break;
        }
        arch_tf_set_ret(frame, 0);
        break;
    }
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
    case SYS_SIG_DISPOSITION: {
        /* 自分のシグナル動作の設定・問い合わせ・保留確認
         * (doc/signal-design.md、doc/syscalls.md の 28 番)。
         * a0 = シグナル番号、a1 = 0 既定 / 1 無視 / 2 捕捉 /
         * -1 問い合わせ / 3 保留の確認と消去。設定時は
         * 前の動作を返す。SIGKILL は設定できない */
        int sig = (int)arch_tf_arg(frame, 0);
        int act = (int)arch_tf_arg(frame, 1);
        int idx = sig_index(sig);
        int level = cur_level();
        if (sig == SIG_KILL) {
            arch_tf_set_ret(frame, act == -1 ? SIG_ACT_DFL
                                        : (uint64_t)-1);
        } else if (idx < 0) {
            arch_tf_set_ret(frame, (uint64_t)-1);
        } else if (act == -1) {
            arch_tf_set_ret(frame, (uint64_t)sig_disp[level][idx]);
        } else if (act == 3) {
            /* マスク中の保留はまだ届いていないので
             * 確認でも見せず、消しもしない */
            if (sig_mask[level] & (1 << idx)) {
                arch_tf_set_ret(frame, 0);
            } else {
                arch_tf_set_ret(frame, (sig_pending[level] & (1 << idx)) ? 1 : 0);
                sig_pending[level] &= ~(1 << idx);
            }
        } else if (act >= 0 && act <= 2) {
            arch_tf_set_ret(frame, (uint64_t)sig_disp[level][idx]);
            sig_disp[level][idx] = act;
            if (act == SIG_ACT_IGN) {
                /* 無視にしたら保留は捨てる (POSIX) */
                sig_pending[level] &= ~(1 << idx);
            } else if (act != SIG_ACT_CATCH &&
                       !(sig_mask[level] & (1 << idx))) {
                /* 既定へ戻したら保留は消す。ただし
                 * マスク中は解除の時点で既定動作を
                 * 届けるため残す */
                sig_pending[level] &= ~(1 << idx);
            }
        } else {
            arch_tf_set_ret(frame, (uint64_t)-1);
        }
        break;
    }
    case SYS_CONSOLE_MODE: {
        /* コンソール入力の cooked / raw (29 番)。
         * cooked では Ctrl-C が SIGINT になり、raw では
         * 文字として配られる。設定できるのはコンソール
         * の持ち主だけ。設定した段が終わると cooked へ
         * 戻る (sig_level_cleanup)。負の引数は問い合わせ */
        int v = (int)arch_tf_arg(frame, 0);
        if (v < 0) {
            arch_tf_set_ret(frame, (uint64_t)console_raw);
        } else if (v > 1 || cur_runner != console_owner) {
            arch_tf_set_ret(frame, (uint64_t)-1);
        } else {
            console_raw = v;
            console_raw_level = v ? cur_level() : -1;
            arch_tf_set_ret(frame, (uint64_t)console_raw);
        }
        break;
    }
    case SYS_GETPID:
        /* getpid (83): a0 = 0 で自分の PID、1 で親 PID。
         * 根のプログラム (通常は getty) が PID 1 で、
         * 親 PID は 0。それ以外の引数は -1 */
        if (arch_tf_arg(frame, 0) == 0) {
            arch_tf_set_ret(frame, (uint64_t)cur_pid());
        } else if (arch_tf_arg(frame, 0) == 1) {
            arch_tf_set_ret(frame, (uint64_t)cur_ppid());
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
    case SYS_SIG_MASK: {
        /* sig_mask (85): 自分のシグナルマスクを変える
         * (doc/syscalls.md のシグナルの節)。参照仕様は
         * POSIX sigprocmask (IEEE Std 1003.1) で、
         * a0 = how (0 = SIG_BLOCK、1 = SIG_UNBLOCK、
         * 2 = SIG_SETMASK、-1 = 問い合わせのみ)、
         * a1 = マスクのビット列 (ビット位置 = 番号)。
         * 戻り値は変更前のマスク (oldset 相当)、
         * how が不正なら -1。SIGKILL と存在しない
         * シグナルのビットは黙って無視する。
         * 解除で届く保留はこの呼び出しの中で届ける:
         * 既定なら終了 (戻らない)、捕捉なら保留を
         * 残して次の待ちの -4 / 保留確認で気づく形、
         * 無視なら捨てる */
        int how = (int)arch_tf_arg(frame, 0);
        int level = cur_level();
        int old = sig_mask[level];
        int want = sig_mask_from_user(arch_tf_arg(frame, 1));
        int now, deliver, i;
        if (how == -1) {
            arch_tf_set_ret(frame, sig_mask_to_user(old));
            break;
        }
        if (how == 0) {          /* SIG_BLOCK */
            now = old | want;
        } else if (how == 1) {   /* SIG_UNBLOCK */
            now = old & ~want;
        } else if (how == 2) {   /* SIG_SETMASK */
            now = want;
        } else {
            arch_tf_set_ret(frame, (uint64_t)-1);
            break;
        }
        sig_mask[level] = now;
        arch_tf_set_ret(frame, sig_mask_to_user(old));
        /* 今回の変更で外れたマスクの保留を届ける */
        deliver = sig_pending[level] & old & ~now;
        for (i = 0; i < 2; i++) {
            int sig;
            if (!(deliver & (1 << i))) {
                continue;
            }
            sig_pending[level] &= ~(1 << i);
            if (sig_disp[level][i] == SIG_ACT_IGN) {
                continue;        /* 無視: 捨てる */
            }
            if (sig_disp[level][i] == SIG_ACT_CATCH) {
                /* 保留に戻す。次の待ちの -4 か
                 * 保留確認 (28 の a1 = 3) で気づく */
                sig_pending[level] |= (1 << i);
                continue;
            }
            sig = i == 0 ? SIG_INT : SIG_TERM;
            if (send_signal(frame, cur_runner, sig)) {
                return 1;  /* 終了して次の走者へ */
            }
        }
        break;
    }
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
    case SYS_AUDIO_OPEN: {
        /* a0 = サンプルレート (Hz)、a1 = チャンネル数
         * (1 または 2)。同時に開けるのは 1 本だけ */
        uint64_t channels = arch_tf_arg(frame, 1);
        if (audio_open_flag || (channels != 1 && channels != 2)) {
            arch_tf_set_ret(frame, (uint64_t)-1);
            break;
        }
#if BOARD_FEATURE_AUDIO
        /* 実ドライバが対応できない組み合わせは -1 で、
         * open 自体を失敗させる */
        if (board_audio_open(arch_tf_arg(frame, 0), channels) != 0) {
            arch_tf_set_ret(frame, (uint64_t)-1);
            break;
        }
#endif
        audio_host_flag = 0;
#if !BOARD_FEATURE_AUDIO
        /* 仮想オーディオが居る virt (Wasm デモ) では
         * そちらへ送る。居なければダミーのまま。
         * 対応できないレートは open を失敗させる */
        if (host_audio_present()) {
            if (host_audio_open(arch_tf_arg(frame, 0),
                                channels) != 0) {
                arch_tf_set_ret(frame, (uint64_t)-1);
                break;
            }
            audio_host_flag = 1;
        }
#endif
        audio_open_flag = 1;
        audio_owner_level = cur_level();
        audio_rate = arch_tf_arg(frame, 0);
        audio_channels = channels;
        audio_fnv = FNV1A64_OFFSET;
        audio_samples = 0;
#if BOARD_FEATURE_AUDIO
        /* リングを空にし、供給の状態を初期化する。
         * DMA が使えるストリームでは DMAC が汲み、
         * いなければ割り込みフィーダが汲む。どちらも
         * フィード刻みでタイマを張り直す */
        audio_ring_head = 0;
        audio_ring_tail = 0;
        audio_tail_local = 0;
        audio_underruns = 0;
        audio_late_count = 0;
        audio_late_us = 0;
        audio_late_max_us = 0;
        dma_block_due = 0;
        audio_out_frames = 0;
        audio_first_arm = 0;
        audio_step_last = 0;
        audio_step_gap_max_us = 0;
        audio_stream_live = 0;
        audio_dma_active = board_audio_dma_active();
        dma_head = 0;
        dma_block_active = 0;
        dma_block_silence = 0;
        dma_block_frames = 0;
        dma_started = 0;
        audio_dma_closing = 0;
        /* 段1 案B: DMA 形態で hart1 が生きていれば、供給
         * (audio_dma_step の実行) を hart1 へ任せる。
         * 管理状態を追い出してから request を立てる
         * (hart1 が request を見た時点で、初期化済みの
         * 状態がメモリにあることを保証する)。条件を
         * 満たさなければ従来どおり hart0 が駆動する */
        audio_feed_hart1 = 0;
        if (audio_dma_active) {
            smp_evict_cache();
            if (smp_hart1_alive && smp_hart1_fault == 0) {
                audio_feed_gen++;
                if (audio_feed_gen == 0) {
                    audio_feed_gen = 1;
                }
                audio_feed_request = audio_feed_gen;
                smp_evict_cache();
                audio_feed_hart1 = 1;
            }
        }
        arch_timer_rearm(timer_arm_value());
#endif
        arch_tf_set_ret(frame, 0);
        break;
    }
    case SYS_AUDIO_WRITE: {
        /* a0 = サンプル列へのポインタ、a1 = サンプル数
         * (int16 の個数)。受けたバイト列で FNV-1a を更新
         * しながら運ぶ。実ドライバのあるボードでは、塊
         * ごとにリングバッファへ入れる (追補3) */
        uint64_t nsamples = arch_tf_arg(frame, 1);
        uint64_t nbytes;
        unsigned char buf[256];
        uint64_t done = 0;
        int interrupted = 0;
        if (!audio_open_flag || nsamples > (uint64_t)-1 / 2) {
            arch_tf_set_ret(frame, (uint64_t)-1);
            break;
        }
        if (nsamples == 0) {
            arch_tf_set_ret(frame, 0);
            break;
        }
        nbytes = nsamples * 2;
        /* ポインタが範囲外なら -1 (仕様)。途中まで受けて
         * から失敗するとハッシュが中途半端な状態になる
         * ので、先に全範囲が触れることを確かめる。確認は
         * ページごと (バイトごとだと、最初のフレームを
         * 流す前にページ表引きだけで数 ms 食い、浅い
         * I2S FIFO が書き込みのたびに枯れる) */
        if (!uaccess_range_ok(arch_tf_arg(frame, 0), nbytes)) {
            arch_tf_set_ret(frame, (uint64_t)-1);
            break;
        }
        /* ユーザーメモリから小分けに運びながらハッシュする */
        while (done < nbytes) {
            uint64_t chunk = nbytes - done;
            uint64_t i;
            if (chunk > sizeof(buf)) {
                chunk = sizeof(buf);
            }
            if (uaccess_copy_from_user_bulk(buf, arch_tf_arg(frame, 0) + done,
                                    chunk) != 0) {
                /* 全範囲を確認済みなので、ここへは来ないはず */
                arch_tf_set_ret(frame, (uint64_t)-1);
                done = (uint64_t)-1;
                break;
            }
            if (audio_host_flag) {
                /* 仮想オーディオの FIFO に塊が入る空きを
                 * 待つ。これがホスト再生へのペーシングに
                 * なる。待ちの間は他の周期仕事を回し、
                 * Ctrl-C は捕捉なら部分受け付け (または
                 * 0 件なら -4) で、既定なら通常の終了
                 * 経路で受ける。塊は空きができてから
                 * 一気に送るので、途中で止まっても
                 * FNV と受け付け数がずれない */
                while (host_audio_free() < chunk) {
                    if (signal_poll_input(frame)) {
                        return 1; /* 走者切り替え済み */
                    }
                    if (sig_take_pending_cur()) {
                        interrupted = 1;
                        break;
                    }
                    trap_poll_priority();
                    sched_poll();
                }
                if (interrupted) {
                    break;
                }
            }
            for (i = 0; i < chunk; i++) {
                audio_fnv ^= buf[i];
                audio_fnv *= FNV1A64_PRIME;
            }
            if (audio_host_flag) {
                /* 音量シフトは K210 の詰め替えと同じく
                 * 送出側でかける (FNV は元の列で数える) */
                int mute = (audio_vol_shift == AUDIO_VOL_MUTE);
                for (i = 0; i + 4 <= chunk; i += 4) {
                    int16_t v0 = (int16_t)(
                        (uint16_t)buf[i] |
                        ((uint16_t)buf[i + 1] << 8));
                    int16_t v1 = (int16_t)(
                        (uint16_t)buf[i + 2] |
                        ((uint16_t)buf[i + 3] << 8));
                    v0 = mute ? 0
                              : (int16_t)(v0 >> audio_vol_shift);
                    v1 = mute ? 0
                              : (int16_t)(v1 >> audio_vol_shift);
                    host_audio_push_word(
                        (uint32_t)(uint16_t)v0 |
                        ((uint32_t)(uint16_t)v1 << 16));
                }
                for (; i < chunk; i += 2) {
                    int16_t v = (int16_t)(
                        (uint16_t)buf[i] |
                        ((uint16_t)buf[i + 1] << 8));
                    v = mute ? 0
                             : (int16_t)(v >> audio_vol_shift);
                    host_audio_push(
                        (unsigned char)(v & 0xFF));
                    host_audio_push(
                        (unsigned char)((v >> 8) & 0xFF));
                }
            }
#if BOARD_FEATURE_AUDIO
            /* 同じ塊をリングへ入れる。供給は汲み手 (DMA
             * か割り込みフィーダ) が担う。塊のバイト数は
             * 常に偶数 (全体が偶数で、区切りも偶数) */
            ring_enqueue_packed(buf, chunk);
#endif
            done += chunk;
        }
#if BOARD_FEATURE_AUDIO
        if (audio_dma_active && done != (uint64_t)-1) {
            /* データの公開: DMAC はキャッシュを見ない
             * ので、追い出してから tail を進める。tail
             * を読むのは同じ hart0 の管理だけなので、
             * 追い出しは 1 回で足りる */
            smp_evict_cache();
            audio_ring_tail = audio_tail_local;
        }
#endif
        if (done != (uint64_t)-1) {
            /* 部分受け付け (シグナル打ち切り) では
             * 受け付けた分だけを数えて返す。呼び出し側が
             * 残りを再送する契約 (doc/syscalls.md 41)。
             * 1 件も受け付けていない打ち切りは -4 */
            audio_samples += done / 2;
            arch_tf_set_ret(frame, (interrupted && done == 0)
                ? (uint64_t)SIG_EINTR : done / 2);
        }
        break;
    }
    case SYS_AUDIO_CLOSE: {
        /* 閉じる。受けた流れの要約をカーネルログへ 1 行残す
         * (テストは dmesg 経由でこの行を照合する) */
        if (!audio_open_flag) {
            arch_tf_set_ret(frame, (uint64_t)-1);
            break;
        }
#if BOARD_FEATURE_AUDIO
        /* リングに残っている分を全部流してから閉じる。
         * フレームに満たない半端な残りは従来どおり捨てる */
        if (audio_dma_active) {
            /* hart1 供給係の担当中なら、先に停止を確認
             * してから drain する (drain の間、管理状態の
             * 書き手は hart0 だけに戻る。帳簿もこの時点
             * で読み直してある) */
            if (audio_feed_hart1) {
                audio_feed_stop_hart1();
            }
            /* DMA に食べ切らせる。無音ブロックが飛んで
             * いたら止めてよい (中身は 0)。上限 (2 秒) を
             * 超えたらチャンネルを止めて落とす (close は
             * 必ず完了させる) */
            uint64_t t0 = arch_time_raw();
            audio_dma_closing = 1;
            for (;;) {
                if (dma_block_active && dma_block_silence) {
                    board_audio_dma_stop();
                    dma_block_active = 0;
                }
                if (!dma_block_active &&
                    dma_head == audio_ring_tail) {
                    break;
                }
                audio_dma_step();
                if (arch_time_raw() - t0 > (uint64_t)arch_time_freq() * 2) {
                    break;
                }
                sched_poll();
            }
            board_audio_dma_stop();
            dma_block_active = 0;
            audio_dma_active = 0;
            audio_ring_head = audio_ring_tail;
        } else {
            /* 割り込みフィーダ形態 (追補3): 流し切る間は
             * open のままにして、フィーダにも手伝わせる */
            while (ring_used() >= 8u) {
                if (ring_pump_some() == 0) {
                    sched_poll();
                }
            }
            audio_ring_head = audio_ring_tail;
        }
        kputs("audio: ring under=");
        kput_dec(audio_underruns);
        kputs(" late=");
        kput_dec(audio_late_count);
        kputs(" late_us=");
        kput_dec(audio_late_us);
        kputs(" late_max=");
        kput_dec(audio_late_max_us);
        kputs(" out=");
        kput_dec(audio_out_frames);
        kputs(" span_ms=");
        kput_dec(audio_first_arm == 0 ? 0 :
                 (arch_time_raw() - audio_first_arm) * 1000 / arch_time_freq());
        kputs(" step_gap_max=");
        kput_dec(audio_step_gap_max_us);
        kputc('\n');
#endif
        if (audio_host_flag) {
            /* 仮想オーディオでも K210 と同じく流し切って
             * から閉じる。ホスト側の再生キュー (プリ
             * バッファ約2秒+予約約3秒+FIFO) に数秒分
             * 溜まるため、待たずに閉じると画面が終わった
             * 後も音だけ鳴り続ける (2026-12-25、xmas)。
             * ホストが書き戻す再生済みフレーム数が
             * 書いた分に追いつくまで待つ。
             * ただしホストが一切消費していない形
             * (再生済み 0 かつ FIFO に残り。AudioContext
             * が止まっている、Node ハーネス等) では待たない:
             * その音は後で鳴るか鳴らないかで、close を
             * 止めても合わせようがない。再生が始まって
             * いても、進みが 2 秒止まったら諦める
             * (close は必ず完了させる)。Ctrl-C では
             * フラッシュして -4 を返す */
            uint64_t written = audio_written_frames();
            uint64_t played = host_audio_played();
            int interrupted = 0;
            if (written > 0 && played < written &&
                !(played == 0 &&
                  host_audio_free() < 64u * 1024u)) {
                uint64_t last_played = played;
                uint64_t last_move = arch_time_raw();
                uint64_t deadline = arch_time_raw()
                    + ((written - played) /
                       (audio_rate ? audio_rate : 8000) + 10)
                      * (uint64_t)arch_time_freq();
                while (played < written) {
                    if (signal_poll_input(frame)) {
                        return 1; /* 走者切り替え済み */
                    }
                    if (sig_take_pending_cur()) {
                        interrupted = 1;
                        break;
                    }
                    trap_poll_priority();
                    sched_poll();
                    played = host_audio_played();
                    if (played != last_played) {
                        last_played = played;
                        last_move = arch_time_raw();
                    } else if (arch_time_raw() - last_move >
                               (uint64_t)arch_time_freq() * 2) {
                        break; /* ホストが止まった */
                    }
                    if (arch_time_raw() > deadline) {
                        break;
                    }
                }
            }
            audio_open_flag = 0;
            audio_owner_level = -1;
            if (interrupted) {
                host_audio_flush();
            } else {
                host_audio_close();
            }
            audio_host_flag = 0;
            kputs("audio: close rate=");
            kput_dec(audio_rate);
            kputs(" channels=");
            kput_dec(audio_channels);
            kputs(" samples=");
            kput_dec(audio_samples);
            kputs(" fnv=");
            kput_hex16(audio_fnv);
            kputc('\n');
            arch_tf_set_ret(frame, interrupted
                ? (uint64_t)SIG_EINTR : 0);
            break;
        }
        audio_open_flag = 0;
        audio_owner_level = -1;
#if BOARD_FEATURE_AUDIO
        board_audio_close();  /* ドライバ側の要約行を先に出す */
#endif
        kputs("audio: close rate=");
        kput_dec(audio_rate);
        kputs(" channels=");
        kput_dec(audio_channels);
        kputs(" samples=");
        kput_dec(audio_samples);
        kputs(" fnv=");
        kput_hex16(audio_fnv);
        kputc('\n');
        arch_tf_set_ret(frame, 0);
        break;
    }
    case SYS_AUDIO_SET_VOLUME: {
        /* a0 = 新しい音量シフト (0〜5、5 = ミュート、
         * 範囲外は 5 に丸める)。負なら問い合わせのみ。
         * 戻り値は設定後のシフト値。仕様は
         * doc/syscalls.md の 50 番 */
        int64_t v = (int64_t)arch_tf_arg(frame, 0);
        if (v >= 0) {
            if (v > AUDIO_VOL_MUTE) {
                v = AUDIO_VOL_MUTE;
            }
            audio_vol_shift = (int)v;
        }
        arch_tf_set_ret(frame, (uint64_t)audio_vol_shift);
        break;
    }
    case SYS_GFX_INFO: {
        /* a0 = バッファ (16 バイト)。画面と自分の窓の情報を
         * u32 x4 で書く (doc/gfx-design.md) */
        uint32_t out[4];
        gfx_info(cur_runner, out);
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
        gfx_clear(cur_runner, (uint32_t)arch_tf_arg(frame, 0));
        arch_tf_set_ret(frame, 0);
        break;
    case SYS_GFX_RECT:
        /* a0 = x | (y<<16)、a1 = w | (h<<16)、a2 = 色。
         * 座標は窓の中の相対座標 (クリップは gfx 側) */
        gfx_rect(cur_runner,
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
        gfx_text(cur_runner,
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
        gfx_line(cur_runner,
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
        arch_tf_set_ret(frame, (uint64_t)gfx_layout(cur_runner,
                                               (int)arch_tf_arg(frame, 0)));
        break;
    case SYS_SAVER_QUERY:
        /* セーバーの起動要求 (doc/screensaver-design.md)。
         * 起動できるのはコンソールの前面プログラム
         * (getty 配下のシェルを含む) だけ */
        if (cur_runner != 0) {
            arch_tf_set_ret(frame, (uint64_t)-1);
        } else {
            arch_tf_set_ret(frame, (uint64_t)saver_query());
        }
        break;
    case SYS_AUDIO_CLOCK: {
        /* 音声時計 (doc/realtime-audio-design.md 段3)。
         * a0 = 種類: 0 = 再生済みフレーム数、
         * 1 = まだ鳴っていないフレーム数 (書いた分 -
         * 再生済み)、2 = 実効レート (Hz)。
         * 開いていないときと知らない種類は -1。
         * 仕様は doc/syscalls.md の 53 番 */
        if (!audio_open_flag) {
            arch_tf_set_ret(frame, (uint64_t)-1);
            break;
        }
        if (arch_tf_arg(frame, 0) == 0) {
            arch_tf_set_ret(frame, audio_played_frames());
        } else if (arch_tf_arg(frame, 0) == 1) {
            arch_tf_set_ret(frame, audio_written_frames()
                - audio_played_frames());
        } else if (arch_tf_arg(frame, 0) == 2) {
#if BOARD_FEATURE_AUDIO
            uint64_t rate = board_audio_actual_rate();
            arch_tf_set_ret(frame, rate ? rate : audio_rate);
#else
            arch_tf_set_ret(frame, audio_rate);
#endif
        } else {
            arch_tf_set_ret(frame, (uint64_t)-1);
        }
        break;
    }
    case SYS_CONSOLE_SET_OUT: {
        /* セッションの putc の行き先 (VT 週末版 W1)。
         * a0 = 0/1/2 で設定、負なら問い合わせのみ。
         * 仕様は doc/syscalls.md の 54 番 */
        int64_t v = (int64_t)arch_tf_arg(frame, 0);
        if (v < 0) {
            /* 問い合わせはどの走者からでも呼べる (vtcon
             * が行き先を知るための口)。設定だけ前面限定 */
            arch_tf_set_ret(frame, (uint64_t)session_out_mode);
        } else if (cur_runner != 0) {
            arch_tf_set_ret(frame, (uint64_t)-1);
        } else if (v > 2) {
            arch_tf_set_ret(frame, (uint64_t)-1);
        } else {
            session_out_mode = (int)v;
            arch_tf_set_ret(frame, (uint64_t)session_out_mode);
        }
        break;
    }
    case SYS_CONSOLE_READ: {
        /* LCD キューに溜まった putc 出力の読み出し
         * (VT 週末版 W1)。a0 = バッファ、a1 = 最大
         * バイト数 (256 まで)。仕様は doc/syscalls.md
         * の 55 番。どの走者からでも呼べる */
        int max = (int)arch_tf_arg(frame, 1);
        int n = 0;
        char buf[256];
        if (max < 0 || max > 256) {
            arch_tf_set_ret(frame, (uint64_t)-1);
            break;
        }
        while (n < max && lcd_con_tail != lcd_con_head) {
            buf[n] = lcd_con_ring[lcd_con_tail];
            lcd_con_tail++;
            if (lcd_con_tail >= LCD_CON_RING_SIZE) {
                lcd_con_tail = 0;
            }
            n++;
        }
        if (n == 0) {
            arch_tf_set_ret(frame, 0);
        } else if (uaccess_copy_to_user(arch_tf_arg(frame, 0),
                                (const unsigned char *)buf, n) != 0) {
            arch_tf_set_ret(frame, (uint64_t)-1);
        } else {
            arch_tf_set_ret(frame, (uint64_t)n);
        }
        break;
    }
    case SYS_CONSOLE_UNGETC: {
        /* 読んだ文字をコンソールの入力へ 1 文字だけ
         * 押し戻す。仕様は doc/syscalls.md の 58 番。
         * コンソールの持ち主だけが呼べる (読める者だけが
         * 返せる)。次の getc が押し戻された文字を最初に
         * 受け取る */
        if (cur_runner != console_owner) {
            arch_tf_set_ret(frame, (uint64_t)-1);
        } else {
            arch_tf_set_ret(frame, (uint64_t)input_ungetc(
                (int)(arch_tf_arg(frame, 0) & 0xFF)));
        }
        break;
    }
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
            cur_level(), (int)arch_tf_arg(frame, 0)));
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
        int level = cur_level();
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
        put_dec(num);
        kputc('\n');
        arch_tf_set_ret(frame, (uint64_t)-1);
        break;
    }

    /* syscall の次の命令から再開させる */
    arch_tf_advance_syscall(frame);
    return 0;
}

/* --- ハンドラ本体 (trap.S から呼ばれる) -------------------------------
 * frame: 退避したレジスタ一式。from_user: ユーザーモードからの
 * トラップなら 1、カーネル自身なら 0。 */

void trap_handler(struct arch_trap_frame *frame, int from_user)
{
    uint64_t scause = r_scause();
    int is_interrupt = (int)(scause >> 63);
    uint64_t code = scause & 0xFF;

#if BOARD_FEATURE_AUDIO
    /* フィード専用の早いタイマ (追補3): 100ms の本刻みが
     * まだ来ていない割り込みは、FIFO への供給だけをして
     * 戻る。本刻みの仕事 (起床判定、tick、切り替え) は
     * 何もしない。トラップ状態の退避も、切り替えが無い
     * ので要らない */
    if (is_interrupt && code == 5 && r_time() < next_deadline) {
        if (audio_open_flag) {
            audio_feed();
        }
        sbi_set_timer(timer_arm_value());
        return;
    }
#endif

    /* M シムがエミュレーションしたトラップの記録を klog へ
     * 移す (k210 のみ実体あり。doc/trap-recovery-design.md) */
    board_drain_trap_log();

    /* スケジューリング中に割り込まれたら、このタスクの
     * sepc / sstatus を退避しておく (CSR は CPU に 1 組だけ
     * なので、切り替え先のタスクのトラップで上書きされる前に) */
    if (sched_active) {
        sched_save_trapstate(r_sepc(), r_sstatus());
    }

    if (is_interrupt && code == 5) {
        /* スーパーバイザ・タイマ割り込み (100ms ごと。
         * audio 再生中はフィード刻みも混ざるが、そちらは
         * 上の早い道で戻っている) */
        next_deadline += TIMER_INTERVAL;
#if BOARD_FEATURE_AUDIO
        sbi_set_timer(timer_arm_value());
#else
        sbi_set_timer(next_deadline);
#endif
        if (++tick_divider >= 10) {
            tick_divider = 0;
            ticks++;
            /* コンソールへの tick 表示は 2026-12-05 に引退
             * した (対話の合間に毎秒割り込んで邪魔だった
             * ため)。ticks 自体は klog の [秒] 表示と時計
             * 表示の土台なので、数えるのは続ける */
        }
        if (sched_active) {
            /* 切り替えの判断 (スケジューラ段1):
             *   - プリエンプティブ有効 (デモの第 2 幕) なら毎回
             *   - そうでなくても、寝ていて起床時刻が来たタスクが
             *     いたら切り替える (起床駆動)。周期タスク (時計)
             *     は、相手が計算中でも 1 秒ごとに番が回る
             * 切り替わった先のタスクの文脈でこのハンドラに
             * 戻ってくることがあるので、帰る前に「今の」タスクの
             * sepc / sstatus を CSR に戻す */
            int due = sched_wake_due();
            if (preempt_enabled || due) {
                uint64_t e, s;
                schedule();
                sched_restore_trapstate(&e, &s);
                w_sepc(e);
                w_sstatus(s);
            }
        }
        /* ジョブのラウンドロビン (段3): ユーザーモードから
         * の割り込みでだけ走者を切り替える。本当にユーザー
         * モードから来たかは sstatus の SPP (bit8 = 前の
         * 特権モード) で判定する。from_user は入口の都合を
         * 伝えるだけで、カーネルタスクの割り込みがユーザー用
         * 入口 (trap_entry_user) を踏んだ場合と区別できない
         * ため、こちらを物差しにする */
        if (from_user && (r_sstatus() & (1ULL << 8)) == 0) {
            /* 入力回収と Ctrl-C 判定 (doc/signal-design.md)。
             * 計算中のプログラムは入力を取りに来ないので、
             * ここが検出の担い手になる (最大でタイマ刻み
             * 程度の遅れ)。通常文字はキューに保管され、
             * 入力待ちの読みはその場で回収するので、
             * 文字入力はもたつかない。シグナルで走者が
             * 切り替わったら、ラウンドロビンは次回へ回す */
            if (!signal_poll_input(frame)) {
                job_round_robin(frame);
            }
        }
        return;
    }

    if (is_interrupt) {
        kputs("trap: unexpected interrupt, code=");
        put_dec(code);
        kputc('\n');
        return;
    }

    /* ここから例外 */

    /* ホストブリッジ／仮想ディスプレイのプローブ読みが
     * access fault になった場合 (本物の QEMU virt で
     * デバイス不在)。不在と記録し、
     * 読み命令の次へ戻して起動を続ける (bridge.c)。
     * 命令長は先頭半ワードの下位 2 ビットで分かる
     * (11 でなければ圧縮命令で 2 バイト) */
    if (!from_user && (bridge_probe_fault(code, r_stval()) ||
                       display_probe_fault(code, r_stval()) ||
                       host_audio_probe_fault(code, r_stval()))) {
        uint64_t sepc = r_sepc();
        uint16_t insn = *(volatile uint16_t *)sepc;
        w_sepc(sepc + ((insn & 3) != 3 ? 2 : 4));
        return;
    }

    if (from_user && code == 8) {
        /* ユーザーモードからの ecall = システムコール */
        do_syscall(frame);
        return;
    }

    /* スタックの伸長 (demand paging): ユーザーの load / store が
     * スタック領域の未割り当てページに触れたら、ページを足して
     * 命令をそのままやり直させる。対象は load / store のフォルト
     * だけ (標準の 13/15、ドラフト仕様の 5/7)。実行のフォルトや
     * データ領域の未割り当ては違反として下へ流す */
    if (from_user &&
        (code == 13 || code == 15
#if BOARD_DRAFT_FAULT_CODES
         || code == 5 || code == 7
#endif
         ) &&
        vm_stack_grow(r_stval())) {
        return;
    }

    if (from_user) {
        /* ユーザープログラムの例外 (メモリ保護違反など):
         * そのプログラムだけを終わらせる。exec の子なら
         * 親に戻して exec の結果として -2 を返す */
        kputs("trap: user program fault scause=");
        put_hex(scause);
        kputs(" sepc=");
        put_hex(r_sepc());
        kputs(" stval=");
        put_hex(r_stval());
        kputc('\n');
        if ((r_sstatus() & (1ULL << 8)) == 0 && cur_runner != 0) {
            /* ジョブのフォルト: そのジョブだけを終わらせる
             * (障害の分離。SPP の判定はタイマ側と同じ理由) */
            job_finish(frame, (uint64_t)-2);
            return;
        }
        if (exec_depth > 0) {
            resume_parent(frame, (uint64_t)-2);
            return;
        }
        sig_level_cleanup(0, 0);
        gfx_fb_release_level(0);  /* 表示の持ち主なら返す (WM 段2) */
        jobs_kill_all();  /* 根が落ちたらジョブも全部終わらせる */
        clear_fds(fd_table);  /* 根の SD の締めとパイプ参照の解放 */
        user_exit_jump();  /* ここからは戻ってこない */
    }

    /* カーネル自身の例外: 原因と現場を表示して止める。
     * K210 のドラフト仕様ではページフォルトが独立番号を持たず、
     * 一般のアクセスフォルト (1/5/7) として届く */
    if (code == 12 || code == 13 || code == 15
#if BOARD_DRAFT_FAULT_CODES
        || code == 1 || code == 5 || code == 7
#endif
        ) {
        kputs("trap: page fault (code=");
        put_dec(code);
        kputs(") ");
    }
    kputs("trap: exception scause=");
    put_hex(scause);
    kputs(" sepc=");
    put_hex(r_sepc());
    kputs(" stval=");
    put_hex(r_stval());
    kputc('\n');
    /* 画面のあるボードでは、止まる前にクラッシュ表示も出す
     * (panic.h、doc/userland-design.md 決定 3 の例外) */
    board_panic_display(scause, r_sepc(), r_stval());
    for (;;) {
        asm volatile("wfi");
    }
}

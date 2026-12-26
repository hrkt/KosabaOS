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
#include "path.h"
#include "syscall.h"
#include "fd.h"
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

uint64_t arch_timer_next_deadline(void)
{
    return next_deadline;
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

/* syscall 番号・errno 定数は kernel/common/syscall.h へ分離済み */

/* ユーザーメモリの読み書きは uaccess.h (arch/<arch>/uaccess.c) へ分離済み */

/* FD・OFD・パイプ・ファイルロック・iov は kernel/common/fd.c へ分離済み */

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
int sig_take_pending_cur(void)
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
void console_putc(char c)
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
void pipe_wake(int idx, int for_write)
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
void lock_wake_entity(int ent_index)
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
int signal_poll_input(struct arch_trap_frame *frame)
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

/* オーディオ関連の実装は kernel/common/audio.c へ分離済み */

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

/* fd.c から呼ぶ走者状態フック (uproc.c 分離時にそちらへ移動) */
int uproc_cur_level(void)
{
    return cur_level();
}

int uproc_is_level_stuck(int level)
{
    if (cur_runner == 0) {
        return level <= exec_depth;
    }
    return level == cur_level() ||
           (fg_save.blocked &&
            fg_save.wait_job == cur_runner &&
            level <= exec_depth);
}

int uproc_pipe_wait_block(struct arch_trap_frame *frame, int idx, int is_write)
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


/* ロック待ちに入る (pipe_wait_block と同じ約束:
 * 1 = 走者を切り替えた、0 = 誰も走れないので
 * 呼び出し側のポーリングへ) */
int uproc_lock_wait_block(struct arch_trap_frame *frame, int ent_index)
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
int do_console_read(struct arch_trap_frame *frame, int is_read,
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
    case SYS_AUDIO_OPEN:
        audio_sys_open(frame, cur_level());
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
    case SYS_AUDIO_CLOCK:
        audio_sys_clock(frame);
        break;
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
        audio_on_fast_timer();
        sbi_set_timer(audio_timer_deadline(next_deadline));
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
        sbi_set_timer(audio_timer_deadline(next_deadline));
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

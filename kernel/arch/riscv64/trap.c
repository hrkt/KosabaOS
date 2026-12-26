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
#include "board.h"
#include "klog.h"
#include "proc.h"
#include "vm.h"
#include "fd.h"
#include "uproc.h"
#include "syscall.h"
#include "gfx.h"
#include "audio.h"
#include "traplog.h"    /* M シムのトラップ記録の drain (k210) */
#include "panic.h"      /* カーネル例外で止まるときの画面表示 */
#include "bridge.h"     /* ホストブリッジのプローブフォルト回復 */
#include "display.h"    /* 仮想ディスプレイのプローブフォルト回復 */
#include "host_audio.h" /* 仮想オーディオのプローブフォルト回復 */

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

void arch_icache_sync_all(void)
{
    asm volatile("fence.i" ::: "memory");
}

void arch_irq_enable_if_kernel(void)
{
    extern void trap_entry(void);
    uint64_t vec;
    asm volatile("csrr %0, stvec" : "=r"(vec));
    if (vec == (uint64_t)trap_entry) {
        asm volatile("csrs sstatus, 0x2");
    }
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
            uproc_on_timer_tick(frame);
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
        syscall_dispatch(frame);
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
        uproc_on_user_fault(frame, (r_sstatus() & (1ULL << 8)) == 0);
        return;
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

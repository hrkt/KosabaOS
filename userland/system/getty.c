/* getty.c -- コンソールの番人 (ユーザープログラム)。
 * doc/userland-design.md 決定 7 (段4)。
 *
 * カーネルが最初に起こすユーザープログラム。仕事は 2 つ:
 *   1. スタートアップ: 常駐プログラム (時計 clock と
 *      LCD 側の端末 vtcon) をジョブとして起こす (決定 5)。
 *      あわせて、SD に /etc/VTFRONT があればセッションの出力
 *      先を最初から「両方」にして、液晶を前面として Nish を
 *      起こす (VT 週末版 W3)。SD に /etc/OLEDCON があれば
 *      vtcon の代わりに oledcon を起こし、同じく行き先を
 *      「両方」にして OLED を前面とする (キューを drain する
 *      常駐は 1 つだけ、という約束のため)。行き先が両方ならシリアルも
 *      保守路として生き続ける。マーカーが無ければ従来どおり
 *      シリアルだけで、切替は Nish の vt builtin で行う
 *   2. シェル Nish を前面で exec し、終わるまで見届ける
 *
 * Nish の終わり方で振る舞いが変わる:
 *   - 正常終了 (exit): getty も一緒に終わり、カーネル
 *     コンソールへ落ちる (個人 OS の利便性のため当面は
 *     この形。ジョブは根の終了と一緒に片付けられる)
 *   - フォルト (-2): Nish だけを起こし直す。常駐ジョブは
 *     生き残る。3 回続けて落ちたら諦めてカーネル
 *     コンソールへ落ちる
 * 将来、必要が出てきたら「正常終了でも起こし直す」形
 * (Unix の getty) へ変える余地を残す。
 *
 * 初期環境 (環境変数段0、doc/env-design.md): カーネルから
 * 受け取った固定の初期環境を、出力先に合わせて TERM だけ
 * 分けて常駐と Nish へ明示的に渡す。シリアルと LCD は
 * ANSI 前提で vt100、OLED は 21 桁 x 8 行で vt100 の
 * 全画面前提が合わないため dumb とする (ESC の解釈自体は
 * screen.c が行うが、大きさを名乗らない側に倒す)。
 * PATH は Nish の固定検索順 (cwd → /bin → /usr/bin →
 * /mnt/sd) をそのまま写した値で、検索の環境化は段2。
 * SHELL は実在する /bin/nish。COLUMNS / TZ / USER /
 * LOGNAME は置かない (理由は env-design.md 2.6)。
 * Nish がフォルトで起こし直されると、変更分は消えて
 * この初期環境に戻る。
 */

#define SYS_PUTC 1
#define SYS_EXIT 3
#define SYS_OPEN 4
#define SYS_CLOSE 6
#define SYS_EXEC 8
#define SYS_JOB_RUN 20
#define SYS_SLEEP_MS 34
#define SYS_KLOG_WRITE 36
#define SYS_CONSOLE_SET_OUT 54

static long syscall3(long num, long a0, long a1, long a2)
{
    register long r0 asm("a0") = a0;
    register long r1 asm("a1") = a1;
    register long r2 asm("a2") = a2;
    register long r7 asm("a7") = num;
    asm volatile("ecall"
                 : "+r"(r0)
                 : "r"(r1), "r"(r2), "r"(r7)
                 : "memory");
    return r0;
}

static void putc_(char c) { syscall3(SYS_PUTC, c, 0, 0); }

static void puts_(const char *s)
{
    while (*s != '\0') {
        putc_(*s);
        s++;
    }
}

/* 起動・診断の行はコンソールに出さず、カーネルログへ
 * (klog_write、36)。プロンプトの前後に割り込ませない
 * ためで、dmesg では追える。異常は従来どおり puts_ で
 * コンソールへ出す */
static void log_(const char *s)
{
    long n = 0;
    while (s[n] != '\0') {
        n++;
    }
    syscall3(SYS_KLOG_WRITE, (long)s, n, 0);
}

static void exit_(long status)
{
    syscall3(SYS_EXIT, status, 0, 0);
    for (;;) {
    }
}

/* 固定の初期環境。TERM だけ出力先で分ける (上の説明) */
static const char *const env_vt100[] = {
    "PATH=.:/bin:/usr/bin:/mnt/sd",
    "HOME=/",
    "SHELL=/bin/nish",
    "TERM=vt100",
    "LANG=C.UTF-8",
    "TMPDIR=/tmp",
    "PWD=/",
    0,
};
static const char *const env_oled[] = {
    "PATH=.:/bin:/usr/bin:/mnt/sd",
    "HOME=/",
    "SHELL=/bin/nish",
    "TERM=dumb",
    "LANG=C.UTF-8",
    "TMPDIR=/tmp",
    "PWD=/",
    0,
};

__attribute__((section(".text.start")))
void _start(void)
{
    int faults = 0;
    int oled_front = 0;
    const char *const *env = env_vt100;

    log_("getty: start\n");
    /* コンソールのキューを drain する常駐は 1 つだけ。
     * /etc/OLEDCON があれば OLED 側 (oledcon) を、
     * 無ければ LCD 側 (vtcon) を起こす */
    {
        long fd = syscall3(SYS_OPEN, (long)"/etc/OLEDCON", 0, 0);
        if (fd >= 0) {
            syscall3(SYS_CLOSE, fd, 0, 0);
            oled_front = 1;
            env = env_oled;
        }
    }
    /* スタートアップ (決定 5)。時計とコンソールクライアント */
    syscall3(SYS_JOB_RUN, (long)"/sbin/clock", (long)"clock",
             (long)env);
    if (oled_front) {
        syscall3(SYS_JOB_RUN, (long)"/sbin/oledcon",
                 (long)"oledcon", (long)env);
        syscall3(SYS_CONSOLE_SET_OUT, 2, 0, 0);
        log_("getty: oled front (/etc/OLEDCON)\n");
    } else {
        syscall3(SYS_JOB_RUN, (long)"/sbin/vtcon",
                 (long)"vtcon", (long)env);
        /* W3: マーカーがあれば液晶を前面にしてから
         * Nish を起こす */
        long fd = syscall3(SYS_OPEN, (long)"/etc/VTFRONT", 0, 0);
        if (fd >= 0) {
            syscall3(SYS_CLOSE, fd, 0, 0);
            syscall3(SYS_CONSOLE_SET_OUT, 2, 0, 0);
            log_("getty: lcd front (/etc/VTFRONT)\n");
        }
    }
    /* 常駐ジョブの初期化 (帯の窓の確保、見回りの開始) が
     * 済んでから Nish を起こす。前面の sleep は実行可能な
     * ジョブへ番を渡すので、この間に常駐は最初の待ちへ
     * 入る。プロンプトが出た時点で起動が揃っている形に
     * なり、窓の配置やジョブ番号が後からずれない */
    syscall3(SYS_SLEEP_MS, 50, 0, 0);
    for (;;) {
        long r = syscall3(SYS_EXEC, (long)"/bin/nish",
                          (long)"nish", (long)env);
        if (r == -2) {
            /* Nish がフォルトで落ちた: 起こし直す */
            faults++;
            if (faults >= 3) {
                puts_("getty: nish keeps faulting, giving up\n");
                exit_(1);
            }
            puts_("getty: nish faulted, restarting\n");
            syscall3(SYS_SLEEP_MS, 500, 0, 0);
            continue;
        }
        if (r < 0) {
            puts_("getty: cannot start nish\n");
            exit_(1);
        }
        /* 正常終了: getty も終わってカーネルコンソールへ */
        exit_(r);
    }
}

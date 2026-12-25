/* sigtest.c -- シグナル (doc/signal-design.md) の検証用
 * ユーザープログラム (test.sh シナリオ BT)。
 *
 *   sigtest spin    計算し続ける。Ctrl-C で止まるはず
 *   sigtest sleep   sleep_ms で寝る。Ctrl-C で止まるはず
 *   sigtest catch   SIGINT を捕捉し、getc の EINTR (-4) で
 *                   気づいて "sigtest eintr" と出して終わる
 *   sigtest ignore  SIGINT を無視して計算し続ける。
 *                   nikill -TERM で止まるはず
 *   sigtest raw     console_mode を raw にして 1 文字読む。
 *                   Ctrl-C が文字 3 として届くはず
 *   sigtest audio   audio_open して計算し続ける。Ctrl-C で
 *                   止まった後、もう一度開けるはず
 *                   (所有者の強制後始末)
 *   sigtest audio2  audio_open してすぐ閉じる。開けたら
 *                   "sigtest audio ok" と出す
 *   sigtest pid     自分の PID と親 PID を出して終わる
 *                   (getpid 83 の確認)
 *   sigtest selfterm 自分へ kill (84) で SIGTERM を送る。
 *                   ステータス -115 で終わるはず
 *   sigtest mask    sig_mask (85) の自己完結確認。全ビット
 *                   BLOCK しても old / 問い合わせには INT と
 *                   TERM のビットだけが現れ (KILL は現れない)、
 *                   自分宛ての INT / TERM は保留になって
 *                   生き残り、不正な how は -1。最後に INT を
 *                   UNBLOCK した所で既定動作により -102 で
 *                   終わるはず ("mask survived" は出ない)
 *   sigtest maskterm TERM だけ止めて自分へ送り、SETMASK 0 で
 *                   解除した所で -115 で終わるはず
 *   sigtest maskcatch INT を捕捉して止め、自分へ送っても
 *                   保留確認は 0、sleep_ms は -4 にならず 0 で
 *                   戻り、解除後の保留確認が 1 になるはず
 *   sigtest maskkill 全ビット止めても SIGKILL はすり抜け、
 *                   -109 で終わるはず
 *   sigtest maskwait INT を止めて寝る。Ctrl-C が来ても
 *                   sleep は -4 にならず、起きた後の UNBLOCK
 *                   で -102 で終わるはず (シナリオ CK)
 *   sigtest maskexec TERM を止めて自分を exec する。子
 *                   (maskquery) の問い合わせに TERM の
 *                   ビットが見えるはず (マスクの継承)
 */

#define SYS_PUTC 1
#define SYS_GETC 2
#define SYS_EXIT 3
#define SYS_SLEEP_MS 34
#define SYS_AUDIO_OPEN 40
#define SYS_AUDIO_WRITE 41
#define SYS_AUDIO_CLOSE 42
#define SYS_SIG_DISPOSITION 28
#define SYS_CONSOLE_MODE 29
#define SYS_GETPID 83
#define SYS_KILL 84
#define SYS_SIG_MASK 85
#define SYS_EXEC 8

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

static void put_dec_(long v)
{
    char buf[20];
    int n = 0;
    if (v < 0) {
        putc_('-');
        v = -v;
    }
    if (v == 0) {
        putc_('0');
        return;
    }
    while (v > 0) {
        buf[n++] = (char)('0' + (v % 10));
        v /= 10;
    }
    while (n > 0) {
        putc_(buf[--n]);
    }
}

static int streq_(const char *a, const char *b)
{
    while (*a != '\0' && *a == *b) {
        a++;
        b++;
    }
    return *a == *b;
}

static void spin_forever(void)
{
    volatile unsigned long x = 0;
    for (;;) {
        x++;
    }
}

__attribute__((section(".text.start")))
void _start(int argc, char **argv)
{
    const char *mode = argc > 1 ? argv[1] : "";

    if (streq_(mode, "spin")) {
        puts_("sigtest spin ready\n");
        spin_forever();
    } else if (streq_(mode, "sleep")) {
        long r;
        puts_("sigtest sleep ready\n");
        r = syscall3(SYS_SLEEP_MS, 60000, 0, 0);
        puts_("sigtest sleep returned ");
        put_dec_(r);
        putc_('\n');
    } else if (streq_(mode, "catch")) {
        long r;
        syscall3(SYS_SIG_DISPOSITION, 2, 2, 0);  /* SIGINT 捕捉 */
        puts_("sigtest catch ready\n");
        r = syscall3(SYS_GETC, 0, 0, 0);
        if (r == -4) {
            puts_("sigtest eintr\n");
        } else {
            puts_("sigtest got ");
            put_dec_(r);
            putc_('\n');
        }
    } else if (streq_(mode, "ignore")) {
        syscall3(SYS_SIG_DISPOSITION, 2, 1, 0);  /* SIGINT 無視 */
        puts_("sigtest ignore ready\n");
        spin_forever();
    } else if (streq_(mode, "raw")) {
        long r;
        syscall3(SYS_CONSOLE_MODE, 1, 0, 0);  /* raw */
        puts_("sigtest raw ready\n");
        r = syscall3(SYS_GETC, 0, 0, 0);
        puts_("sigtest raw got ");
        put_dec_(r);
        putc_('\n');
    } else if (streq_(mode, "audio")) {
        static const unsigned char silence[256];
        long r = syscall3(SYS_AUDIO_OPEN, 44100, 1, 0);
        puts_("sigtest audio open ");
        put_dec_(r);
        putc_('\n');
        syscall3(SYS_AUDIO_WRITE, (long)silence, sizeof(silence), 0);
        puts_("sigtest audio ready\n");
        spin_forever();
    } else if (streq_(mode, "audio2")) {
        long r = syscall3(SYS_AUDIO_OPEN, 44100, 1, 0);
        if (r == 0) {
            puts_("sigtest audio ok\n");
            syscall3(SYS_AUDIO_CLOSE, 0, 0, 0);
        } else {
            puts_("sigtest audio busy ");
            put_dec_(r);
            putc_('\n');
        }
    } else if (streq_(mode, "pid")) {
        puts_("sigtest pid=");
        put_dec_(syscall3(SYS_GETPID, 0, 0, 0));
        puts_(" ppid=");
        put_dec_(syscall3(SYS_GETPID, 1, 0, 0));
        putc_('\n');
    } else if (streq_(mode, "selfterm")) {
        long me = syscall3(SYS_GETPID, 0, 0, 0);
        puts_("sigtest selfterm pid=");
        put_dec_(me);
        putc_('\n');
        syscall3(SYS_KILL, me, 15, 0);  /* SIGTERM、自分宛て */
        puts_("sigtest selfterm survived\n");
    } else if (streq_(mode, "mask")) {
        long me = syscall3(SYS_GETPID, 0, 0, 0);
        /* 全ビット BLOCK (sigfillset 相当)。old は 0 */
        puts_("sigtest mask old=");
        put_dec_(syscall3(SYS_SIG_MASK, 0, -1, 0));
        putc_('\n');
        /* 問い合わせ: INT (1<<2) と TERM (1<<15) だけ。
         * KILL (1<<9) は現れない */
        puts_("sigtest mask query=");
        put_dec_(syscall3(SYS_SIG_MASK, -1, 0, 0));
        putc_('\n');
        syscall3(SYS_KILL, me, 2, 0);   /* SIGINT、自分宛て */
        syscall3(SYS_KILL, me, 15, 0);  /* SIGTERM、自分宛て */
        puts_("sigtest mask pending=");
        put_dec_(syscall3(SYS_SIG_DISPOSITION, 2, 3, 0));
        putc_('\n');
        puts_("sigtest mask badhow=");
        put_dec_(syscall3(SYS_SIG_MASK, 3, 0, 0));
        putc_('\n');
        puts_("sigtest mask alive\n");
        /* INT を解除した所で既定動作により終わるはず */
        syscall3(SYS_SIG_MASK, 1, 1 << 2, 0);
        puts_("sigtest mask survived\n");
    } else if (streq_(mode, "maskterm")) {
        long me = syscall3(SYS_GETPID, 0, 0, 0);
        syscall3(SYS_SIG_MASK, 0, 1 << 15, 0);
        syscall3(SYS_KILL, me, 15, 0);
        puts_("sigtest maskterm alive\n");
        syscall3(SYS_SIG_MASK, 2, 0, 0);  /* SETMASK 0 */
        puts_("sigtest maskterm survived\n");
    } else if (streq_(mode, "maskcatch")) {
        long me = syscall3(SYS_GETPID, 0, 0, 0);
        syscall3(SYS_SIG_DISPOSITION, 2, 2, 0);  /* INT 捕捉 */
        syscall3(SYS_SIG_MASK, 0, 1 << 2, 0);
        syscall3(SYS_KILL, me, 2, 0);
        puts_("sigtest maskcatch pending=");
        put_dec_(syscall3(SYS_SIG_DISPOSITION, 2, 3, 0));
        putc_('\n');
        puts_("sigtest maskcatch sleep=");
        put_dec_(syscall3(SYS_SLEEP_MS, 200, 0, 0));
        putc_('\n');
        syscall3(SYS_SIG_MASK, 1, 1 << 2, 0);  /* 解除 */
        puts_("sigtest maskcatch delivered=");
        put_dec_(syscall3(SYS_SIG_DISPOSITION, 2, 3, 0));
        putc_('\n');
    } else if (streq_(mode, "maskkill")) {
        long me = syscall3(SYS_GETPID, 0, 0, 0);
        syscall3(SYS_SIG_MASK, 0, -1, 0);
        puts_("sigtest maskkill ready\n");
        syscall3(SYS_KILL, me, 9, 0);  /* SIGKILL は止まらない */
        puts_("sigtest maskkill survived\n");
    } else if (streq_(mode, "maskwait")) {
        long r;
        syscall3(SYS_SIG_MASK, 0, 1 << 2, 0);
        puts_("sigtest maskwait ready\n");
        r = syscall3(SYS_SLEEP_MS, 3000, 0, 0);
        puts_("sigtest maskwait woke ");
        put_dec_(r);
        putc_('\n');
        syscall3(SYS_SIG_MASK, 1, 1 << 2, 0);
        puts_("sigtest maskwait survived\n");
    } else if (streq_(mode, "maskexec")) {
        long r;
        syscall3(SYS_SIG_MASK, 0, 1 << 15, 0);
        r = syscall3(SYS_EXEC, (long)"/test/sigtest",
                     (long)"sigtest maskquery", 0);
        puts_("sigtest maskexec returned ");
        put_dec_(r);
        putc_('\n');
    } else if (streq_(mode, "maskquery")) {
        puts_("sigtest maskquery ");
        put_dec_(syscall3(SYS_SIG_MASK, -1, 0, 0));
        putc_('\n');
    } else {
        puts_("usage: sigtest spin|sleep|catch|ignore|raw|audio|audio2|pid|selfterm|mask|maskterm|maskcatch|maskkill|maskwait|maskexec\n");
    }
    syscall3(SYS_EXIT, 0, 0, 0);
}

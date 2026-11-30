/* ptr.c -- ポインタイベント (syscall 57) の確認用プログラム
 * (doc/wm-design.md 段1)
 *
 *   run ptr.elf
 *     イベントが来るたびに "ptr: move <x> <y>" /
 *     "ptr: btn <buttons> <x> <y>" と出す。q で終わる。
 *
 * マウスのバイト列は UART のデバイスフレームで入り、
 * カーネルがキーボード文字と振り分けてキューに積む。
 * このプログラムはキューを読む側の最小の客。
 */

#define SYS_PUTC 1
#define SYS_GETC 2
#define SYS_EXIT 3
#define SYS_SLEEP_MS 34
#define SYS_INPUT_EVENT 57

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

    if (v == 0) {
        putc_('0');
        return;
    }
    if (v < 0) {
        putc_('-');
        v = -v;
    }
    while (v > 0) {
        buf[n++] = (char)('0' + (v % 10));
        v /= 10;
    }
    while (n > 0)
        putc_(buf[--n]);
}

void _start(int argc, char **argv)
{
    int ev[4];
    (void)argc;
    (void)argv;

    puts_("ptr: start (q to quit)\n");
    for (;;) {
        long c = syscall3(SYS_GETC, 0, 1, 0);  /* 1ms だけ待つ */
        if (c == 'q')
            break;
        while (syscall3(SYS_INPUT_EVENT, (long)ev, 0, 0) == 1) {
            if (ev[0] == 1) {
                puts_("ptr: move ");
                put_dec_(ev[1]);
                putc_(' ');
                put_dec_(ev[2]);
                putc_('\n');
            } else if (ev[0] == 2) {
                puts_("ptr: btn ");
                put_dec_(ev[3]);
                putc_(' ');
                put_dec_(ev[1]);
                putc_(' ');
                put_dec_(ev[2]);
                putc_('\n');
            }
        }
        syscall3(SYS_SLEEP_MS, 10, 0, 0);
    }
    puts_("ptr: done\n");
    syscall3(SYS_EXIT, 0, 0, 0);
}

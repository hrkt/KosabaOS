/* uname.c -- カーネルのバージョンを出す小さいコマンド
 *
 *   run uname
 *     KosabaOS <番号> (<ハッシュ>) と 1 行出す。番号は
 *     リポジトリ直下の VERSION ファイルが正本、ハッシュは
 *     ビルド時の git の短いハッシュ (汚れていれば
 *     -dirty 付き) で、kernel_version syscall (35) で
 *     カーネルから読む。ブートログの version: 行と
 *     同じ文字列なので、起動後に「いまのカーネルは
 *     どの版か」を確かめるための口。
 *
 * シェル組み込みにしないのは、uname のように小さい
 * コマンドは別プログラムの方が素直なため (ユーザーの
 * 指示、2026-12-14)。引数は取らない。
 */

#define SYS_PUTC 1
#define SYS_EXIT 3
#define SYS_KERNEL_VERSION 35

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

static void puts_(const char *s)
{
    while (*s != '\0') {
        syscall3(SYS_PUTC, *s, 0, 0);
        s++;
    }
}

void _start(int argc, char **argv)
{
    char buf[64];
    long n;

    (void)argc;
    (void)argv;
    n = syscall3(SYS_KERNEL_VERSION, (long)buf, sizeof(buf), 0);
    if (n <= 0) {
        /* 古いカーネル (syscall 35 が無い) では -1 が返る。
         * そのこと自体が版の手がかりになるよう明示する */
        puts_("KosabaOS unknown (no kernel_version syscall)\n");
        syscall3(SYS_EXIT, 1, 0, 0);
    }
    buf[sizeof(buf) - 1] = '\0';
    puts_("KosabaOS ");
    puts_(buf);
    puts_("\n");
    syscall3(SYS_EXIT, 0, 0, 0);
}

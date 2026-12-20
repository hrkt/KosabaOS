/* envold.c -- 古い入口の互換確認用ユーザープログラム
 * (環境変数段0、doc/env-design.md 2.1)
 *
 * 入口は環境変数より前の形 _start(int argc, char **argv)
 * で、a2 = envp を読まない。新しいカーネルでもそのまま
 * 動き、exec の a2 に 0 を渡して子を起動すると、子の
 * envtest に呼び出し元 (このプログラム) の起動時環境が
 * 引き継がれることを確かめる。test.sh シナリオ CE が
 * "envold ok" と子の envget 行で判定する。
 */

#define SYS_EXIT 3
#define SYS_WRITE 10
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

static void put_str(const char *s)
{
    long n = 0;
    while (s[n] != '\0') {
        n++;
    }
    syscall3(SYS_WRITE, 1, (long)s, n);
}

__attribute__((section(".text.start")))
void _start(int argc, char **argv)
{
    long r;
    (void)argc;
    (void)argv;
    put_str("envold start\n");
    /* a2 = 0 の旧い呼び方。子には起動時環境が引き継がれる */
    r = syscall3(SYS_EXEC, (long)"/test/envtest",
                 (long)"envtest get MARKER", 0);
    if (r == 0) {
        put_str("envold ok\n");
    } else {
        put_str("envold FAIL\n");
    }
    syscall3(SYS_EXIT, r == 0 ? 0 : 1, 0, 0);
    for (;;) {
    }
}

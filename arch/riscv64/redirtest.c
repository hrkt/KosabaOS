/* redirtest.c -- Nish のリダイレクト検証用ユーザープログラム
 * (doc/stderr-design.md 段2)
 *
 *   run redirtest.elf
 *     fd 1 へ "redir-out"、fd 2 へ "redir-err" を 1 行ずつ
 *     出して終わる。リダイレクトの有無で、どちらが
 *     コンソールに出てどちらがファイルへ入るかを見る
 *   run redirtest.elf in
 *     上に加えて、fd 0 から 1 行読んで
 *     "redir-in: <行>" を fd 1 へ出す (< の検証用)
 *
 * test.sh シナリオ BB が、コンソール側のマーカーと
 * cat で読み戻したファイル内容の両方で判定する
 */

#define SYS_EXIT 3
#define SYS_READ 5
#define SYS_WRITE 10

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

static void write_str(long fd, const char *s)
{
    long n = 0;
    while (s[n] != '\0') {
        n++;
    }
    syscall3(SYS_WRITE, fd, (long)s, n);
}

static int streq(const char *a, const char *b)
{
    long i = 0;
    while (a[i] != '\0' && b[i] != '\0') {
        if (a[i] != b[i]) {
            return 0;
        }
        i++;
    }
    return a[i] == b[i];
}

void _start(int argc, char **argv)
{
    write_str(1, "redir-out\n");
    write_str(2, "redir-err\n");

    if (argc >= 2 && streq(argv[1], "in")) {
        char buf[64];
        long n = 0;
        /* fd 0 から改行か終端まで 1 行読む */
        while (n < (long)sizeof(buf) - 1) {
            char c;
            long r = syscall3(SYS_READ, 0, (long)&c, 1);
            if (r <= 0 || c == '\n') {
                break;
            }
            buf[n++] = c;
        }
        buf[n] = '\0';
        write_str(1, "redir-in: ");
        write_str(1, buf);
        write_str(1, "\n");
    }
    syscall3(SYS_EXIT, 0, 0, 0);
}

/* devtest.c -- /dev デバイスファイル段1の検証用
 * ユーザープログラム (doc/dev-design.md 段1)
 *
 *   run devtest
 *     /dev/zero の読み (0 の列、fd_kind = 3)、/dev/null の
 *     両用 open (read = 終端、write = 捨ててバイト数)、
 *     /dev/console のアクセス方式と fd_kind (読み専用 = 1、
 *     書き専用 = 2、両用 = 3)、逆向き操作の -1、通常
 *     ファイルへの書き専用 open の -1、/dev 配下への
 *     create / mkdir / unlink / rmdir / chmod の -1、
 *     デバイス fd への lseek の -1 を確かめ、全部通れば
 *     "devtest ok" を出す
 *
 * test.sh シナリオ BM がこのマーカーと、Nish 側の
 * ls /dev やリダイレクトの見え方で判定する
 */

#define SYS_EXIT 3
#define SYS_OPEN 4
#define SYS_READ 5
#define SYS_CLOSE 6
#define SYS_CREATE 9
#define SYS_WRITE 10
#define SYS_UNLINK 12
#define SYS_MKDIR 13
#define SYS_RMDIR 14
#define SYS_LSEEK 17
#define SYS_FD_KIND 19
#define SYS_CHMOD 60
#define SYS_FILE_MODE 61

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

static void write_str(const char *s)
{
    long n = 0;
    while (s[n] != '\0') {
        n++;
    }
    syscall3(SYS_WRITE, 1, (long)s, n);
}

static int fails;

static void check(int cond, const char *what)
{
    if (!cond) {
        write_str("devtest FAIL: ");
        write_str(what);
        write_str("\n");
        fails++;
    }
}

void _start(int argc, char **argv)
{
    char buf[32];
    long fd, n, i;
    (void)argc;
    (void)argv;
    fails = 0;

    /* /dev/zero: 有限に読んで 0 の列であること */
    fd = syscall3(SYS_OPEN, (long)"/dev/zero", 0, 0);
    check(fd >= 3, "open zero");
    check(syscall3(SYS_FD_KIND, fd, 0, 0) == 3, "zero fd_kind");
    for (i = 0; i < 32; i++) {
        buf[i] = 0x55;
    }
    n = syscall3(SYS_READ, fd, (long)buf, 16);
    check(n == 16, "zero read count");
    for (i = 0; i < 16; i++) {
        if (buf[i] != 0) {
            check(0, "zero read bytes");
            break;
        }
    }
    check(syscall3(SYS_WRITE, fd, (long)"x", 1) == -1,
          "zero read-only write");
    check(syscall3(SYS_LSEEK, fd, 0, 0) == -1, "zero lseek");
    syscall3(SYS_CLOSE, fd, 0, 0);

    /* /dev/null: 両用で開けて、read は終端、write は捨てる */
    fd = syscall3(SYS_OPEN, (long)"/dev/null", 2, 0);
    check(fd >= 3, "open null both");
    check(syscall3(SYS_FD_KIND, fd, 0, 0) == 3, "null fd_kind");
    check(syscall3(SYS_READ, fd, (long)buf, 8) == 0, "null read eof");
    check(syscall3(SYS_WRITE, fd, (long)"abc", 3) == 3,
          "null write count");
    syscall3(SYS_CLOSE, fd, 0, 0);

    /* /dev/console: アクセス方式で fd_kind が変わり、
     * 逆向き操作は -1 (実際に読むと入力待ちになるので
     * 読み側の成功系はここでは試さない) */
    fd = syscall3(SYS_OPEN, (long)"/dev/console", 1, 0);
    check(fd >= 3, "open console write");
    check(syscall3(SYS_FD_KIND, fd, 0, 0) == 2,
          "console write fd_kind");
    check(syscall3(SYS_READ, fd, (long)buf, 1) == -1,
          "console write-only read");
    check(syscall3(SYS_WRITE, fd, (long)"devtest console\n", 16) == 16,
          "console write");
    syscall3(SYS_CLOSE, fd, 0, 0);

    fd = syscall3(SYS_OPEN, (long)"/dev/console", 0, 0);
    check(fd >= 3, "open console read");
    check(syscall3(SYS_FD_KIND, fd, 0, 0) == 1,
          "console read fd_kind");
    check(syscall3(SYS_WRITE, fd, (long)"x", 1) == -1,
          "console read-only write");
    syscall3(SYS_CLOSE, fd, 0, 0);

    fd = syscall3(SYS_OPEN, (long)"/dev/console", 2, 0);
    check(fd >= 3, "open console both");
    check(syscall3(SYS_FD_KIND, fd, 0, 0) == 3,
          "console both fd_kind");
    syscall3(SYS_CLOSE, fd, 0, 0);

    /* アクセス方式の不正と、通常ファイルへの書き専用 open */
    check(syscall3(SYS_OPEN, (long)"/dev/null", 3, 0) == -1,
          "open bad access");
    check(syscall3(SYS_OPEN, (long)"/hello.txt", 1, 0) == -1,
          "open file write-only");
    check(syscall3(SYS_OPEN, (long)"/dev", 0, 0) == -1,
          "open dev dir");
    check(syscall3(SYS_OPEN, (long)"/dev/nope", 0, 0) == -1,
          "open dev missing");

    /* モードの合成 */
    check(syscall3(SYS_FILE_MODE, (long)"/dev", 0, 0) == 0755,
          "mode dev");
    check(syscall3(SYS_FILE_MODE, (long)"/dev/null", 0, 0) == 0666,
          "mode null");
    check(syscall3(SYS_FILE_MODE, (long)"/dev/nope", 0, 0) == -1,
          "mode dev missing");

    /* 予約名の保護 */
    check(syscall3(SYS_CREATE, (long)"/dev/null", 0, 0) == -1,
          "create dev");
    check(syscall3(SYS_MKDIR, (long)"/dev/x", 0, 0) == -1,
          "mkdir dev");
    check(syscall3(SYS_MKDIR, (long)"/dev", 0, 0) == -1,
          "mkdir dev itself");
    check(syscall3(SYS_UNLINK, (long)"/dev/null", 0, 0) == -1,
          "unlink dev");
    check(syscall3(SYS_RMDIR, (long)"/dev", 0, 0) == -1,
          "rmdir dev");
    check(syscall3(SYS_CHMOD, (long)"/dev/null", 0755, 0) == -1,
          "chmod dev");

    if (fails == 0) {
        write_str("devtest ok\n");
    }
    syscall3(SYS_EXIT, fails == 0 ? 0 : 1, 0, 0);
}

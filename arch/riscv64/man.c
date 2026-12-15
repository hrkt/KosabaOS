/* man.c -- マニュアルページを表示する小さいコマンド
 *
 *   man <name>
 *     /usr/share/man/<name>.md をそのまま表示する。
 *     旧形式の <name>.txt しか無いときはそちらを表示する
 *     (.md 優先。既存の SD カードの旧ページが、ページ側を
 *     入れ替えなくてもそのまま読めるようにするため)。
 *     ページは Markdown 書式だが表示はプレーンテキストで、
 *     端末で読んでも崩れない書き方に揃える。ディスク側 rootfs に
 *     置く (doc/rootfs-design.md 段1)。man 自体も
 *     ディスク側 (/usr/bin/man) に置くので、RAM FS の
 *     ファイル枠も arena も使わない。ディスクが無いときは
 *     Nish の help が残る、という割り切り。
 *
 * 名前は英数字と '-' '_' だけを受け付け、大文字は小文字に
 * 直して探す。'/' や '.' を含む名前を弾くのは、ページの
 * 置き場所の外を指させないため。
 */

#define SYS_EXIT 3
#define SYS_OPEN 4
#define SYS_READ 5
#define SYS_CLOSE 6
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

static void puts_fd(long fd, const char *s)
{
    long n = 0;
    while (s[n] != '\0') {
        n++;
    }
    syscall3(SYS_WRITE, fd, (long)s, n);
}

static void exit_(long status)
{
    syscall3(SYS_EXIT, status, 0, 0);
    for (;;) {
    }
}

__attribute__((section(".text.start")))
void _start(int argc, char **argv)
{
    static unsigned char buf[512];
    char path[64];
    const char *prefix = "/usr/share/man/";
    const char *suffix = ".md";
    int i, n = 0, base;
    long fd, r;

    if (argc < 2) {
        puts_fd(2, "usage: man <name>\n");
        exit_(2);
    }
    for (i = 0; prefix[i] != '\0'; i++) {
        path[n++] = prefix[i];
    }
    for (i = 0; argv[1][i] != '\0'; i++) {
        char c = argv[1][i];
        if (c >= 'A' && c <= 'Z') {
            c = (char)(c - 'A' + 'a');
        }
        if (!((c >= 'a' && c <= 'z') ||
              (c >= '0' && c <= '9') || c == '-' || c == '_') ||
            n >= (int)sizeof(path) - 6) {
            puts_fd(2, "man: no manual entry for ");
            puts_fd(2, argv[1]);
            puts_fd(2, "\n");
            exit_(1);
        }
        path[n++] = c;
    }
    if (i == 0) {
        puts_fd(2, "usage: man <name>\n");
        exit_(2);
    }
    base = n;
    for (i = 0; suffix[i] != '\0'; i++) {
        path[n++] = suffix[i];
    }
    path[n] = '\0';

    fd = syscall3(SYS_OPEN, (long)path, 0, 0);
    if (fd < 0) {
        /* 旧形式 .txt へのフォールバック (.md が優先)。
         * 拡張子だけ差し替えて開き直す */
        const char *old_suffix = ".txt";
        n = base;
        for (i = 0; old_suffix[i] != '\0'; i++) {
            path[n++] = old_suffix[i];
        }
        path[n] = '\0';
        fd = syscall3(SYS_OPEN, (long)path, 0, 0);
    }
    if (fd < 0) {
        puts_fd(2, "man: no manual entry for ");
        puts_fd(2, argv[1]);
        puts_fd(2, "\n");
        exit_(1);
    }
    for (;;) {
        long done = 0;
        r = syscall3(SYS_READ, fd, (long)buf, sizeof(buf));
        if (r < 0) {
            puts_fd(2, "man: read failed\n");
            exit_(1);
        }
        if (r == 0) {
            break;
        }
        while (done < r) {
            long w = syscall3(SYS_WRITE, 1, (long)(buf + done),
                              r - done);
            if (w <= 0) {
                exit_(1);
            }
            done += w;
        }
    }
    syscall3(SYS_CLOSE, fd, 0, 0);
    exit_(0);
}

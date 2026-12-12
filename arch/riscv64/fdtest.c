/* fdtest.c -- 標準 fd (0/1/2) と dup2 / fd_kind の検証用
 * ユーザープログラム (doc/stderr-design.md 段1)
 *
 *   run fdtest.elf
 *     1. fd_kind: 0 = コンソール入力 (1)、1/2 = コンソール
 *        出力 (2)、未使用と範囲外は -1
 *     2. write(2) がコンソールに出る ("fdtest stderr ok")
 *     3. open / create の割り当ては 3 番から
 *     4. dup2 で fd 1 をファイルへ向けると write(1) と
 *        putc がファイルへ行き、write(2) はコンソールに
 *        残る ("fdtest redirect ok")。戻して読み戻して
 *        内容を確認する
 *     5. fd 1 をファイルへ向けたまま自分自身を exec すると、
 *        子の write(1) がファイルへ入る (引き継ぎ)。
 *        子の write(2) はコンソール ("fdtest child stderr")。
 *        子では fd 3 以降が空なことも確認する
 *     6. dup2 で fd 0 をファイルへ向けると getc が
 *        ファイルから読む
 *     7. エラー系: dup2 の不正な fd、コンソール fd への
 *        lseek、向きの違う read/write は -1
 *     8. 最後に read(0) で 1 行受け取り、write(2) で
 *        "fdtest stdin: <行>" と出す (test.sh が "ping" を
 *        送る)
 *     全部 OK なら "fdtest ok" と出してステータス 0。
 *     駄目なら "fdtest FAIL: 理由" で 10 番台のコードで
 *     終わる (子モードは 20 番台)。test.sh シナリオ BA が
 *     マーカーの順序と FAIL の不在で判定する
 *
 *   run fdtest.elf child   (5 の子モード。直接は使わない)
 */

#define SYS_PUTC 1
#define SYS_GETC 2
#define SYS_EXIT 3
#define SYS_OPEN 4
#define SYS_READ 5
#define SYS_CLOSE 6
#define SYS_EXEC 8
#define SYS_CREATE 9
#define SYS_WRITE 10
#define SYS_UNLINK 12
#define SYS_LSEEK 17
#define SYS_DUP2 18
#define SYS_FD_KIND 19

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

/* 標準エラー (fd 2) へ書く。fd 1 がファイルへ向いている
 * 間もコンソールに出ることを見るための口 */
static void eputs_(const char *s)
{
    long n = 0;
    while (s[n] != '\0') {
        n++;
    }
    syscall3(SYS_WRITE, 2, (long)s, n);
}

static long slen(const char *s)
{
    long n = 0;
    while (s[n] != '\0') {
        n++;
    }
    return n;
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

static int fail_code;

static int fail(const char *why)
{
    eputs_("fdtest FAIL: ");
    eputs_(why);
    eputs_("\n");
    return fail_code;
}

/* ファイルを読み戻して期待文字列と比べる */
static int check_file(const char *path, const char *want)
{
    char buf[64];
    long fd = syscall3(SYS_OPEN, (long)path, 0, 0);
    long n, i;
    if (fd < 0) {
        return 0;
    }
    n = syscall3(SYS_READ, fd, (long)buf, sizeof(buf) - 1);
    syscall3(SYS_CLOSE, fd, 0, 0);
    if (n != slen(want)) {
        return 0;
    }
    for (i = 0; i < n; i++) {
        if (buf[i] != want[i]) {
            return 0;
        }
    }
    return 1;
}

/* 子モード: 親が fd 1 をファイルへ向けて exec した状態で
 * 始まる。write(1) と putc はファイルへ、write(2) は
 * コンソールへ行くはず。終わりはステータス 5 */
static int child_main(void)
{
    long fd;
    fail_code = 20;
    if (syscall3(SYS_FD_KIND, 0, 0, 0) != 1 ||
        syscall3(SYS_FD_KIND, 1, 0, 0) != 0 ||
        syscall3(SYS_FD_KIND, 2, 0, 0) != 2) {
        return fail("child fd_kind");
    }
    /* fd 3 以降は引き継がれない: 最初の open は 3 番 */
    fd = syscall3(SYS_OPEN, (long)"hello.txt", 0, 0);
    if (fd != 3) {
        return fail("child open not 3");
    }
    syscall3(SYS_CLOSE, fd, 0, 0);
    if (syscall3(SYS_WRITE, 1, (long)"child-out", 9) != 9) {
        return fail("child write(1)");
    }
    putc_('!');  /* putc も fd 1 のファイルへ */
    eputs_("fdtest child stderr\n");
    return 5;
}

void _start(int argc, char **argv)
{
    long fd, r;
    char buf[32];

    if (argc >= 2 && streq(argv[1], "child")) {
        syscall3(SYS_EXIT, child_main(), 0, 0);
    }
    fail_code = 10;

    /* 1. 標準 fd の初期値と種類 */
    if (syscall3(SYS_FD_KIND, 0, 0, 0) != 1 ||
        syscall3(SYS_FD_KIND, 1, 0, 0) != 2 ||
        syscall3(SYS_FD_KIND, 2, 0, 0) != 2 ||
        syscall3(SYS_FD_KIND, 3, 0, 0) != -1 ||
        syscall3(SYS_FD_KIND, 99, 0, 0) != -1) {
        syscall3(SYS_EXIT, fail("fd_kind initial"), 0, 0);
    }

    /* 2. write(2) がコンソールに出る */
    if (syscall3(SYS_WRITE, 2, (long)"fdtest stderr ok\n", 17) != 17) {
        syscall3(SYS_EXIT, fail("write(2)"), 0, 0);
    }

    /* 3. open の割り当ては 3 番から */
    fd = syscall3(SYS_OPEN, (long)"hello.txt", 0, 0);
    if (fd != 3) {
        syscall3(SYS_EXIT, fail("open not 3"), 0, 0);
    }
    syscall3(SYS_CLOSE, fd, 0, 0);

    /* 4. dup2 で fd 1 をファイルへ向ける */
    fd = syscall3(SYS_CREATE, (long)"fdtest-out.txt", 0, 0);
    if (fd != 3) {
        syscall3(SYS_EXIT, fail("create not 3"), 0, 0);
    }
    if (syscall3(SYS_WRITE, fd, (long)"HELLO", 5) != 5) {
        syscall3(SYS_EXIT, fail("write file"), 0, 0);
    }
    if (syscall3(SYS_DUP2, fd, 1, 0) != 1 ||
        syscall3(SYS_FD_KIND, 1, 0, 0) != 0) {
        syscall3(SYS_EXIT, fail("dup2 to 1"), 0, 0);
    }
    /* write(1) と putc はファイルへ。位置は dup2 時点の
     * 5 から続く */
    if (syscall3(SYS_WRITE, 1, (long)"-via-fd1", 8) != 8) {
        syscall3(SYS_EXIT, fail("write(1) to file"), 0, 0);
    }
    putc_('!');
    /* stderr はコンソールに残る */
    eputs_("fdtest redirect ok\n");
    /* fd 1 をコンソールへ戻す (fd 2 がコンソール出力の
     * ままなので、そこから複製する) */
    if (syscall3(SYS_DUP2, 2, 1, 0) != 1 ||
        syscall3(SYS_FD_KIND, 1, 0, 0) != 2) {
        syscall3(SYS_EXIT, fail("dup2 back"), 0, 0);
    }
    syscall3(SYS_CLOSE, fd, 0, 0);
    if (!check_file("fdtest-out.txt", "HELLO-via-fd1!")) {
        syscall3(SYS_EXIT, fail("redirect content"), 0, 0);
    }
    syscall3(SYS_UNLINK, (long)"fdtest-out.txt", 0, 0);

    /* 5. fd 1 をファイルへ向けたまま exec: 子へ引き継ぐ。
     * 戻すために今の fd 1 を 7 番へ退避しておく */
    fd = syscall3(SYS_CREATE, (long)"fdtest-child.txt", 0, 0);
    if (fd != 3 ||
        syscall3(SYS_DUP2, 1, 7, 0) != 7 ||
        syscall3(SYS_DUP2, fd, 1, 0) != 1) {
        syscall3(SYS_EXIT, fail("prepare inherit"), 0, 0);
    }
    r = syscall3(SYS_EXEC, (long)"fdtest.elf",
                 (long)"fdtest.elf child", 0);
    if (syscall3(SYS_DUP2, 7, 1, 0) != 1) {
        syscall3(SYS_EXIT, fail("restore fd1"), 0, 0);
    }
    syscall3(SYS_CLOSE, 7, 0, 0);
    syscall3(SYS_CLOSE, fd, 0, 0);
    if (r != 5) {
        syscall3(SYS_EXIT, fail("child status"), 0, 0);
    }
    if (!check_file("fdtest-child.txt", "child-out!")) {
        syscall3(SYS_EXIT, fail("inherit content"), 0, 0);
    }
    syscall3(SYS_UNLINK, (long)"fdtest-child.txt", 0, 0);

    /* 6. dup2 で fd 0 をファイルへ向けると getc が
     * ファイルから読む */
    fd = syscall3(SYS_CREATE, (long)"fdtest-in.txt", 0, 0);
    if (fd != 3 ||
        syscall3(SYS_WRITE, fd, (long)"Z", 1) != 1) {
        syscall3(SYS_EXIT, fail("prepare stdin file"), 0, 0);
    }
    syscall3(SYS_CLOSE, fd, 0, 0);
    fd = syscall3(SYS_OPEN, (long)"fdtest-in.txt", 0, 0);
    if (fd != 3 ||
        syscall3(SYS_DUP2, 0, 7, 0) != 7 ||
        syscall3(SYS_DUP2, fd, 0, 0) != 0) {
        syscall3(SYS_EXIT, fail("dup2 to 0"), 0, 0);
    }
    if (syscall3(SYS_GETC, 0, 0, 0) != 'Z' ||
        syscall3(SYS_GETC, 0, 0, 0) != -1) {
        syscall3(SYS_EXIT, fail("getc from file"), 0, 0);
    }
    if (syscall3(SYS_DUP2, 7, 0, 0) != 0) {
        syscall3(SYS_EXIT, fail("restore fd0"), 0, 0);
    }
    syscall3(SYS_CLOSE, 7, 0, 0);
    syscall3(SYS_CLOSE, fd, 0, 0);
    syscall3(SYS_UNLINK, (long)"fdtest-in.txt", 0, 0);

    /* 7. エラー系 */
    if (syscall3(SYS_DUP2, 3, 1, 0) != -1 ||   /* 閉じた fd から */
        syscall3(SYS_DUP2, 1, 99, 0) != -1 ||  /* 範囲外へ */
        syscall3(SYS_DUP2, 1, 1, 0) != 1 ||    /* 同じ番号はそのまま */
        syscall3(SYS_LSEEK, 1, 0, 0) != -1 ||  /* コンソールに位置は無い */
        syscall3(SYS_WRITE, 0, (long)"x", 1) != -1 ||
        syscall3(SYS_READ, 1, (long)buf, 1) != -1) {
        syscall3(SYS_EXIT, fail("error cases"), 0, 0);
    }

    /* 8. read(0) で 1 行受け取る (test.sh が "ping" を送る) */
    r = syscall3(SYS_READ, 0, (long)buf, sizeof(buf) - 1);
    if (r < 4 || buf[0] != 'p' || buf[1] != 'i' ||
        buf[2] != 'n' || buf[3] != 'g') {
        syscall3(SYS_EXIT, fail("read(0) stdin"), 0, 0);
    }
    buf[r] = '\0';
    /* 末尾の改行は表示の都合で落とす */
    while (r > 0 && (buf[r - 1] == '\n' || buf[r - 1] == '\r')) {
        buf[--r] = '\0';
    }
    eputs_("fdtest stdin: ");
    eputs_(buf);
    eputs_("\n");

    puts_("fdtest ok\n");
    syscall3(SYS_EXIT, 0, 0, 0);
}

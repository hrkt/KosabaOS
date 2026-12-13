/* mmaptest.c -- 匿名 mmap / munmap の検証用ユーザープログラム
 * (doc/heap-design.md 段1)
 *
 *   run mmaptest.elf
 *     1. mmap で 2 ページ確保: ページ整列・領域先頭・
 *        ゼロ埋めを確認して模様を書く。もう 1 ページ確保して
 *        別の場所に付くことも確認する ("mmaptest alloc ok")
 *     2. munmap して同じ大きさを取り直すと VA が再利用され
 *        (first-fit)、中身はゼロに戻っている
 *        ("mmaptest reuse ok")
 *     3. エラー系: 長さ 0、shared 指定、未知の flags、
 *        領域超過、開始アドレスでない munmap、長さ違いの
 *        munmap、mmap 領域外の munmap は全部 -1
 *        ("mmaptest errors ok")
 *     4. 上限: 段あたり 16 件まで確保でき、17 件目は -1
 *        ("mmaptest limit ok")
 *     5. mmap 領域の中のバッファを write(2) に渡せる
 *        ("mmaptest buf ok" がそのバッファから出る)
 *     6. 自分自身を exec した子は空の割り当て表で始まる:
 *        子の最初の mmap は領域先頭に付き、親の模様は
 *        見えない (ゼロ埋め)。子が終わっても親の模様は
 *        そのまま ("mmaptest child ok" は子が出す)
 *     全部 OK なら "mmaptest ok" と出してステータス 0。
 *     駄目なら "mmaptest FAIL: 理由" で 10 番台のコードで
 *     終わる (子モードは 20 番台)。test.sh シナリオ BB が
 *     マーカーの順序と FAIL の不在で判定する
 *
 *   run mmaptest.elf child   (6 の子モード。直接は使わない)
 */

#define SYS_PUTC 1
#define SYS_EXIT 3
#define SYS_EXEC 8
#define SYS_WRITE 10
#define SYS_MMAP 24
#define SYS_MUNMAP 25

/* mmap 領域の先頭 (ボードごと。doc/syscalls.md のメモリの約束) */
#define MMAP_BASE_VIRT 0x40800000L
#define MMAP_BASE_K210 0x40600000L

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
    puts_("mmaptest FAIL: ");
    puts_(why);
    puts_("\n");
    return fail_code;
}

/* 領域全体がゼロかどうか */
static int all_zero(const unsigned char *p, long n)
{
    long i;
    for (i = 0; i < n; i++) {
        if (p[i] != 0) {
            return 0;
        }
    }
    return 1;
}

/* 模様を書く (位置依存の値にして、ずれや混線を見つける) */
static void fill(unsigned char *p, long n, unsigned char seed)
{
    long i;
    for (i = 0; i < n; i++) {
        p[i] = (unsigned char)(seed + (i & 0xFF));
    }
}

static int filled_ok(const unsigned char *p, long n, unsigned char seed)
{
    long i;
    for (i = 0; i < n; i++) {
        if (p[i] != (unsigned char)(seed + (i & 0xFF))) {
            return 0;
        }
    }
    return 1;
}

/* 子モード: 親が領域先頭に模様入りの割り当てを持ったまま
 * exec した状態で始まる。子の割り当て表は空なので、最初の
 * mmap は領域先頭に付き、中身はゼロのはず (親の模様が
 * 見えたら段の分離が壊れている)。終わりはステータス 7 */
static int child_main(void)
{
    long p;
    fail_code = 20;
    p = syscall3(SYS_MMAP, 8192, 0, 0);
    if (p != MMAP_BASE_VIRT && p != MMAP_BASE_K210) {
        return fail("child mmap not at base");
    }
    if (!all_zero((unsigned char *)p, 8192)) {
        return fail("child sees parent pattern");
    }
    fill((unsigned char *)p, 8192, 0x40);
    if (syscall3(SYS_MUNMAP, p, 8192, 0) != 0) {
        return fail("child munmap");
    }
    puts_("mmaptest child ok\n");
    return 7;
}

void _start(int argc, char **argv)
{
    long p, q, r, base, extra[16];
    long i, n_extra;

    if (argc >= 2 && streq(argv[1], "child")) {
        syscall3(SYS_EXIT, child_main(), 0, 0);
    }
    fail_code = 10;

    /* 1. 確保と読み書き。最初の割り当ては領域先頭に付く */
    p = syscall3(SYS_MMAP, 8192, 0, 0);
    if (p != MMAP_BASE_VIRT && p != MMAP_BASE_K210) {
        syscall3(SYS_EXIT, fail("mmap not at base"), 0, 0);
    }
    base = p;  /* このボードの mmap 領域先頭 */
    if (!all_zero((unsigned char *)p, 8192)) {
        syscall3(SYS_EXIT, fail("not zero filled"), 0, 0);
    }
    fill((unsigned char *)p, 8192, 0x10);
    q = syscall3(SYS_MMAP, 4096, 0, 0);
    if (q == -1 || q == p || (q & 4095) != 0) {
        syscall3(SYS_EXIT, fail("second mmap"), 0, 0);
    }
    if (!all_zero((unsigned char *)q, 4096)) {
        syscall3(SYS_EXIT, fail("second not zero"), 0, 0);
    }
    fill((unsigned char *)q, 4096, 0x80);
    if (!filled_ok((unsigned char *)p, 8192, 0x10) ||
        !filled_ok((unsigned char *)q, 4096, 0x80)) {
        syscall3(SYS_EXIT, fail("pattern broken"), 0, 0);
    }
    puts_("mmaptest alloc ok\n");

    /* 2. munmap 後の再確保で VA が再利用される (first-fit) */
    if (syscall3(SYS_MUNMAP, p, 8192, 0) != 0) {
        syscall3(SYS_EXIT, fail("munmap"), 0, 0);
    }
    r = syscall3(SYS_MMAP, 8192, 0, 0);
    if (r != p) {
        syscall3(SYS_EXIT, fail("va not reused"), 0, 0);
    }
    if (!all_zero((unsigned char *)r, 8192)) {
        syscall3(SYS_EXIT, fail("reused not zero"), 0, 0);
    }
    fill((unsigned char *)r, 8192, 0x30);
    puts_("mmaptest reuse ok\n");

    /* 3. エラー系は全部 -1 */
    if (syscall3(SYS_MMAP, 0, 0, 0) != -1 ||          /* 長さ 0 */
        syscall3(SYS_MMAP, 4096, 1, 0) != -1 ||       /* shared 予約 */
        syscall3(SYS_MMAP, 4096, 2, 0) != -1 ||       /* 未知の flags */
        syscall3(SYS_MMAP, 64L * 1024 * 1024, 0, 0) != -1 || /* 領域超過 */
        syscall3(SYS_MUNMAP, q + 4096, 4096, 0) != -1 || /* 開始でない */
        syscall3(SYS_MUNMAP, r, 4096, 0) != -1 ||     /* 長さ違い */
        syscall3(SYS_MUNMAP, 0x40000000L, 4096, 0) != -1) { /* 領域外 */
        syscall3(SYS_EXIT, fail("error cases"), 0, 0);
    }
    /* エラーで既存の割り当てが壊れていないこと */
    if (!filled_ok((unsigned char *)r, 8192, 0x30) ||
        !filled_ok((unsigned char *)q, 4096, 0x80)) {
        syscall3(SYS_EXIT, fail("pattern after errors"), 0, 0);
    }
    puts_("mmaptest errors ok\n");

    /* 4. 上限: 今 r と q の 2 件。あと 14 件取れて 17 件目は -1 */
    n_extra = 0;
    for (i = 0; i < 14; i++) {
        extra[i] = syscall3(SYS_MMAP, 4096, 0, 0);
        if (extra[i] == -1) {
            syscall3(SYS_EXIT, fail("limit alloc"), 0, 0);
        }
        n_extra++;
    }
    if (syscall3(SYS_MMAP, 4096, 0, 0) != -1) {
        syscall3(SYS_EXIT, fail("over limit"), 0, 0);
    }
    for (i = 0; i < n_extra; i++) {
        if (syscall3(SYS_MUNMAP, extra[i], 4096, 0) != 0) {
            syscall3(SYS_EXIT, fail("limit munmap"), 0, 0);
        }
    }
    puts_("mmaptest limit ok\n");

    /* 5. mmap 領域の中のバッファを syscall に渡せる。
     * マーカー文字列を r の先頭に置いて write(2) で出す */
    {
        const char *msg = "mmaptest buf ok\n";
        char *buf = (char *)r;
        long n = 0;
        while (msg[n] != '\0') {
            buf[n] = msg[n];
            n++;
        }
        if (syscall3(SYS_WRITE, 2, r, n) != n) {
            syscall3(SYS_EXIT, fail("write from mmap buf"), 0, 0);
        }
        /* 模様を書き直して exec の確認に使う */
        fill((unsigned char *)r, 8192, 0x30);
    }

    /* 6. exec した子は空の割り当て表で始まる。親の r と q は
     * 子が終わってもそのまま残る */
    r = syscall3(SYS_EXEC, (long)"mmaptest.elf",
                 (long)"mmaptest.elf child", 0);
    if (r != 7) {
        syscall3(SYS_EXIT, fail("child status"), 0, 0);
    }
    /* r は exec の戻り値で上書きしたので、領域先頭を直接見る */
    if (!filled_ok((unsigned char *)base, 8192, 0x30)) {
        syscall3(SYS_EXIT, fail("parent pattern after exec"), 0, 0);
    }
    if (!filled_ok((unsigned char *)q, 4096, 0x80)) {
        syscall3(SYS_EXIT, fail("parent q after exec"), 0, 0);
    }
    if (syscall3(SYS_MUNMAP, base, 8192, 0) != 0 ||
        syscall3(SYS_MUNMAP, q, 4096, 0) != 0) {
        syscall3(SYS_EXIT, fail("final munmap"), 0, 0);
    }

    puts_("mmaptest ok\n");
    syscall3(SYS_EXIT, 0, 0, 0);
}

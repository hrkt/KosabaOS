/* iovtest.c -- readv (68) / writev (69) の検証用
 * ユーザープログラム (doc/syscalls.md の
 * readv / writev の節)
 *
 *   /test/iovtest
 *     ファイル往復、複数バッファの順序、長さ 0 の
 *     バッファ、部分読み (EOF)、iovcnt = 0、無効な
 *     引数、向きの誤り、パイプ経由、容量超えの
 *     部分書き込み、1024 件の iovec、/dev/null と
 *     /dev/zero、コンソール出力への writev を
 *     確かめる。全部通れば "iovtest ok"。
 *   /test/iovtest genv <n>
 *     標準出力へ n バイトを、1 回 1000 バイトの
 *     writev (400 + 600 の 2 バッファ) で書く。
 *     パイプラインの上流用で、パイプが満杯に
 *     近いときの「全部入るまで待つ」経路を通る。
 *   /test/iovtest sinkv
 *     標準入力を EOF まで readv (300 + 700) で読み、
 *     "sinkv <バイト数> <合計>" と出す。下流用。
 *   /test/iovtest conread
 *     標準入力から readv で 6 バイト集めて出す
 *     (コンソール入力経路の確認用)。
 *
 * test.sh シナリオ CH がこのマーカーで判定する
 */

#define SYS_EXIT 3
#define SYS_OPEN 4
#define SYS_READ 5
#define SYS_CLOSE 6
#define SYS_CREATE 9
#define SYS_WRITE 10
#define SYS_LSEEK 17
#define SYS_PIPE 67
#define SYS_READV 68
#define SYS_WRITEV 69

/* libc の struct iovec と同じ並び (lp64 で 16 バイト) */
struct iovec {
    void *iov_base;
    unsigned long iov_len;
};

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

static void write_dec(long v)
{
    char buf[20];
    int n = 0;
    if (v == 0) {
        write_str("0");
        return;
    }
    while (v > 0) {
        buf[n++] = (char)('0' + (v % 10));
        v /= 10;
    }
    while (n > 0) {
        char c = buf[--n];
        syscall3(SYS_WRITE, 1, (long)&c, 1);
    }
}

static int streq(const char *a, const char *b)
{
    int i = 0;
    while (a[i] != '\0' && b[i] != '\0') {
        if (a[i] != b[i]) {
            return 0;
        }
        i++;
    }
    return a[i] == b[i];
}

static long atoi_(const char *s)
{
    long v = 0;
    while (*s >= '0' && *s <= '9') {
        v = v * 10 + (*s - '0');
        s++;
    }
    return v;
}

static int fails;

static void check(int cond, const char *what)
{
    if (!cond) {
        write_str("iovtest FAIL: ");
        write_str(what);
        write_str("\n");
        fails++;
    }
}

static char big1[3000];
static char big2[2000];
static char drain[4096];
static struct iovec many_iov[1024];
static char many_buf[1024];
static char many_out[1024];

static int self_test(void)
{
    long fd, n;
    unsigned int fds[2];
    char b1[8], b2[8], b3[16];
    int i;

    fails = 0;

    /* ファイル往復: 順序と長さ 0 のバッファ (アドレス
     * NULL でもよい) */
    fd = syscall3(SYS_CREATE, (long)"iovtest.txt", 0, 0);
    check(fd >= 3, "create");
    {
        struct iovec wv[4];
        wv[0].iov_base = "abc";  wv[0].iov_len = 3;
        wv[1].iov_base = "de";   wv[1].iov_len = 2;
        wv[2].iov_base = 0;      wv[2].iov_len = 0;
        wv[3].iov_base = "fghi"; wv[3].iov_len = 4;
        check(syscall3(SYS_WRITEV, fd, (long)wv, 4) == 9,
              "writev file");
        /* 書き込み用 fd からの readv は向きの誤り */
        check(syscall3(SYS_READV, fd, (long)wv, 4) == -1,
              "readv write fd");
    }
    syscall3(SYS_CLOSE, fd, 0, 0);

    fd = syscall3(SYS_OPEN, (long)"iovtest.txt", 0, 0);
    check(fd >= 3, "open");
    {
        struct iovec rv[3];
        rv[0].iov_base = b1; rv[0].iov_len = 2;
        rv[1].iov_base = b2; rv[1].iov_len = 3;
        rv[2].iov_base = b3; rv[2].iov_len = 10;
        n = syscall3(SYS_READV, fd, (long)rv, 3);
        check(n == 9, "readv file count");
        check(b1[0] == 'a' && b1[1] == 'b', "readv buf1");
        check(b2[0] == 'c' && b2[1] == 'd' && b2[2] == 'e',
              "readv buf2");
        check(b3[0] == 'f' && b3[3] == 'i', "readv buf3");
        /* 読み専用 fd への writev は向きの誤り */
        check(syscall3(SYS_WRITEV, fd, (long)rv, 3) == -1,
              "writev read fd");
        /* EOF では 0 */
        check(syscall3(SYS_READV, fd, (long)rv, 3) == 0,
              "readv eof");
        /* 部分読み: 終端で止まり、次のバッファは
         * 触らない */
        syscall3(SYS_LSEEK, fd, 0, 0);
        b1[0] = 'Z';
        rv[0].iov_base = b3; rv[0].iov_len = 16;
        rv[1].iov_base = b1; rv[1].iov_len = 8;
        n = syscall3(SYS_READV, fd, (long)rv, 2);
        check(n == 9 && b3[0] == 'a' && b3[8] == 'i',
              "readv partial eof");
        check(b1[0] == 'Z', "readv partial untouched");
    }

    /* iovcnt = 0 と合計長 0 は待たずに 0。配列は
     * 見ないので NULL でもよい。fd の不正は先に見る */
    check(syscall3(SYS_READV, fd, 0, 0) == 0, "readv cnt0");
    check(syscall3(SYS_WRITEV, 1, 0, 0) == 0, "writev cnt0");
    {
        struct iovec zv[1];
        zv[0].iov_base = 0; zv[0].iov_len = 0;
        check(syscall3(SYS_READV, fd, (long)zv, 1) == 0,
              "readv total0");
    }
    check(syscall3(SYS_READV, 7, 0, 0) == -1, "readv bad fd");
    check(syscall3(SYS_READV, 1, 0, 0) == -1,
          "readv console out");
    check(syscall3(SYS_WRITEV, 0, 0, 0) == -1,
          "writev console in");

    /* 無効な引数は転送前に -1 */
    {
        struct iovec bv[2];
        bv[0].iov_base = b1; bv[0].iov_len = 2;
        bv[1].iov_base = b2; bv[1].iov_len = 2;
        check(syscall3(SYS_READV, fd, (long)bv, -1) == -1,
              "readv cnt negative");
        check(syscall3(SYS_READV, fd, (long)bv, 1025) == -1,
              "readv cnt too many");
        check(syscall3(SYS_READV, fd, 0, 1) == -1,
              "readv null iov");
        bv[1].iov_base = 0;
        check(syscall3(SYS_READV, fd, (long)bv, 2) == -1,
              "readv null base");
        bv[1].iov_base = (void *)0x1000;
        check(syscall3(SYS_READV, fd, (long)bv, 2) == -1,
              "readv bad base");
        bv[1].iov_base = b2;
        bv[1].iov_len = (unsigned long)1 << 62;
        check(syscall3(SYS_READV, fd, (long)bv, 2) == -1,
              "readv huge len");
    }
    syscall3(SYS_CLOSE, fd, 0, 0);

    /* パイプ経由: 順序、部分読み、EOF、読み手不在 */
    check(syscall3(SYS_PIPE, (long)fds, 0, 0) == 0, "pipe");
    {
        struct iovec wv[3];
        struct iovec rv[2];
        wv[0].iov_base = "ab";  wv[0].iov_len = 2;
        wv[1].iov_base = "cde"; wv[1].iov_len = 3;
        wv[2].iov_base = "f";   wv[2].iov_len = 1;
        check(syscall3(SYS_WRITEV, fds[1], (long)wv, 3) == 6,
              "writev pipe");
        check(syscall3(SYS_WRITEV, fds[0], (long)wv, 3) == -1,
              "writev pipe read end");
        check(syscall3(SYS_READV, fds[1], (long)wv, 3) == -1,
              "readv pipe write end");
        rv[0].iov_base = b1; rv[0].iov_len = 4;
        rv[1].iov_base = b2; rv[1].iov_len = 4;
        n = syscall3(SYS_READV, fds[0], (long)rv, 2);
        check(n == 6 && b1[0] == 'a' && b1[3] == 'd' &&
              b2[0] == 'e' && b2[1] == 'f', "readv pipe");
        /* ある分だけ返す (全部埋まるまで待たない) */
        check(syscall3(SYS_WRITE, fds[1], (long)"xyz", 3) == 3,
              "write pipe xyz");
        n = syscall3(SYS_READV, fds[0], (long)rv, 2);
        check(n == 3 && b1[0] == 'x' && b1[2] == 'z',
              "readv pipe partial");
    }

    /* 容量 (4096) を超える writev は空きに入る分だけ
     * 書いてその数を返す (部分書き込み) */
    for (i = 0; i < 3000; i++) {
        big1[i] = (char)(i % 251);
    }
    for (i = 0; i < 2000; i++) {
        big2[i] = (char)((3000 + i) % 251);
    }
    {
        struct iovec wv[2];
        struct iovec rv[1];
        wv[0].iov_base = big1; wv[0].iov_len = 3000;
        wv[1].iov_base = big2; wv[1].iov_len = 2000;
        n = syscall3(SYS_WRITEV, fds[1], (long)wv, 2);
        check(n == 4096, "writev pipe over capacity");
        rv[0].iov_base = drain; rv[0].iov_len = 4096;
        n = syscall3(SYS_READV, fds[0], (long)rv, 1);
        check(n == 4096 && drain[0] == 0 &&
              drain[3000] == (char)(3000 % 251) &&
              drain[4095] == (char)(4095 % 251),
              "readv pipe drain");
    }
    syscall3(SYS_CLOSE, fds[1], 0, 0);
    {
        struct iovec rv[1];
        rv[0].iov_base = b1; rv[0].iov_len = 4;
        check(syscall3(SYS_READV, fds[0], (long)rv, 1) == 0,
              "readv pipe eof");
    }
    syscall3(SYS_CLOSE, fds[0], 0, 0);

    check(syscall3(SYS_PIPE, (long)fds, 0, 0) == 0, "pipe 2");
    syscall3(SYS_CLOSE, fds[0], 0, 0);
    {
        struct iovec wv[1];
        wv[0].iov_base = "x"; wv[0].iov_len = 1;
        check(syscall3(SYS_WRITEV, fds[1], (long)wv, 1) == -1,
              "writev no reader");
        wv[0].iov_len = 0;
        check(syscall3(SYS_WRITEV, fds[1], (long)wv, 1) == 0,
              "writev no reader total0");
    }
    syscall3(SYS_CLOSE, fds[1], 0, 0);

    /* 1024 件の iovec (IOV_MAX ちょうど) が通る */
    check(syscall3(SYS_PIPE, (long)fds, 0, 0) == 0, "pipe 3");
    for (i = 0; i < 1024; i++) {
        many_buf[i] = (char)('a' + (i % 26));
        many_iov[i].iov_base = &many_buf[i];
        many_iov[i].iov_len = 1;
    }
    check(syscall3(SYS_WRITEV, fds[1], (long)many_iov, 1024)
              == 1024,
          "writev 1024");
    for (i = 0; i < 1024; i++) {
        many_iov[i].iov_base = &many_out[i];
    }
    n = syscall3(SYS_READV, fds[0], (long)many_iov, 1024);
    check(n == 1024 && many_out[0] == 'a' &&
          many_out[1023] == (char)('a' + (1023 % 26)),
          "readv 1024");
    syscall3(SYS_CLOSE, fds[0], 0, 0);
    syscall3(SYS_CLOSE, fds[1], 0, 0);

    /* /dev/null と /dev/zero */
    fd = syscall3(SYS_OPEN, (long)"/dev/null", 0, 0);
    check(fd >= 3, "open null");
    {
        struct iovec rv[1];
        rv[0].iov_base = b1; rv[0].iov_len = 4;
        check(syscall3(SYS_READV, fd, (long)rv, 1) == 0,
              "readv null");
    }
    syscall3(SYS_CLOSE, fd, 0, 0);
    fd = syscall3(SYS_OPEN, (long)"/dev/zero", 0, 0);
    check(fd >= 3, "open zero");
    {
        struct iovec rv[2];
        b1[0] = 'Z'; b2[0] = 'Z';
        rv[0].iov_base = b1; rv[0].iov_len = 3;
        rv[1].iov_base = b2; rv[1].iov_len = 2;
        n = syscall3(SYS_READV, fd, (long)rv, 2);
        check(n == 5 && b1[0] == 0 && b1[2] == 0 &&
              b2[0] == 0 && b2[1] == 0, "readv zero");
    }
    syscall3(SYS_CLOSE, fd, 0, 0);
    fd = syscall3(SYS_OPEN, (long)"/dev/null", 1, 0);
    check(fd >= 3, "open null write");
    {
        struct iovec wv[2];
        wv[0].iov_base = "abc"; wv[0].iov_len = 3;
        wv[1].iov_base = "de";  wv[1].iov_len = 2;
        check(syscall3(SYS_WRITEV, fd, (long)wv, 2) == 5,
              "writev null");
    }
    syscall3(SYS_CLOSE, fd, 0, 0);

    /* コンソール出力への writev (順序どおり 1 行) */
    {
        struct iovec wv[2];
        wv[0].iov_base = "iovtest console ";
        wv[0].iov_len = 16;
        wv[1].iov_base = "ok\n";
        wv[1].iov_len = 3;
        check(syscall3(SYS_WRITEV, 1, (long)wv, 2) == 19,
              "writev console");
    }

    if (fails == 0) {
        write_str("iovtest ok\n");
    }
    return fails == 0 ? 0 : 1;
}

/* genv <n>: 決定的な列 (i % 251) を 1 回 1000 バイトの
 * writev (400 + 600) で標準出力へ書く。パイプ容量
 * 4096 に対して 1000 バイト単位なので、満杯に近い
 * ときは全部入る空きができるまで待つ経路を通る */
static char gen_buf[1000];

static int do_genv(long total)
{
    long done = 0;
    while (done < total) {
        long chunk = total - done;
        long i, off = 0;
        struct iovec wv[2];
        if (chunk > 1000) {
            chunk = 1000;
        }
        for (i = 0; i < chunk; i++) {
            gen_buf[i] = (char)((done + i) % 251);
        }
        while (off < chunk) {
            long first = chunk - off > 400 ? 400 : chunk - off;
            long w;
            wv[0].iov_base = gen_buf + off;
            wv[0].iov_len = (unsigned long)first;
            wv[1].iov_base = gen_buf + off + first;
            wv[1].iov_len = (unsigned long)(chunk - off - first);
            w = syscall3(SYS_WRITEV, 1, (long)wv, 2);
            if (w <= 0) {
                write_str("iovtest genv: writev failed\n");
                return 3;
            }
            off += w;
        }
        done += chunk;
    }
    return 0;
}

/* sinkv: 標準入力を EOF まで readv (300 + 700) で読み、
 * バイト数と合計を出す */
static char sink_buf[1000];

static int do_sinkv(void)
{
    long total = 0;
    long sum = 0;
    for (;;) {
        struct iovec rv[2];
        long n, i;
        rv[0].iov_base = sink_buf;       rv[0].iov_len = 300;
        rv[1].iov_base = sink_buf + 300; rv[1].iov_len = 700;
        n = syscall3(SYS_READV, 0, (long)rv, 2);
        if (n < 0) {
            write_str("iovtest sinkv: readv failed\n");
            return 3;
        }
        if (n == 0) {
            break;
        }
        for (i = 0; i < n; i++) {
            sum += (unsigned char)sink_buf[i];
        }
        total += n;
    }
    write_str("sinkv ");
    write_dec(total);
    write_str(" ");
    write_dec(sum);
    write_str("\n");
    return 0;
}

/* conread: 標準入力から readv で 6 バイト集めて出す。
 * 届く分だけ返る形なので、集まるまで繰り返す */
static int do_conread(void)
{
    char buf[16];
    long done = 0;
    write_str("conread ready\n");
    while (done < 6) {
        struct iovec rv[2];
        long n;
        rv[0].iov_base = buf + done;
        rv[0].iov_len = (unsigned long)(3 - (done < 3 ? done : 3));
        rv[1].iov_base = buf + (done < 3 ? 3 : done);
        rv[1].iov_len = (unsigned long)(6 - (done < 3 ? 3 : done));
        n = syscall3(SYS_READV, 0, (long)rv, 2);
        if (n <= 0) {
            write_str("iovtest conread: readv failed\n");
            return 3;
        }
        done += n;
    }
    write_str("conread ");
    syscall3(SYS_WRITE, 1, (long)buf, 6);
    write_str("\n");
    return 0;
}

void _start(int argc, char **argv)
{
    int r = 0;
    if (argc >= 2 && streq(argv[1], "genv")) {
        r = do_genv(argc >= 3 ? atoi_(argv[2]) : 0);
    } else if (argc >= 2 && streq(argv[1], "sinkv")) {
        r = do_sinkv();
    } else if (argc >= 2 && streq(argv[1], "conread")) {
        r = do_conread();
    } else {
        r = self_test();
    }
    syscall3(SYS_EXIT, r, 0, 0);
}

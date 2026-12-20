/* pipetest.c -- パイプ (pipe 67) の検証用ユーザープログラム
 * (doc/pipe-design.md 段0)
 *
 *   /test/pipetest
 *     作成、fd_kind / fstat、lseek の -1、読み書き、
 *     dup2 での複製と参照数、EOF、読み手不在の -1、
 *     向きの誤り、flags の未知ビットを確かめる。
 *     全部通れば "pipetest ok"。
 *   /test/pipetest gen <n>
 *     標準出力へ n バイトの決定的な列を書く。
 *     パイプラインの上流用。write が -1 なら
 *     "pipetest gen: write failed" と出して 3 で終わる。
 *   /test/pipetest sink
 *     標準入力を EOF まで読み、"sink <バイト数> <合計>"
 *     と出す。パイプラインの下流用。
 *   /test/pipetest head1
 *     標準入力から 10 バイトだけ読んで出し、終わる
 *     (読み手が先に終わる形の確認用)。
 *   /test/pipetest copy
 *     標準入力を標準出力へ写す。
 *   /test/pipetest fail
 *     何もせず 7 で終わる (終了ステータスの確認用)。
 *
 * test.sh シナリオ BS がこのマーカーで判定する
 */

#define SYS_PUTC 1
#define SYS_EXIT 3
#define SYS_READ 5
#define SYS_CLOSE 6
#define SYS_WRITE 10
#define SYS_LSEEK 17
#define SYS_DUP2 18
#define SYS_FD_KIND 19
#define SYS_FSTAT 64
#define SYS_PIPE 67

#define S_IFIFO 0010000
#define S_IFMT 0170000

/* カーネル固定レイアウト (doc/syscalls.md の stat の節) */
struct kstat {
    unsigned int size;
    unsigned int mode;
    unsigned long file_size;
    unsigned long mtime;
    unsigned long ino;
    unsigned int dev;
    unsigned int nlink;
    unsigned int blksize;
    unsigned int flags;
    unsigned int reserved[4];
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
        syscall3(SYS_PUTC, '0', 0, 0);
        return;
    }
    while (v > 0) {
        buf[n++] = (char)('0' + (v % 10));
        v /= 10;
    }
    while (n > 0) {
        syscall3(SYS_PUTC, buf[--n], 0, 0);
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
        write_str("pipetest FAIL: ");
        write_str(what);
        write_str("\n");
        fails++;
    }
}

static int self_test(void)
{
    unsigned int fds[2];
    struct kstat st, st2;
    char buf[16];
    long n;

    fails = 0;

    /* flags の未知ビットは -1 */
    check(syscall3(SYS_PIPE, (long)fds, 1, 0) == -1,
          "pipe flags unknown");

    /* 作成: 読み端・書き端が 3 番以降で返る */
    check(syscall3(SYS_PIPE, (long)fds, 0, 0) == 0, "pipe create");
    check(fds[0] >= 3 && fds[1] >= 3 && fds[0] != fds[1],
          "pipe fds");
    check(syscall3(SYS_FD_KIND, fds[0], 0, 0) == 4, "fd_kind read end");
    check(syscall3(SYS_FD_KIND, fds[1], 0, 0) == 4, "fd_kind write end");

    /* fstat は FIFO。両端で同じ実体 (dev / ino) を指す */
    check(syscall3(SYS_FSTAT, fds[0], (long)&st, 0) == 0,
          "fstat read end");
    check(syscall3(SYS_FSTAT, fds[1], (long)&st2, 0) == 0,
          "fstat write end");
    check((st.mode & S_IFMT) == S_IFIFO, "fstat fifo");
    check((st.mode & 0777) == 0600, "fstat mode 0600");
    check(st.file_size == 0 && st.nlink == 1, "fstat size/nlink");
    check(st.dev == 4 && st.blksize == 4096, "fstat dev/blksize");
    check(st.ino != 0 && st.ino == st2.ino && st.dev == st2.dev,
          "fstat same pipe");

    /* lseek は -1。向きの誤りも -1。0 バイトは待たずに 0 */
    check(syscall3(SYS_LSEEK, fds[0], 0, 0) == -1, "lseek pipe");
    check(syscall3(SYS_READ, fds[1], (long)buf, 1) == -1,
          "read write end");
    check(syscall3(SYS_WRITE, fds[0], (long)"x", 1) == -1,
          "write read end");
    check(syscall3(SYS_READ, fds[0], (long)buf, 0) == 0,
          "read zero");
    check(syscall3(SYS_WRITE, fds[1], (long)"x", 0) == 0,
          "write zero");

    /* dup2 で読み端を複製し、元の読み端を閉じても読める
     * (参照数が効いていること) */
    check(syscall3(SYS_DUP2, fds[0], 7, 0) == 7, "dup2 read end");
    check(syscall3(SYS_FD_KIND, 7, 0, 0) == 4, "fd_kind dup");
    syscall3(SYS_CLOSE, fds[0], 0, 0);
    check(syscall3(SYS_WRITE, fds[1], (long)"abc", 3) == 3,
          "write abc");
    n = syscall3(SYS_READ, 7, (long)buf, sizeof(buf));
    check(n == 3 && buf[0] == 'a' && buf[1] == 'b' && buf[2] == 'c',
          "read abc via dup");

    /* 書き端を閉じたら、残りを読んで EOF */
    check(syscall3(SYS_WRITE, fds[1], (long)"de", 2) == 2,
          "write de");
    syscall3(SYS_CLOSE, fds[1], 0, 0);
    n = syscall3(SYS_READ, 7, (long)buf, sizeof(buf));
    check(n == 2 && buf[0] == 'd' && buf[1] == 'e', "read rest");
    check(syscall3(SYS_READ, 7, (long)buf, sizeof(buf)) == 0,
          "read eof");
    syscall3(SYS_CLOSE, 7, 0, 0);

    /* 読み手が全員閉じた後の書きは -1 */
    check(syscall3(SYS_PIPE, (long)fds, 0, 0) == 0, "pipe create 2");
    syscall3(SYS_CLOSE, fds[0], 0, 0);
    check(syscall3(SYS_WRITE, fds[1], (long)"x", 1) == -1,
          "write no reader");
    syscall3(SYS_CLOSE, fds[1], 0, 0);

    if (fails == 0) {
        write_str("pipetest ok\n");
    }
    return fails == 0 ? 0 : 1;
}

/* gen <n>: 決定的な列 (i % 251) を標準出力へ n バイト書く。
 * 容量 4096 を超える量では、書き手が待って読み手が消費する
 * 形で最後まで届くはず。部分書き込みは残りを再送する */
static int do_gen(long total)
{
    unsigned char buf[512];
    long done = 0;
    while (done < total) {
        long chunk = total - done;
        long i, off = 0;
        if (chunk > (long)sizeof(buf)) {
            chunk = (long)sizeof(buf);
        }
        for (i = 0; i < chunk; i++) {
            buf[i] = (unsigned char)((done + i) % 251);
        }
        while (off < chunk) {
            long w = syscall3(SYS_WRITE, 1, (long)(buf + off),
                              chunk - off);
            if (w <= 0) {
                write_str("pipetest gen: write failed\n");
                return 3;
            }
            off += w;
        }
        done += chunk;
    }
    return 0;
}

/* sink: 標準入力を EOF まで読み、バイト数と合計を出す */
static int do_sink(void)
{
    unsigned char buf[512];
    long total = 0;
    long sum = 0;
    for (;;) {
        long n = syscall3(SYS_READ, 0, (long)buf, sizeof(buf));
        long i;
        if (n < 0) {
            write_str("pipetest sink: read failed\n");
            return 3;
        }
        if (n == 0) {
            break;
        }
        for (i = 0; i < n; i++) {
            sum += buf[i];
        }
        total += n;
    }
    write_str("sink ");
    write_dec(total);
    write_str(" ");
    write_dec(sum);
    write_str("\n");
    return 0;
}

/* head1: 10 バイトだけ読んで出して終わる */
static int do_head1(void)
{
    char buf[16];
    long n = syscall3(SYS_READ, 0, (long)buf, 10);
    if (n < 0) {
        write_str("pipetest head1: read failed\n");
        return 3;
    }
    write_str("head1 ");
    write_dec(n);
    write_str("\n");
    return 0;
}

/* copy: 標準入力を標準出力へ写す */
static int do_copy(void)
{
    unsigned char buf[512];
    for (;;) {
        long n = syscall3(SYS_READ, 0, (long)buf, sizeof(buf));
        long off = 0;
        if (n < 0) {
            return 3;
        }
        if (n == 0) {
            return 0;
        }
        while (off < n) {
            long w = syscall3(SYS_WRITE, 1, (long)(buf + off),
                              n - off);
            if (w <= 0) {
                return 3;
            }
            off += w;
        }
    }
}

void _start(int argc, char **argv)
{
    int r = 0;
    if (argc >= 2 && streq(argv[1], "gen")) {
        r = do_gen(argc >= 3 ? atoi_(argv[2]) : 0);
    } else if (argc >= 2 && streq(argv[1], "sink")) {
        r = do_sink();
    } else if (argc >= 2 && streq(argv[1], "head1")) {
        r = do_head1();
    } else if (argc >= 2 && streq(argv[1], "copy")) {
        r = do_copy();
    } else if (argc >= 2 && streq(argv[1], "fail")) {
        r = 7;
    } else {
        r = self_test();
    }
    syscall3(SYS_EXIT, r, 0, 0);
}

/* fattest.c -- FAT 読み位置キャッシュの検証用ユーザープログラム
 *
 * fat.c の chain_read は、かつて呼ばれるたびに先頭クラスタ
 * から FAT の鎖をたどり直していたため、逐次読みでも読み
 * 位置に比例して遅くなった (nami の MP3 再生が曲の後半で
 * 遅くなる主因、2026-12-14 の実機区間計測)。対策として
 * struct fat_file に読み位置のクラスタを覚え、前方への
 * 読みはそこからたどる形にした。このプログラムはその
 * 正しさと効き目を見る:
 *
 *   run fattest
 *     1. /mnt/sd/FCACHE.BIN に 1 MiB の模様 (位置から決まる
 *        バイト列) を書いて閉じる
 *     2. 開き直して 4 KiB ずつ逐次読みし、全バイト照合。
 *        この区間の命令数とサイクル数を出す (キャッシュの
 *        効き目の物差し)
 *     3. 末尾付近へ前方 seek して読む、後方 seek して
 *        読む、少し前方へ seek して読む、同じ位置を
 *        読み直す、EOF をまたぐ読みと EOF での読み、
 *        すべて模様と照合する
 *     4. dup2 で複製した fd からも続きが読めること
 *     5. ファイルを消して終わる
 *     全部 OK なら "fattest ok"、駄目なら "fattest FAIL: 理由"
 *     (test.sh のシナリオ BF が見る)
 */

#define SYS_PUTC 1
#define SYS_EXIT 3
#define SYS_OPEN 4
#define SYS_READ 5
#define SYS_CLOSE 6
#define SYS_CREATE 9
#define SYS_WRITE 10
#define SYS_UNLINK 12
#define SYS_LSEEK 17
#define SYS_DUP2 18
#define SYS_PERF_READ 33

#define SEEK_SET 0

#define FILE_SIZE (1024 * 1024)
#define CHUNK 4096

static unsigned char buf[8192];  /* 後方 seek の読み (8192) が最大 */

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
    char b[20];
    int n = 0;

    if (v == 0) {
        putc_('0');
        return;
    }
    while (v > 0) {
        b[n++] = (char)('0' + (v % 10));
        v /= 10;
    }
    while (n > 0) {
        putc_(b[--n]);
    }
}

static void fail(const char *why)
{
    puts_("fattest FAIL: ");
    puts_(why);
    puts_("\n");
    syscall3(SYS_EXIT, 1, 0, 0);
    for (;;) {
    }
}

/* 位置 pos の期待バイト。1 KiB (virt のクラスタ) ごとに
 * 値が変わるので、違うクラスタを読んだら照合で分かる */
static unsigned char expected(long pos)
{
    return (unsigned char)(((pos / 1024) * 37 + (pos % 1024) / 256)
                           & 0xFF);
}

static void fill(long pos, long n)
{
    long i;
    for (i = 0; i < n; i++) {
        buf[i] = expected(pos + i);
    }
}

static int check(long pos, long n)
{
    long i;
    for (i = 0; i < n; i++) {
        if (buf[i] != expected(pos + i)) {
            return -1;
        }
    }
    return 0;
}

/* fd の現在位置が pos の前提で n バイト読み、模様と照合する */
static void read_check(long fd, long pos, long n, const char *why)
{
    long got = syscall3(SYS_READ, fd, (long)buf, n);
    if (got != n || check(pos, n) != 0) {
        fail(why);
    }
}

static void seek_check(long fd, long pos, const char *why)
{
    if (syscall3(SYS_LSEEK, fd, pos, SEEK_SET) != pos) {
        fail(why);
    }
}

void _start(int argc, char **argv)
{
    long fd, pos, c0, c1, i0, i1;
    (void)argc;
    (void)argv;

    /* 1. 1 MiB の模様を書く */
    fd = syscall3(SYS_CREATE, (long)"/mnt/sd/FCACHE.BIN", 0, 0);
    if (fd < 0) {
        fail("create");
    }
    for (pos = 0; pos < FILE_SIZE; pos += CHUNK) {
        fill(pos, CHUNK);
        if (syscall3(SYS_WRITE, fd, (long)buf, CHUNK) != CHUNK) {
            fail("write");
        }
    }
    if (syscall3(SYS_CLOSE, fd, 0, 0) != 0) {
        fail("close write");
    }

    /* 2. 逐次読み (キャッシュが効く本命の形) */
    fd = syscall3(SYS_OPEN, (long)"/mnt/sd/FCACHE.BIN", 0, 0);
    if (fd < 0) {
        fail("open");
    }
    c0 = syscall3(SYS_PERF_READ, 0, 0, 0);
    i0 = syscall3(SYS_PERF_READ, 1, 0, 0);
    for (pos = 0; pos < FILE_SIZE; pos += CHUNK) {
        read_check(fd, pos, CHUNK, "sequential read");
    }
    c1 = syscall3(SYS_PERF_READ, 0, 0, 0);
    i1 = syscall3(SYS_PERF_READ, 1, 0, 0);
    puts_("fattest seq cycles=");
    put_dec_(c1 - c0);
    puts_(" instret=");
    put_dec_(i1 - i0);
    puts_("\n");

    /* EOF での読みは 0 */
    if (syscall3(SYS_READ, fd, (long)buf, CHUNK) != 0) {
        fail("read at eof");
    }

    /* 3. seek の往復 */
    seek_check(fd, FILE_SIZE - CHUNK, "seek tail");
    read_check(fd, FILE_SIZE - CHUNK, CHUNK, "read tail");

    seek_check(fd, 12345, "seek backward");
    read_check(fd, 12345, 8192, "read after backward seek");

    /* キャッシュ位置より少し前方 (クラスタ境界をまたぐ) */
    seek_check(fd, 12345 + 8192 + 3000, "seek forward small");
    read_check(fd, 12345 + 8192 + 3000, CHUNK,
               "read after forward seek");

    /* 同じ位置の読み直し (後方 seek になる) */
    seek_check(fd, 12345 + 8192 + 3000, "seek same");
    read_check(fd, 12345 + 8192 + 3000, CHUNK, "reread same");

    /* EOF をまたぐ読みは末尾で止まる */
    seek_check(fd, FILE_SIZE - 100, "seek near eof");
    if (syscall3(SYS_READ, fd, (long)buf, CHUNK) != 100 ||
        check(FILE_SIZE - 100, 100) != 0) {
        fail("read across eof");
    }

    /* 4. dup2 の複製から続きを読む (位置とキャッシュの複写) */
    seek_check(fd, 500000, "seek mid");
    read_check(fd, 500000, CHUNK, "read mid");
    if (syscall3(SYS_DUP2, fd, 7, 0) != 7) {
        fail("dup2");
    }
    read_check(7, 500000 + CHUNK, CHUNK, "read via dup2");
    syscall3(SYS_CLOSE, 7, 0, 0);

    syscall3(SYS_CLOSE, fd, 0, 0);
    if (syscall3(SYS_UNLINK, (long)"/mnt/sd/FCACHE.BIN", 0, 0) != 0) {
        fail("unlink");
    }
    puts_("fattest ok\n");
    syscall3(SYS_EXIT, 0, 0, 0);
    for (;;) {
    }
}

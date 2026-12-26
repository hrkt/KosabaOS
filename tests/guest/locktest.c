/* locktest.c -- ファイル実体・OFD と open_ex (86) /
 * flock (87) / fsync (88) / ftruncate (89) の検査。
 * 仕様は doc/syscalls.md の「ファイル管理の続き 2」の節
 * (設計は doc/file-lock-design.md 段0・段1)。
 *
 * 使い方 (Nish から):
 *   run /test/locktest self   RAM FS 上の段0の検査
 *   run /test/locktest fat    /mnt/sd (FAT) 上の段0の検査
 *   run /test/locktest lock   同一走者内のロック検査 (段1)
 *   run /test/locktest hold <path> <ready> <release>
 *       排他ロックを持って待ち、<release> が現れたら解放
 *   run /test/locktest wait <path> <ready>
 *       排他ロック待ちに入り、取れたら <ready> を作る
 * 失敗は "locktest FAIL <名前>" を出して数え、最後に
 * "locktest <mode> ok" か "locktest <mode> FAIL n" */

static long syscall3(long n, long a, long b, long c)
{
    register long a0 __asm__("a0") = a;
    register long a1 __asm__("a1") = b;
    register long a2 __asm__("a2") = c;
    register long a7 __asm__("a7") = n;
    __asm__ volatile("ecall" : "+r"(a0)
                     : "r"(a1), "r"(a2), "r"(a7) : "memory");
    return a0;
}

enum {
    SYS_PUTC = 1, SYS_OPEN = 4, SYS_READ = 5, SYS_WRITE = 10,
    SYS_CLOSE = 6, SYS_LSEEK = 17, SYS_CREATE = 9,
    SYS_DUP2 = 18, SYS_STAT = 65, SYS_UNLINK = 12,
    SYS_FSTAT = 64, SYS_PIPE = 67, SYS_WRITEV = 69,
    SYS_SLEEP_MS = 34, SYS_OPEN_EX = 86, SYS_FLOCK = 87,
    SYS_FSYNC = 88, SYS_FTRUNCATE = 89
};

/* open_ex の旗 (doc/syscalls.md の 86 の節) */
enum {
    OX_RDONLY = 0, OX_WRONLY = 1, OX_RDWR = 2,
    OX_CREAT = 4, OX_EXCL = 8, OX_TRUNC = 16, OX_APPEND = 32,
    OX_SHLOCK = 64, OX_EXLOCK = 128, OX_NONBLOCK = 256
};
enum { LOCK_SH = 1, LOCK_EX = 2, LOCK_NB = 4, LOCK_UN = 8 };
enum {
    E_EINTR = 4, E_EBADF = 9, E_EWOULDBLOCK = 11,
    E_EEXIST = 17, E_ENOENT = 2, E_ENOTDIR = 20,
    E_EISDIR = 21, E_EINVAL = 22, E_EDEADLK = 35
};

static int fails;

static void puts1(const char *s)
{
    long len = 0;
    while (s[len] != '\0') {
        len++;
    }
    syscall3(SYS_WRITE, 1, (long)s, len);
}

static void check(const char *name, long cond)
{
    if (!cond) {
        fails++;
        puts1("locktest FAIL ");
        puts1(name);
        puts1("\n");
    }
}

static int streq(const char *a, const char *b)
{
    while (*a != '\0' && *a == *b) {
        a++;
        b++;
    }
    return *a == *b;
}

static long open_ex(const char *path, long flags, long mode)
{
    return syscall3(SYS_OPEN_EX, (long)path, flags, mode);
}

static long write_all(long fd, const char *s)
{
    long len = 0;
    while (s[len] != '\0') {
        len++;
    }
    return syscall3(SYS_WRITE, fd, (long)s, len);
}

/* fd の位置 0 から読んで文字列と比べる */
static long read_eq(long fd, const char *want)
{
    char buf[64];
    long len = 0, n, i;
    while (want[len] != '\0') {
        len++;
    }
    syscall3(SYS_LSEEK, fd, 0, 0);
    n = syscall3(SYS_READ, fd, (long)buf, sizeof(buf));
    if (n != len) {
        return 0;
    }
    for (i = 0; i < len; i++) {
        if (buf[i] != want[i]) {
            return 0;
        }
    }
    return 1;
}

struct kstat {
    unsigned int size;   /* 構造体の大きさ (64) */
    unsigned int mode;
    unsigned long long file_size;
    unsigned long long mtime;
    unsigned long long ino;
    unsigned int dev, nlink, blksize, flags;
    unsigned int reserved[4];
};

static long stat_size(const char *path)
{
    struct kstat st;
    if (syscall3(SYS_STAT, (long)path, (long)&st, 0) != 0) {
        return -1;
    }
    return (long)st.file_size;
}

static long fstat_size(long fd)
{
    struct kstat st;
    if (syscall3(SYS_FSTAT, fd, (long)&st, 0) != 0) {
        return -1;
    }
    return (long)st.file_size;
}

/* RAM FS (/tmp) 上の段0の検査 */
static void test_self(void)
{
    long fd, fd2, n;
    char buf[64];

    syscall3(SYS_UNLINK, (long)"/tmp/lockt1", 0, 0);
    /* CREAT|EXCL で新規作成し、両用で読み書き */
    fd = open_ex("/tmp/lockt1", OX_RDWR | OX_CREAT | OX_EXCL, 0600);
    check("creat-excl-new", fd >= 3);
    check("write", write_all(fd, "hello") == 5);
    check("read-back", read_eq(fd, "hello"));
    /* 既存への CREAT|EXCL は EEXIST */
    check("creat-excl-exist",
          open_ex("/tmp/lockt1", OX_RDWR | OX_CREAT | OX_EXCL,
                  0600) == -E_EEXIST);
    /* EXCL 単独・読み専用 TRUNC・SHLOCK+EXLOCK は EINVAL */
    check("excl-alone",
          open_ex("/tmp/lockt1", OX_RDWR | OX_EXCL, 0) == -E_EINVAL);
    check("trunc-rdonly",
          open_ex("/tmp/lockt1", OX_RDONLY | OX_TRUNC, 0) == -E_EINVAL);
    check("shlock-exlock",
          open_ex("/tmp/lockt1", OX_RDWR | OX_SHLOCK | OX_EXLOCK,
                  0) == -E_EINVAL);
    check("access3", open_ex("/tmp/lockt1", 3, 0) == -E_EINVAL);
    check("unknown-flag",
          open_ex("/tmp/lockt1", OX_RDWR | 512, 0) == -E_EINVAL);
    /* 無いファイル・親がファイル・ディレクトリ */
    check("enoent",
          open_ex("/tmp/lockt-none", OX_RDWR, 0) == -E_ENOENT);
    check("enotdir",
          open_ex("/tmp/lockt1/x", OX_RDWR | OX_CREAT, 0600) ==
              -E_ENOTDIR);
    check("eisdir", open_ex("/tmp", OX_RDWR, 0) == -E_EISDIR);
    check("eisdir-creat",
          open_ex("/tmp", OX_RDWR | OX_CREAT, 0600) == -E_EISDIR);
    /* 別 fd から大きさが見える (実体共有) */
    fd2 = open_ex("/tmp/lockt1", OX_RDONLY, 0);
    check("open-rdonly", fd2 >= 3);
    check("size-shared", fstat_size(fd2) == 5);
    check("stat-size", stat_size("/tmp/lockt1") == 5);
    /* 書き専用 fd からは読めず、読み専用 fd へは書けない */
    check("rdonly-write",
          syscall3(SYS_WRITE, fd2, (long)"x", 1) == -1);
    n = open_ex("/tmp/lockt1", OX_WRONLY, 0);
    check("wronly-open", n >= 3);
    check("wronly-read",
          syscall3(SYS_READ, n, (long)buf, 1) == -1);
    syscall3(SYS_CLOSE, n, 0, 0);
    /* APPEND: 位置を戻しても末尾へ書く */
    syscall3(SYS_CLOSE, fd2, 0, 0);
    fd2 = open_ex("/tmp/lockt1", OX_RDWR | OX_APPEND, 0);
    check("append-open", fd2 >= 3);
    syscall3(SYS_LSEEK, fd2, 0, 0);
    check("append-write", write_all(fd2, "X") == 1);
    check("append-result", read_eq(fd, "helloX"));
    /* 別 fd が伸ばした後の APPEND も新しい末尾へ */
    syscall3(SYS_LSEEK, fd, 0, 2);
    check("extend", write_all(fd, "Y") == 1);
    syscall3(SYS_LSEEK, fd2, 0, 0);
    check("append-write2", write_all(fd2, "Z") == 1);
    check("append-result2", read_eq(fd, "helloXYZ"));
    /* 長さ 0 の write は位置を動かさない */
    syscall3(SYS_LSEEK, fd2, 0, 0);
    check("append-zero", syscall3(SYS_WRITE, fd2, (long)"", 0) == 0);
    check("append-zero-pos",
          syscall3(SYS_LSEEK, fd2, 0, 1) == 0);
    syscall3(SYS_CLOSE, fd2, 0, 0);
    /* dup2 は位置を共有する */
    syscall3(SYS_LSEEK, fd, 2, 0);
    check("dup2", syscall3(SYS_DUP2, fd, 7, 0) == 7);
    n = syscall3(SYS_READ, 7, (long)buf, 2);
    check("dup2-read", n == 2 && buf[0] == 'l' && buf[1] == 'l');
    check("dup2-pos-shared", syscall3(SYS_LSEEK, fd, 0, 1) == 4);
    syscall3(SYS_CLOSE, 7, 0, 0);
    /* ftruncate 縮小・再延長で旧内容が漏れない */
    check("ftrunc-shrink",
          syscall3(SYS_FTRUNCATE, fd, 3, 0) == 0);
    check("ftrunc-size", fstat_size(fd) == 3);
    check("ftrunc-pos", syscall3(SYS_LSEEK, fd, 0, 1) == 4);
    check("ftrunc-content", read_eq(fd, "hel"));
    check("ftrunc-extend",
          syscall3(SYS_FTRUNCATE, fd, 6, 0) == 0);
    syscall3(SYS_LSEEK, fd, 3, 0);
    n = syscall3(SYS_READ, fd, (long)buf, 3);
    check("ftrunc-zeros",
          n == 3 && buf[0] == 0 && buf[1] == 0 && buf[2] == 0);
    check("ftrunc-neg",
          syscall3(SYS_FTRUNCATE, fd, -1, 0) == -E_EINVAL);
    fd2 = open_ex("/tmp/lockt1", OX_RDONLY, 0);
    check("ftrunc-rdonly",
          syscall3(SYS_FTRUNCATE, fd2, 1, 0) == -E_EINVAL);
    syscall3(SYS_CLOSE, fd2, 0, 0);
    /* fsync: RAM は成功、コンソールは EINVAL、閉じた fd は EBADF */
    check("fsync-ram", syscall3(SYS_FSYNC, fd, 0, 0) == 0);
    check("fsync-console",
          syscall3(SYS_FSYNC, 1, 0, 0) == -E_EINVAL);
    check("fsync-badfd",
          syscall3(SYS_FSYNC, 7, 0, 0) == -E_EBADF);
    /* TRUNC で切り捨てて開く */
    syscall3(SYS_CLOSE, fd, 0, 0);
    fd = open_ex("/tmp/lockt1", OX_RDWR | OX_TRUNC, 0);
    check("trunc-open", fd >= 3 && fstat_size(fd) == 0);
    syscall3(SYS_CLOSE, fd, 0, 0);
    syscall3(SYS_UNLINK, (long)"/tmp/lockt1", 0, 0);
}

/* FAT (/mnt/sd) 上の段0の検査。fsync で目録項が確定し、
 * 閉じる前に別 fd・パス stat から新しい大きさが見える */
static void test_fat(void)
{
    long fd, fd2;

    syscall3(SYS_UNLINK, (long)"/mnt/sd/LOCKT.TXT", 0, 0);
    fd = open_ex("/mnt/sd/LOCKT.TXT",
                 OX_RDWR | OX_CREAT | OX_EXCL, 0644);
    check("fat-creat", fd >= 3);
    if (fd < 0) {
        return;
    }
    check("fat-write", write_all(fd, "fatdata") == 7);
    check("fat-fsync", syscall3(SYS_FSYNC, fd, 0, 0) == 0);
    check("fat-stat-after-fsync",
          stat_size("/mnt/sd/LOCKT.TXT") == 7);
    fd2 = open_ex("/mnt/sd/LOCKT.TXT", OX_RDONLY, 0);
    check("fat-open2", fd2 >= 3);
    check("fat-read2", read_eq(fd2, "fatdata"));
    syscall3(SYS_CLOSE, fd2, 0, 0);
    /* ftruncate 縮小 → fsync → 別 fd で確認 */
    check("fat-ftrunc",
          syscall3(SYS_FTRUNCATE, fd, 3, 0) == 0);
    check("fat-fsync2", syscall3(SYS_FSYNC, fd, 0, 0) == 0);
    fd2 = open_ex("/mnt/sd/LOCKT.TXT", OX_RDWR, 0);
    check("fat-read-shrunk", read_eq(fd2, "fat"));
    /* APPEND は FAT でも末尾へ寄せる */
    syscall3(SYS_CLOSE, fd2, 0, 0);
    fd2 = open_ex("/mnt/sd/LOCKT.TXT", OX_RDWR | OX_APPEND, 0);
    syscall3(SYS_LSEEK, fd2, 0, 0);
    check("fat-append", write_all(fd2, "!") == 1);
    check("fat-append-result", read_eq(fd, "fat!"));
    syscall3(SYS_CLOSE, fd2, 0, 0);
    syscall3(SYS_CLOSE, fd, 0, 0);
    /* 閉じた後も内容が残る */
    fd = open_ex("/mnt/sd/LOCKT.TXT", OX_RDONLY, 0);
    check("fat-reopen", fd >= 3 && read_eq(fd, "fat!"));
    syscall3(SYS_CLOSE, fd, 0, 0);
    syscall3(SYS_UNLINK, (long)"/mnt/sd/LOCKT.TXT", 0, 0);
}

void _start(long argc, char **argv)
{
    const char *mode = argc >= 2 ? argv[1] : "self";
    fails = 0;
    if (streq(mode, "self")) {
        test_self();
    } else if (streq(mode, "fat")) {
        test_fat();
    } else {
        puts1("locktest FAIL mode\n");
        fails++;
    }
    if (fails == 0) {
        puts1("locktest ");
        puts1(mode);
        puts1(" ok\n");
    } else {
        puts1("locktest ");
        puts1(mode);
        puts1(" FAIL\n");
    }
}

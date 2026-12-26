/* stattest.c -- stat 系 syscall (64 / 65) の検証用
 * ユーザープログラム (doc/stat-design.md 段1)
 *
 *   /test/stattest
 *     RAM の通常ファイルと実行可能ファイル、ディレクトリと
 *     マウント点、/dev と標準 fd、閉じた fd、無いパス、
 *     flags の未知ビット、fstat が読み位置を動かさないこと、
 *     書き込み中の FAT ファイルで fstat とパス版 stat の
 *     どちらも実体の現在の大きさを返すことを確かめる
 *     (実体・OFD 分離、doc/file-lock-design.md 段0)。
 *     rootfs が付いていれば (/usr/bin/wm が見えれば) kfs の
 *     デバイス番号・実モード・uid/gid・inode と、別名が
 *     無いこと、/etc の FAT 同一性も確かめて
 *     "stattest rootfs ok" を出す。全部通れば "stattest ok"。
 *
 * test.sh シナリオ BQ がこのマーカーで判定する
 */

#define SYS_EXIT 3
#define SYS_OPEN 4
#define SYS_READ 5
#define SYS_CLOSE 6
#define SYS_CREATE 9
#define SYS_WRITE 10
#define SYS_UNLINK 12
#define SYS_LSEEK 17
#define SYS_FILE_MODE 61
#define SYS_FSTAT 64
#define SYS_STAT 65

#define S_IFREG 0100000
#define S_IFDIR 0040000
#define S_IFCHR 0020000
#define S_IFMT 0170000

/* カーネル固定レイアウト (doc/syscalls.md の stat の節)。
 * libc が struct stat へ写すときと同じ読み方をする */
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

static int fails;

static void check(int cond, const char *what)
{
    if (!cond) {
        write_str("stattest FAIL: ");
        write_str(what);
        write_str("\n");
        fails++;
    }
}

static long stat_path(const char *path, struct kstat *st)
{
    return syscall3(SYS_STAT, (long)path, (long)st, 0);
}

void _start(int argc, char **argv)
{
    struct kstat st, st2;
    char buf[16];
    long fd, n;
    (void)argc;
    (void)argv;
    fails = 0;

    /* RAM の通常ファイル: 種類・大きさ・モード・時刻不明 */
    check(stat_path("/hello.txt", &st) == 0, "stat hello");
    check(st.size == 64, "kstat size field");
    check((st.mode & S_IFMT) == S_IFREG, "hello is reg");
    check((st.mode & 0777) == 0644, "hello mode 0644");
    check(st.file_size > 0, "hello size");
    check(st.dev == 1 && st.ino != 0, "hello dev/ino");
    check(st.nlink == 1 && st.blksize == 4096, "hello nlink/blksize");
    check(st.mtime == 0 && (st.flags & 1) == 0, "hello mtime unknown");
    check(syscall3(SYS_FILE_MODE, (long)"/hello.txt", 0, 0) ==
              (long)(st.mode & 0777),
          "file_mode matches stat");

    /* 実行可能ファイル: 実行ビットと file_mode の一致 */
    check(stat_path("/bin/uname", &st) == 0, "stat uname");
    check((st.mode & S_IFMT) == S_IFREG &&
              (st.mode & 0111) != 0,
          "uname exec bit");
    check(syscall3(SYS_FILE_MODE, (long)"/bin/uname", 0, 0) ==
              (long)(st.mode & 0777),
          "uname file_mode matches");

    /* ディレクトリとマウント点 */
    check(stat_path("/bin", &st) == 0 &&
              (st.mode & S_IFMT) == S_IFDIR && st.nlink == 2,
          "stat /bin dir");
    check(stat_path("/", &st) == 0 &&
              (st.mode & S_IFMT) == S_IFDIR && st.ino == 1,
          "stat root");
    check(stat_path("/dev", &st) == 0 &&
              (st.mode & S_IFMT) == S_IFDIR,
          "stat /dev point");
    check(stat_path("/mnt/sd", &st) == 0 &&
              (st.mode & S_IFMT) == S_IFDIR,
          "stat /mnt/sd point");
    check(stat_path("/usr", &st) == 0 &&
              (st.mode & S_IFMT) == S_IFDIR,
          "stat /usr point");
    check(stat_path("/etc", &st) == 0 &&
              (st.mode & S_IFMT) == S_IFDIR,
          "stat /etc point");
    check(stat_path("/mnt", &st) == 0 &&
              (st.mode & S_IFMT) == S_IFDIR && st.dev == 1,
          "stat /mnt trunk");
    check(stat_path("/tmp", &st) == 0 &&
              (st.mode & S_IFMT) == S_IFDIR &&
              (st.mode & 0777) == 0777,
          "stat /tmp trunk");
    /* 旧入口 /sd は無い (移行期間 0 で付け替えた) */
    check(stat_path("/sd", &st) == -1, "stat /sd gone");

    /* /dev のデバイスと標準 fd */
    check(stat_path("/dev/null", &st) == 0 &&
              (st.mode & S_IFMT) == S_IFCHR &&
              (st.mode & 0777) == 0666 && st.file_size == 0,
          "stat /dev/null chr");
    check(syscall3(SYS_FSTAT, 0, (long)&st, 0) == 0 &&
              (st.mode & S_IFMT) == S_IFCHR,
          "fstat stdin chr");
    check(syscall3(SYS_FSTAT, 1, (long)&st, 0) == 0 &&
              (st.mode & S_IFMT) == S_IFCHR &&
              (st.mode & 0777) == 0666,
          "fstat stdout chr");

    /* 閉じた fd・無いパス・flags の未知ビット */
    fd = syscall3(SYS_OPEN, (long)"/hello.txt", 0, 0);
    check(fd >= 3, "open hello");
    check(syscall3(SYS_CLOSE, fd, 0, 0) == 0, "close hello");
    check(syscall3(SYS_FSTAT, fd, (long)&st, 0) == -1,
          "fstat closed fd");
    check(stat_path("/nosuchfile", &st) == -1, "stat missing");
    check(syscall3(SYS_STAT, (long)"/hello.txt", (long)&st, 1) == -1,
          "stat flags bit0 reserved");
    check(syscall3(SYS_STAT, (long)"/hello.txt", (long)&st, 2) == -1,
          "stat flags unknown");

    /* fstat は読み位置を動かさない (lseek 往復との差) */
    fd = syscall3(SYS_OPEN, (long)"/hello.txt", 0, 0);
    check(fd >= 3, "reopen hello");
    n = syscall3(SYS_READ, fd, (long)buf, 5);
    check(n == 5, "read 5");
    check(syscall3(SYS_FSTAT, fd, (long)&st, 0) == 0 &&
              (st.mode & S_IFMT) == S_IFREG,
          "fstat hello fd");
    check(syscall3(SYS_LSEEK, fd, 0, 1) == 5,
          "fstat keeps position");
    syscall3(SYS_CLOSE, fd, 0, 0);

    /* 書き込み中の FAT ファイル: fstat もパス版も実体の
     * 現在の大きさ (目録項への確定は close / fsync) */
    syscall3(SYS_UNLINK, (long)"/mnt/sd/STAT.TXT", 0, 0);
    fd = syscall3(SYS_CREATE, (long)"/mnt/sd/STAT.TXT", 0, 0);
    check(fd >= 3, "create /mnt/sd/STAT.TXT");
    if (fd >= 3) {
        check(syscall3(SYS_WRITE, fd, (long)"0123456789", 10) == 10,
              "write STAT.TXT");
        check(syscall3(SYS_FSTAT, fd, (long)&st, 0) == 0 &&
                  st.file_size == 10 && st.dev == 3,
              "fstat fat current size");
        check(stat_path("/mnt/sd/STAT.TXT", &st2) == 0 &&
                  st2.file_size == 10,
              "stat fat current size while writing");
        check(st.ino == st2.ino && st.dev == st2.dev,
              "fat ino matches path/fd");
        syscall3(SYS_CLOSE, fd, 0, 0);
        check(stat_path("/mnt/sd/STAT.TXT", &st2) == 0 &&
                  st2.file_size == 10,
              "stat fat size after close");
        syscall3(SYS_UNLINK, (long)"/mnt/sd/STAT.TXT", 0, 0);
    }

    /* rootfs が付いていれば kfs の詳細も確かめる。
     * 旧カード互換の FAT KOSABA/ へ落ちた場合は
     * デバイス番号 3 で、そちらの同一性を見る */
    if (stat_path("/usr/bin/wm", &st) == 0) {
        check((st.mode & S_IFMT) == S_IFREG &&
                  (st.mode & 0111) != 0 && st.file_size > 0,
              "stat /usr/bin/wm");
        if (st.dev == 5) {
            /* kfs: 実モード・uid/gid・inode、別名は無い */
            check((st.mode & 0777) == 0755 && st.ino > 1,
                  "wm kfs mode/ino");
            check(st.reserved[0] == 0 && st.reserved[1] == 0,
                  "wm kfs uid/gid");
            check(st.blksize == 4096, "wm kfs blksize");
            check(stat_path("/usr/bin/WM.ELF", &st2) == -1,
                  "wm no alias in kfs");
            check(stat_path("/usr", &st) == 0 && st.dev == 5 &&
                      st.ino == 1 && (st.mode & S_IFMT) == S_IFDIR,
                  "usr kfs root inode");
        } else {
            check(st.dev == 3 && st.ino != 0, "wm dev/ino");
            check(stat_path("/mnt/sd/KOSABA/bin/wm", &st2) == 0 &&
                      st2.dev == st.dev && st2.ino == st.ino,
                  "wm identity /usr vs /mnt/sd");
        }
        check(stat_path("/etc", &st) == 0 &&
                  stat_path("/mnt/sd/ETC", &st2) == 0 &&
                  st.dev == st2.dev && st.ino == st2.ino,
              "etc point identity");
        if (fails == 0) {
            write_str("stattest rootfs ok\n");
        }
    }

    if (fails == 0) {
        write_str("stattest ok\n");
        syscall3(SYS_EXIT, 0, 0, 0);
    }
    syscall3(SYS_EXIT, 1, 0, 0);
}

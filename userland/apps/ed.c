/* ed.c -- 最小の行エディタ (ユーザープログラム、VT 週末版 W4)
 *
 *   run ed <ファイル>
 *
 * ファイルを読み込んで (無ければ空から) 行単位で編集する。
 * コマンド (N は行番号の接頭辞、1 始まり):
 *   [N]a   N 行目の後に追加 (無指定は末尾)。入力モードに入り、
 *          "." だけの行で終わる
 *   [N]i   N 行目の前に挿入 (無指定は 1 行目)。入力モード、同上
 *   [N]d   N 行目を削除 (無指定は末尾の行)
 *   p      全行を行番号つきで表示
 *   w      ファイルへ保存し、書いたバイト数を表示
 *   q      終了。未保存の変更があれば 1 回だけ警告して止める
 * 分からないコマンドには "?" を返す (ed の作法)。
 * 行は最大 256 行、各行 127 文字まで。
 */

#define SYS_PUTC 1
#define SYS_GETC 2
#define SYS_EXIT 3
#define SYS_OPEN 4
#define SYS_READ 5
#define SYS_CLOSE 6
#define SYS_CREATE 9
#define SYS_WRITE 10

#define MAX_LINES 256
#define LINE_MAX 128

static char lines[MAX_LINES][LINE_MAX];
static int nlines;
static int dirty;
static char pathbuf[128];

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
static long getc_(void) { return syscall3(SYS_GETC, 0, 0, 0); }

static void puts_(const char *s)
{
    while (*s != '\0') {
        putc_(*s);
        s++;
    }
}

static void exit_(long status)
{
    syscall3(SYS_EXIT, status, 0, 0);
    for (;;) {
    }
}

static int strlen_(const char *s)
{
    int n = 0;
    while (s[n] != '\0')
        n++;
    return n;
}

static void strcpy_(char *dst, const char *src)
{
    while (*src != '\0') {
        *dst = *src;
        dst++;
        src++;
    }
    *dst = '\0';
}

static void putnum(long v)
{
    char buf[20];
    int i = 0;
    if (v == 0) {
        putc_('0');
        return;
    }
    while (v > 0) {
        buf[i] = (char)('0' + (v % 10));
        i++;
        v /= 10;
    }
    while (i > 0) {
        i--;
        putc_(buf[i]);
    }
}

/* 1 行読む (エコーつき)。Nish の readline と同じ作法:
 * 行末は \r でも \n でもよく、消去は 0x08 と 0x7F の両方、
 * ESC シーケンスは読み飛ばす */
static void readline(char *buf)
{
    int n = 0;
    for (;;) {
        long c = getc_();
        if (c == 0x1B) { /* 矢印キーなど: 続きを読み飛ばす */
            long c2 = getc_();
            if (c2 == '[') {
                getc_();
            }
            continue;
        }
        if (c == '\r' || c == '\n') {
            putc_('\n');
            break;
        }
        if (c == 0x7F || c == 0x08) {
            if (n > 0) {
                n--;
                putc_('\b');
                putc_(' ');
                putc_('\b');
            }
            continue;
        }
        if (c < 0x20) {
            continue;
        }
        if (n < LINE_MAX - 1) {
            buf[n] = (char)c;
            n++;
            putc_((char)c);
        }
    }
    buf[n] = '\0';
}

/* ファイルを読み、行に割る。読んだバイト数を返す
 * (ファイルが無ければ -1) */
static long load_file(const char *path)
{
    static char buf[8192];
    long fd = syscall3(SYS_OPEN, (long)path, 0, 0);
    long total = 0;
    int linelen = 0;
    if (fd < 0) {
        return -1;
    }
    for (;;) {
        long r = syscall3(SYS_READ, fd, (long)(buf + total),
                          (long)sizeof(buf) - total);
        if (r <= 0) {
            break;
        }
        total += r;
        if (total >= (long)sizeof(buf)) {
            break;
        }
    }
    syscall3(SYS_CLOSE, fd, 0, 0);
    nlines = 0;
    for (long i = 0; i < total; i++) {
        char c = buf[i];
        if (c == '\n') {
            lines[nlines][linelen] = '\0';
            nlines++;
            linelen = 0;
            if (nlines >= MAX_LINES) {
                break;
            }
            continue;
        }
        if (c == '\r') {
            continue;
        }
        if (linelen < LINE_MAX - 1) {
            lines[nlines][linelen] = c;
            linelen++;
        }
    }
    if (linelen > 0 && nlines < MAX_LINES) {
        lines[nlines][linelen] = '\0';
        nlines++;
    }
    return total;
}

/* pos (0 始まり) の位置に 1 行差し込む */
static void insert_line(int pos, const char *text)
{
    if (nlines >= MAX_LINES) {
        puts_("ed: too many lines\n");
        return;
    }
    for (int i = nlines; i > pos; i--) {
        strcpy_(lines[i], lines[i - 1]);
    }
    strcpy_(lines[pos], text);
    nlines++;
    dirty = 1;
}

/* 入力モード: "." だけの行まで読み、pos から差し込む */
static void input_mode(int pos)
{
    char buf[LINE_MAX];
    for (;;) {
        readline(buf);
        if (buf[0] == '.' && buf[1] == '\0') {
            break;
        }
        insert_line(pos, buf);
        pos++;
    }
}

static void cmd_print(void)
{
    for (int i = 0; i < nlines; i++) {
        putnum(i + 1);
        puts_(": ");
        puts_(lines[i]);
        putc_('\n');
    }
}

static void cmd_write(void)
{
    long fd = syscall3(SYS_CREATE, (long)pathbuf, 0, 0);
    long total = 0;
    if (fd < 0) {
        puts_("ed: cannot write\n");
        return;
    }
    for (int i = 0; i < nlines; i++) {
        int len = strlen_(lines[i]);
        syscall3(SYS_WRITE, fd, (long)lines[i], len);
        syscall3(SYS_WRITE, fd, (long)"\n", 1);
        total += len + 1;
    }
    syscall3(SYS_CLOSE, fd, 0, 0);
    putnum(total);
    putc_('\n');
    dirty = 0;
}

__attribute__((section(".text.start")))
void _start(int argc, char **argv)
{
    char cmd[LINE_MAX];
    int warned = 0;
    long n;

    if (argc < 2) {
        puts_("usage: ed <file>\n");
        exit_(2);
    }
    strcpy_(pathbuf, argv[1]);
    n = load_file(pathbuf);
    if (n < 0) {
        puts_("ed: new file\n");
        nlines = 0;
    } else {
        putnum(n);
        putc_('\n');
    }
    dirty = 0;

    for (;;) {
        char *p;
        long addr = -1;
        char op;

        readline(cmd);
        p = cmd;
        while (*p == ' ') {
            p++;
        }
        if (*p >= '0' && *p <= '9') {
            addr = 0;
            while (*p >= '0' && *p <= '9') {
                addr = addr * 10 + (*p - '0');
                p++;
            }
        }
        op = *p;
        if (op == '\0') {
            continue;
        }
        if (op == 'a') {
            /* 無指定は末尾。N は「その行の後」なので 0 始まりの
             * 位置は N そのもの */
            long pos = (addr < 0) ? nlines : addr;
            if (pos < 0 || pos > nlines) {
                puts_("?\n");
                continue;
            }
            input_mode((int)pos);
        } else if (op == 'i') {
            /* 無指定は 1 行目。位置は N-1 */
            long pos = (addr < 0) ? 0 : addr - 1;
            if (pos < 0 || pos > nlines) {
                puts_("?\n");
                continue;
            }
            input_mode((int)pos);
        } else if (op == 'd') {
            long idx = (addr < 0) ? nlines - 1 : addr - 1;
            if (idx < 0 || idx >= nlines) {
                puts_("?\n");
                continue;
            }
            for (long i = idx; i < nlines - 1; i++) {
                strcpy_(lines[i], lines[i + 1]);
            }
            nlines--;
            dirty = 1;
        } else if (op == 'p') {
            cmd_print();
        } else if (op == 'w') {
            cmd_write();
            warned = 0;
        } else if (op == 'q') {
            if (dirty && !warned) {
                puts_("ed: not saved (q again to quit)\n");
                warned = 1;
                continue;
            }
            exit_(0);
        } else {
            puts_("?\n");
        }
    }
}

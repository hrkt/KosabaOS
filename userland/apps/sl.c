/* sl.c -- ls と打ち間違えた人のための蒸気機関車
 *
 *   sl [-a] [-l] [-F] [-s ms]
 *     機関車が画面を右から左へ横切る。-a は事故
 *     (乗客が騒ぐ)、-l は小さい機関車、-F は飛ぶ。
 *     -s は 1 コマごとの待ちをミリ秒で指定する
 *     (-s 50 で従来の速さ)。既定は待ちなしの
 *     最大スピードで、描画が追いつく限りの速さで
 *     横切る。-s 0 も最大スピード。
 *
 * Unix のジョークソフト sl の「打ち間違いに機関車」
 * という趣向だけを借りた自作で、絵もコードもここで
 * 書いたもの (既存実装は参照していない)。素の名前 sl を
 * 使うのは、名前そのものがジョーク (ls の打ち間違い)
 * で、別名にすると趣向が消えるため。自作例外として
 * man sl にも明記する。Caps Lock のまま ls と打った
 * とき用に、同じ ELF が大文字 LS としても登録される
 * (kernel/common/fs.c と rootfs マニフェスト)。
 *
 * 描画は CSI (ESC [ ...) の最小セットだけを使う:
 * 画面クリア、カーソル位置指定、行末消去。シリアル先の
 * ホスト端末と Web デモは端末側が解釈し、LCD / OLED は
 * 画面層核 screen.c が解釈する (2026-12-21 に CSI
 * 最小セットを入れた)。端末サイズは環境変数 COLUMNS /
 * LINES を見て、無ければ TERM=dumb (OLED) は 21x8、
 * それ以外は LCD 端末に合わせた 53x24 を既定にする。
 * シリアル先がもっと広いときは COLUMNS を export する。
 *
 * Ctrl-C は捕捉設定にして画面を片付けてから終わる。
 * 待ちがあるときは sleep_ms の -4 (EINTR) で気づき、
 * 最大スピード (待ちなし) のときは毎コマ
 * sig_disposition の保留確認 (a1 = 3) で気づく。
 */

#define SYS_WRITE 10
#define SYS_EXIT 3
#define SYS_SIG_DISPOSITION 28
#define SYS_SLEEP_MS 34

#define SIGINT 2
#define SIG_CAPTURE 2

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

/* 出力は 1 フレーム分を溜めて write 1 回で出す
 * (putc を文字数だけ繰り返すとシリアルで遅い) */
static char outbuf[8192];
static int outlen;

static void out_flush(void)
{
    int done = 0;
    while (done < outlen) {
        long w = syscall3(SYS_WRITE, 1, (long)(outbuf + done),
                          outlen - done);
        if (w <= 0)
            break;
        done += (int)w;
    }
    outlen = 0;
}

static void out_c(char c)
{
    if (outlen >= (int)sizeof(outbuf))
        out_flush();
    outbuf[outlen++] = c;
}

static void out_s(const char *s)
{
    while (*s != '\0') {
        out_c(*s);
        s++;
    }
}

static void out_dec(int v)
{
    char buf[12];
    int n = 0;
    if (v == 0) {
        out_c('0');
        return;
    }
    while (v > 0) {
        buf[n++] = (char)('0' + v % 10);
        v /= 10;
    }
    while (n > 0)
        out_c(buf[--n]);
}

/* CSI row;col H (1 起算) */
static void out_goto(int row, int col)
{
    out_s("\x1b[");
    out_dec(row + 1);
    out_c(';');
    out_dec(col + 1);
    out_c('H');
}

static int slen(const char *s)
{
    int n = 0;
    while (s[n] != '\0')
        n++;
    return n;
}

static int seq(const char *a, const char *b)
{
    int i = 0;
    while (a[i] != '\0' && a[i] == b[i])
        i++;
    return a[i] == b[i];
}

/* 環境変数を引く (入口 envp を直接見る。libc は使わない
 * アプリの流儀) */
static const char *env_get(char **envp, const char *name)
{
    int i, j;
    if (envp == 0)
        return 0;
    for (i = 0; envp[i] != 0; i++) {
        for (j = 0; name[j] != '\0'; j++) {
            if (envp[i][j] != name[j])
                break;
        }
        if (name[j] == '\0' && envp[i][j] == '=')
            return envp[i] + j + 1;
    }
    return 0;
}

static int env_dec(char **envp, const char *name, int dflt)
{
    const char *v = env_get(envp, name);
    int n = 0;
    if (v == 0 || *v == '\0')
        return dflt;
    while (*v >= '0' && *v <= '9') {
        n = n * 10 + (*v - '0');
        v++;
    }
    if (n <= 0)
        return dflt;
    return n;
}

/* 機関車の絵。ここで描いたもの。煙は 3 コマ、車輪は
 * 2 コマで回す。-a のときは窓の乗客が騒ぐ行に替わる */
static const char *const smoke_big[3][3] = {
    {
        "        (   )    (    )     (   )",
        "       (  o  )  (  o   )   (  o  )",
        "        (___)    (____)     (___)",
    },
    {
        "       (    )   (     )    (    )",
        "      (  o   ) (   o   )  (   o  )",
        "       (____)    (_____)    (____)",
    },
    {
        "        (   )    (    )     (   )",
        "       (   o )  (    o  )   (   o )",
        "        (___)    (____)     (___)",
    },
};

static const char *const train_big[] = {
    "          ||",
    "         _||_        __________________",
    "        |    |______|  []  []  []  []  |",
    "        |    |      |__________________|",
    "        |    |  ____   K O S A B A     |",
    "      __|____|_|____|__________________|__",
    "     /   __      __      __      __       \\",
    "    |   (  )    (  )    (  )    (  )      |",
    "     \\__(__)____(__)____(__)____(__)______/",
};
#define TRAIN_BIG_ROWS 9

static const char *const train_big_accident[] = {
    "          ||              !  help!  !",
    "         _||_        __________________",
    "        |    |______| \\o/ \\o/ \\o/ \\o/ |",
    "        |    |      |__________________|",
    "        |    |  ____   K O S A B A     |",
    "      __|____|_|____|__________________|__",
    "     /   __      __      __      __       \\",
    "    |   (  )    (  )    (  )    (  )      |",
    "     \\__(__)____(__)____(__)____(__)______/",
};

/* 車輪のスポークが回る 2 コマ目 (下 2 行だけ替える) */
static const char *const wheels_big_alt[] = {
    "    |   (o )    ( o)    (o )    ( o)      |",
    "     \\__(__)____(__)____(__)____(__)______/",
};

static const char *const smoke_small[3][2] = {
    { "   (  )  (   )", "    \\/    \\/" },
    { "  (   ) (    )", "   \\/    \\/" },
    { "   (  )  (   )", "    \\/    \\/" },
};

static const char *const train_small[] = {
    "   _||_    __________",
    "  |    |__| [] [] [] |",
    "  |    |  |__________|",
    "__|____|______________|_",
    "/  __     __     __     \\",
    "| (  )   (  )   (  )    |",
    "\\_(__)___(__)___(__)____/",
};
#define TRAIN_SMALL_ROWS 7

static const char *const train_small_accident[] = {
    "   _||_    __________   !",
    "  |    |__|\\o/\\o/\\o/ |",
    "  |    |  |__________|",
    "__|____|______________|_",
    "/  __     __     __     \\",
    "| (  )   (  )   (  )    |",
    "\\_(__)___(__)___(__)____/",
};

static const char *const wheels_small_alt[] = {
    "| (o )   ( o)   (o )    |",
    "\\_(__)___(__)___(__)____/",
};

/* 1 行を、左端 x (負でもよい) から画面幅 cols に
 * 収まる分だけ出す */
static void draw_row(int row, int x, const char *s, int cols)
{
    int i;
    int start = 0;
    int col = x;
    if (x < 0) {
        start = -x;
        col = 0;
    }
    out_goto(row, col);
    for (i = start; s[i] != '\0' && col < cols; i++, col++)
        out_c(s[i]);
    out_s("\x1b[K"); /* 行末までの残りを消す */
}

static void exit_(long status)
{
    out_flush();
    syscall3(SYS_EXIT, status, 0, 0);
    for (;;) {
    }
}

/* 画面を片付けて終わる。ESC c (RIS、端末リセット) は
 * xmas と同じ Web デモ対策: xterm.js の表示スクロール
 * 位置が画面クリアだけでは戻らず、終了後のプロンプト
 * 表示と実際に打てる場所が縦にずれて見えるため
 * (2026-12-25)。LCD / OLED の画面層核 screen.c は
 * ESC c を読み捨てるので、後ろの画面クリアとカーソル
 * ホームでそちらも片付く */
static void cleanup_exit(long status)
{
    out_s("\x1b" "c\x1b[2J\x1b[H");
    exit_(status);
}

static void usage(void)
{
    out_s("usage: sl [-a] [-l] [-F] [-s ms]\n");
    exit_(1);
}

/* -s の値を読む。0〜10000 の十進数だけを受け付け、
 * それ以外 (空、符号、末尾のごみ、上限超え) は -1 */
static int parse_ms(const char *s)
{
    int n = 0;
    int i;
    if (s[0] == '\0')
        return -1;
    for (i = 0; s[i] != '\0'; i++) {
        if (s[i] < '0' || s[i] > '9')
            return -1;
        n = n * 10 + (s[i] - '0');
        if (n > 10000)
            return -1;
    }
    return n;
}

__attribute__((section(".text.start")))
void _start(int argc, char **argv, char **envp)
{
    int accident = 0;
    int little = 0;
    int fly = 0;
    int delay_ms = 0; /* 既定は待ちなし = 最大スピード */
    int i;
    int cols, rows;
    int smoke_rows, train_rows, width;
    int x, frame;
    const char *term;

    for (i = 1; i < argc; i++) {
        const char *a = argv[i];
        int j;
        if (a[0] != '-' || a[1] == '\0')
            usage();
        for (j = 1; a[j] != '\0'; j++) {
            if (a[j] == 'a')
                accident = 1;
            else if (a[j] == 'l')
                little = 1;
            else if (a[j] == 'F')
                fly = 1;
            else if (a[j] == 's') {
                /* -s50 でも -s 50 でもよい。繰り返したら
                 * 後勝ち。値の分だけこの引数は終わり */
                const char *v = a + j + 1;
                if (*v == '\0') {
                    if (i + 1 >= argc)
                        usage();
                    v = argv[++i];
                }
                delay_ms = parse_ms(v);
                if (delay_ms < 0)
                    usage();
                break;
            } else
                usage();
        }
    }

    term = env_get(envp, "TERM");
    if (term != 0 && seq(term, "dumb")) {
        cols = env_dec(envp, "COLUMNS", 21);
        rows = env_dec(envp, "LINES", 8);
        little = 1; /* OLED には小さい機関車 */
    } else {
        cols = env_dec(envp, "COLUMNS", 53);
        rows = env_dec(envp, "LINES", 24);
    }
    if (cols < 10)
        cols = 10;
    if (cols > 200)
        cols = 200;
    if (rows < 5)
        rows = 5;
    if (rows > 60)
        rows = 60;

    smoke_rows = little ? 2 : 3;
    train_rows = little ? TRAIN_SMALL_ROWS : TRAIN_BIG_ROWS;
    width = 0;
    for (i = 0; i < train_rows; i++) {
        const char *s = little ? train_small[i] : train_big[i];
        if (slen(s) > width)
            width = slen(s);
    }

    /* Ctrl-C は捕捉して、画面を片付けてから終わる */
    syscall3(SYS_SIG_DISPOSITION, SIGINT, SIG_CAPTURE, 0);

    out_s("\x1b[2J"); /* 画面クリア */
    out_flush();

    frame = 0;
    for (x = cols; x > -width; x--, frame++) {
        int base = rows - train_rows - 2;
        int r;
        long slept;
        if (fly) {
            /* 右下から左上へ斜めに上がる */
            int rise = (cols - x) * (rows - train_rows) /
                       (cols + width);
            base -= rise;
        }
        if (base < smoke_rows)
            base = smoke_rows;
        if (base + train_rows > rows)
            base = rows - train_rows;

        for (r = 0; r < smoke_rows; r++) {
            const char *s = little
                ? smoke_small[frame % 3][r]
                : smoke_big[frame % 3][r];
            if (base - smoke_rows + r >= 0)
                draw_row(base - smoke_rows + r, x, s, cols);
        }
        for (r = 0; r < train_rows; r++) {
            const char *s;
            if (little)
                s = accident ? train_small_accident[r]
                             : train_small[r];
            else
                s = accident ? train_big_accident[r]
                             : train_big[r];
            /* 車輪の行は 1 コマおきにスポークを替える */
            if ((frame % 2) == 1 && r >= train_rows - 2) {
                int wi = r - (train_rows - 2);
                s = little ? wheels_small_alt[wi]
                           : wheels_big_alt[wi];
            }
            draw_row(base + r, x, s, cols);
        }
        /* 線路 */
        if (base + train_rows < rows) {
            out_goto(base + train_rows, 0);
            for (i = 0; i < cols; i++)
                out_c((i % 4 == 0) ? '+' : '-');
        }
        out_flush();

        if (delay_ms > 0) {
            slept = syscall3(SYS_SLEEP_MS, delay_ms, 0, 0);
            if (slept == -4) {
                /* Ctrl-C: 画面を片付けて終わる */
                cleanup_exit(130);
            }
        } else if (syscall3(SYS_SIG_DISPOSITION, SIGINT, 3, 0)
                   == 1) {
            /* 最大スピードでは待ちが無いので、毎コマ
             * 保留シグナルを確認する (a1 = 3 は確認と
             * 消去)。Ctrl-C なら画面を片付けて終わる */
            cleanup_exit(130);
        }
    }

    /* 横切り終わり: 画面を消してプロンプトへ返す */
    cleanup_exit(0);
}

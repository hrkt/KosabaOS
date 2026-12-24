/* xmas.c -- クリスマスツリーに雪が降るジョークコマンド
 *
 *   xmas [-c] [-s ms] [-n frames]
 *     画面中央の ASCII art のツリーに雪が降る。
 *     -s は 1 コマごとの待ちをミリ秒で指定する
 *     (既定 100)。-n はコマ数 (既定 150、既定の
 *     速さで約 15 秒)。-c は色なし。Ctrl-C で
 *     画面を片付けて終わる。
 *
 * sl と同じく、絵もコードもここで書いた自作の
 * ジョークコマンド (既存実装は参照していない)。
 * 素の名前 xmas を使うのは、名前そのものが
 * ジョークの趣向で、別名にすると伝わらないため。
 * 自作例外として man xmas にも明記する。
 *
 * 描画は CSI (ESC [ ...) の最小セット (画面クリア、
 * カーソル位置指定、行末消去) と、任意で ANSI
 * カラーを使う。色シーケンスは画面層核 screen.c が
 * 読み捨てるので LCD / OLED でも壊れず、色なしでも
 * 絵として成立する。端末サイズは環境変数 COLUMNS /
 * LINES を見て、無ければ TERM=dumb (OLED) は 21x8、
 * それ以外は LCD 端末に合わせた 53x24 を既定にする
 * (sl と同じ割り切り)。
 *
 * 雪の乱数の種は uptime と PID から取るので毎回
 * 降り方が変わる。環境変数 XMAS_SEED があれば
 * その値で固定する (テストの再現性用)。
 */

#define SYS_EXIT 3
#define SYS_WRITE 10
#define SYS_SIG_DISPOSITION 28
#define SYS_UPTIME 31
#define SYS_SLEEP_MS 34
#define SYS_GETPID 83

#define SIGINT 2
#define SIG_CAPTURE 2

#define MAX_COLS 200
#define MAX_ROWS 60
#define MAX_FLAKES 220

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
 * (sl と同じ作法) */
static char outbuf[32768];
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

/* 環境変数を引く (入口 envp を直接見る) */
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

/* 0〜max の十進数だけを受け付け、それ以外
 * (空、符号、末尾のごみ、上限超え) は -1 */
static int parse_num(const char *s, int max)
{
    int n = 0;
    int i;
    if (s[0] == '\0')
        return -1;
    for (i = 0; s[i] != '\0'; i++) {
        if (s[i] < '0' || s[i] > '9')
            return -1;
        n = n * 10 + (s[i] - '0');
        if (n > max)
            return -1;
    }
    return n;
}

static void exit_(long status)
{
    out_flush();
    syscall3(SYS_EXIT, status, 0, 0);
    for (;;) {
    }
}

static void usage(int status)
{
    out_s("usage: xmas [-c] [-s ms] [-n frames]\n");
    exit_(status);
}

/* xorshift32。雪の位置決めだけなのでこれで足りる */
static unsigned int rng_state;

static unsigned int rng_next(void)
{
    unsigned int x = rng_state;
    x ^= x << 13;
    x ^= x >> 17;
    x ^= x << 5;
    rng_state = x;
    return x;
}

static int rng_below(int n)
{
    return (int)(rng_next() % (unsigned int)n);
}

/* 画面は文字と色のキャンバスに組んでから出す。
 * 雪を先に置き、ツリーで上書きするので、雪片は
 * ツリーの後ろを通る形になる */
static char canvas[MAX_ROWS][MAX_COLS];
static unsigned char canvas_color[MAX_ROWS][MAX_COLS];
static int cols, rows, use_color;
static int ground_row; /* 地面の行 (その下がメッセージ) */
static unsigned char pile[MAX_COLS]; /* 積もった雪の量 */

struct flake {
    int x, y;
    int phase;   /* 落ちるコマの位相 */
    int divisor; /* 何コマに 1 行落ちるか */
    char ch;     /* '.' か '*' */
};
static struct flake flakes[MAX_FLAKES];
static int nflakes;

static void canvas_put(int x, int y, char c, int color)
{
    if (x < 0 || x >= cols || y < 0 || y >= rows)
        return;
    canvas[y][x] = c;
    canvas_color[y][x] = (unsigned char)color;
}

static void flakes_init(void)
{
    int i;
    nflakes = cols * rows / 24;
    if (nflakes < 24)
        nflakes = 24;
    if (nflakes > MAX_FLAKES)
        nflakes = MAX_FLAKES;
    for (i = 0; i < nflakes; i++) {
        flakes[i].x = rng_below(cols);
        /* 最初から画面全体に降っている形にする */
        flakes[i].y = rng_below(ground_row);
        flakes[i].phase = rng_below(3);
        flakes[i].divisor = 2 + rng_below(2);
        flakes[i].ch = (rng_below(4) == 0) ? '*' : '.';
    }
}

static void flakes_update(int frame)
{
    int i;
    for (i = 0; i < nflakes; i++) {
        struct flake *f = &flakes[i];
        int sway;
        if ((frame + f->phase) % f->divisor != 0)
            continue;
        f->y++;
        /* 横揺れ。端では反対側へ回り込む */
        sway = rng_below(4);
        if (sway == 0)
            f->x--;
        else if (sway == 1)
            f->x++;
        if (f->x < 0)
            f->x = cols - 1;
        if (f->x >= cols)
            f->x = 0;
        if (f->y >= ground_row) {
            /* 地面に着いたら積もらせて、上から降り直す */
            if (pile[f->x] < 250)
                pile[f->x]++;
            f->x = rng_below(cols);
            f->y = 0;
            f->phase = rng_below(3);
            f->divisor = 2 + rng_below(2);
            f->ch = (rng_below(4) == 0) ? '*' : '.';
        }
    }
}

/* 飾りの色。コマごとに少しずつずらして瞬かせる */
static const int ornament_colors[4] = { 91, 93, 96, 95 };

static void draw_tree(int frame)
{
    int cx = cols / 2;
    int star_row = (rows >= 16) ? 1 : 0;
    int foliage_top = star_row + 1;
    int trunk_rows = (rows >= 16) ? 2 : 1;
    int foliage_h = ground_row - trunk_rows - foliage_top;
    int max_half = cols / 2 - 2;
    int i, x, y;

    if (foliage_h < 1)
        foliage_h = 1;
    if (max_half > foliage_h - 1)
        max_half = foliage_h - 1;
    if (max_half < 0)
        max_half = 0;

    /* 星。両脇の点が瞬く */
    canvas_put(cx, star_row, '*', 93);
    if ((frame % 8) < 4) {
        canvas_put(cx - 2, star_row, '.', 93);
        canvas_put(cx + 2, star_row, '.', 93);
    }

    /* 枝葉。三角形に広がり、縁は / と \、中は *。
     * 飾り o と明かり + は座標のハッシュで散らす
     * ので、コマが進んでも位置は動かない */
    for (i = 0; i < foliage_h; i++) {
        int half = (foliage_h > 1)
            ? i * max_half / (foliage_h - 1) : 0;
        y = foliage_top + i;
        for (x = cx - half; x <= cx + half; x++) {
            char c = '*';
            int color = 32;
            int hash = (x * 37 + y * 17) % 11;
            int hash2 = (x * 13 + y * 29) % 17;
            if (half > 0 && x == cx - half)
                c = '/';
            else if (half > 0 && x == cx + half)
                c = '\\';
            else if (hash == 0) {
                c = 'o';
                color = ornament_colors
                    [(x + y + frame / 5) % 4];
            } else if (hash2 == 0) {
                c = '+';
                color = ornament_colors
                    [(x * 2 + y + frame / 5 + 1) % 4];
            }
            canvas_put(x, y, c, color);
        }
    }

    /* 幹 */
    for (i = 0; i < trunk_rows; i++) {
        y = ground_row - trunk_rows + i;
        if (cols >= 15) {
            canvas_put(cx - 1, y, '#', 33);
            canvas_put(cx, y, '#', 33);
            canvas_put(cx + 1, y, '#', 33);
        } else {
            canvas_put(cx, y, '#', 33);
        }
    }

    /* 幹の両脇のプレゼント (幅に余裕があるとき) */
    if (cols >= 34) {
        y = ground_row - 1;
        canvas_put(cx - 6, y, '[', 91);
        canvas_put(cx - 5, y, '+', 93);
        canvas_put(cx - 4, y, ']', 91);
        canvas_put(cx + 4, y, '[', 96);
        canvas_put(cx + 5, y, '+', 93);
        canvas_put(cx + 6, y, ']', 96);
    }
}

static void draw_scene(int frame)
{
    int x, y, i;
    const char *msg = "Merry Christmas!";
    int msg_len = slen(msg);

    for (y = 0; y < rows; y++)
        for (x = 0; x < cols; x++) {
            canvas[y][x] = ' ';
            canvas_color[y][x] = 0;
        }

    /* 雪 (ツリーの後ろ) */
    for (i = 0; i < nflakes; i++)
        canvas_put(flakes[i].x, flakes[i].y,
                   flakes[i].ch, 37);

    draw_tree(frame);

    /* 地面。積もるほど _ から .、* へ変わり、
     * 十分積もると 1 行上に雪の山が顔を出す */
    for (x = 0; x < cols; x++) {
        char c = '_';
        if (pile[x] >= 3)
            c = '*';
        else if (pile[x] >= 1)
            c = '.';
        canvas_put(x, ground_row, c, 37);
        if (pile[x] >= 6 && ground_row >= 1 &&
            canvas[ground_row - 1][x] == ' ')
            canvas_put(x, ground_row - 1, '^', 37);
    }

    /* 最下行のメッセージ */
    if (msg_len > cols)
        msg = "Merry Xmas!", msg_len = slen(msg);
    if (msg_len <= cols) {
        int start = (cols - msg_len) / 2;
        for (i = 0; i < msg_len; i++)
            canvas_put(start + i, rows - 1, msg[i], 91);
    }
}

/* キャンバスを 1 フレーム分として出す。行末の
 * 空白は省き、色は変わるときだけ切り替える */
static void render_frame(void)
{
    int x, y;
    for (y = 0; y < rows; y++) {
        int last = cols - 1;
        int color = 0;
        while (last >= 0 && canvas[y][last] == ' ')
            last--;
        out_goto(y, 0);
        for (x = 0; x <= last; x++) {
            int c = canvas_color[y][x];
            if (use_color && c != color) {
                out_s("\x1b[");
                out_dec(c);
                out_c('m');
                color = c;
            }
            out_c(canvas[y][x]);
        }
        if (use_color && color != 0)
            out_s("\x1b[0m");
        out_s("\x1b[K"); /* 行末までの残りを消す */
    }
    out_flush();
}

/* 画面を片付けて終わる (色とカーソルも戻す) */
static void cleanup_exit(long status)
{
    out_s("\x1b[0m\x1b[?25h\x1b[2J\x1b[H");
    exit_(status);
}

__attribute__((section(".text.start")))
void _start(int argc, char **argv, char **envp)
{
    int delay_ms = 100; /* 雪らしく、既定はゆっくり */
    int frames = 150;   /* 既定の速さで約 15 秒 */
    int i, frame;
    const char *term;
    const char *seed_env;

    use_color = 1;
    for (i = 1; i < argc; i++) {
        const char *a = argv[i];
        int j;
        if (a[0] != '-' || a[1] == '\0')
            usage(1);
        for (j = 1; a[j] != '\0'; j++) {
            if (a[j] == 'c') {
                use_color = 0;
            } else if (a[j] == 'h') {
                usage(0);
            } else if (a[j] == 's' || a[j] == 'n') {
                /* -s50 でも -s 50 でもよい。繰り返したら
                 * 後勝ち。値の分だけこの引数は終わり */
                const char *v = a + j + 1;
                int value;
                if (*v == '\0') {
                    if (i + 1 >= argc)
                        usage(1);
                    v = argv[++i];
                }
                value = parse_num(v, (a[j] == 's')
                                       ? 10000 : 100000);
                if (value < 0 || (a[j] == 'n' && value == 0))
                    usage(1);
                if (a[j] == 's')
                    delay_ms = value;
                else
                    frames = value;
                break;
            } else {
                usage(1);
            }
        }
    }

    term = env_get(envp, "TERM");
    if (term != 0 && seq(term, "dumb")) {
        cols = env_dec(envp, "COLUMNS", 21);
        rows = env_dec(envp, "LINES", 8);
    } else {
        cols = env_dec(envp, "COLUMNS", 53);
        rows = env_dec(envp, "LINES", 24);
    }
    if (cols < 10)
        cols = 10;
    if (cols > MAX_COLS)
        cols = MAX_COLS;
    if (rows < 5)
        rows = 5;
    if (rows > MAX_ROWS)
        rows = MAX_ROWS;
    ground_row = rows - 2;

    /* 雪の種。XMAS_SEED があれば固定、無ければ
     * uptime と PID から毎回変える */
    seed_env = env_get(envp, "XMAS_SEED");
    if (seed_env != 0 && seed_env[0] != '\0') {
        int v = parse_num(seed_env, 1000000000);
        rng_state = (v >= 0) ? (unsigned int)v + 1u
                             : 0x9e3779b9u;
    } else {
        long now = syscall3(SYS_UPTIME, 0, 0, 0);
        long pid = syscall3(SYS_GETPID, 0, 0, 0);
        rng_state = (unsigned int)now
            ^ (unsigned int)(pid * 2654435761L)
            ^ 0x9e3779b9u;
    }
    if (rng_state == 0)
        rng_state = 0x9e3779b9u;
    flakes_init();

    /* Ctrl-C は捕捉して、画面を片付けてから終わる */
    syscall3(SYS_SIG_DISPOSITION, SIGINT, SIG_CAPTURE, 0);

    out_s("\x1b[2J\x1b[?25l"); /* 画面クリア、カーソル隠し */
    out_flush();

    for (frame = 0; frame < frames; frame++) {
        draw_scene(frame);
        render_frame();
        flakes_update(frame);

        if (delay_ms > 0) {
            long slept = syscall3(SYS_SLEEP_MS, delay_ms,
                                  0, 0);
            if (slept == -4)
                cleanup_exit(130); /* Ctrl-C */
        } else if (syscall3(SYS_SIG_DISPOSITION, SIGINT,
                            3, 0) == 1) {
            /* 待ちなしでは毎コマ保留シグナルを確認する
             * (a1 = 3 は確認と消去。sl と同じ作法) */
            cleanup_exit(130);
        }
    }

    /* 降り終わり: 画面を消してプロンプトへ返す */
    cleanup_exit(0);
}

/* xmas.c -- クリスマスツリーに雪が降るジョークコマンド
 *
 *   xmas [-c] [-q] [-s ms] [-n frames]
 *     画面中央の ASCII art のツリーに雪が降る。
 *     -s は 1 コマごとの待ちをミリ秒で指定する
 *     (既定 250)。-n はコマ数 (既定 60、既定の
 *     速さで約 15 秒)。-c は色なし。-q は BGM なし。
 *     Ctrl-C で画面を片付けて終わる。
 *
 * BGM は単音のジングルベル (1857年、James Lord
 * Pierpont 作曲、パブリックドメイン。歌詞・編曲・
 * 録音・訳詞は使わず、旋律を自前で打ち込んだ) を
 * 整数演算の 2 オペレータ FM (鈴っぽい音) で生成し、
 * audio syscall (40〜42) で流す。8000Hz モノラルで、
 * 1 コマごとにそのコマの時間分の PCM を書くので、
 * 絵と音が並行して進む。BGM が鳴っている間は
 * sleep せず、audio_write の待ち (Web デモの FIFO
 * 満杯、実機 K210 の I2S リング満杯) が実時間への
 * ペーシングになる。ゲストの sleep は Wasm
 * エミュレータ上では実時間より遅く進むため、sleep で
 * 律速すると音の供給が再生に追いつかず、途切れが
 * 繰り返して「ケロケロ」聞こえた (2026-12-25 実測、
 * doc/wasm-audio-design.md)。デバイスの無い QEMU では
 * 無音のダミーが即座に受けるので、絵は速く進む。
 * -s 0 (待ちなし) では音も鳴らさない。
 * 終わりは音声時計 (syscall 53) でまだ鳴っていない
 * 分を見ながら雪を降らせ続け、画面と音の終わりを
 * 合わせる (ホスト側キューに溜まった分だけ長く降る)。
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
#define SYS_AUDIO_OPEN 40
#define SYS_AUDIO_WRITE 41
#define SYS_AUDIO_CLOSE 42
#define SYS_AUDIO_CLOCK 53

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
    out_s("usage: xmas [-c] [-q] [-s ms] [-n frames]\n");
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
/* 前コマの絵。差分だけを出すために持つ */
static char prev_canvas[MAX_ROWS][MAX_COLS];
static unsigned char prev_color[MAX_ROWS][MAX_COLS];
static int prev_valid;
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
        flakes[i].divisor = 1 + (rng_below(3) == 0);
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
            f->divisor = 1 + (rng_below(3) == 0);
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
    if ((frame % 4) < 2) {
        canvas_put(cx - 2, star_row, '.', 93);
        canvas_put(cx + 2, star_row, '.', 93);
    }

    /* 枝葉。三角形に広がり、縁は / と \、中は *。
     * 飾り o と明かり + は座標のハッシュで散らす
     * ので、コマが進んでも位置は動かない */
    for (i = 0; i < foliage_h; i++) {
        int half = (foliage_h > 1)
            ? i * max_half / (foliage_h - 1) : 0;
        int hash, hash2;
        y = foliage_top + i;
        /* 飾り散らしのハッシュは x が 1 増えるごとに
         * hash は +4 (37 mod 11)、hash2 は +13 (mod 17)
         * ずつ進む。セルごとの剰余演算を避ける
         * (Wasm エミュレータ上では割り算が重い) */
        hash = ((cx - half) * 37 + y * 17) % 11;
        hash2 = ((cx - half) * 13 + y * 29) % 17;
        for (x = cx - half; x <= cx + half; x++) {
            char c = '*';
            int color = 32;
            if (half > 0 && x == cx - half)
                c = '/';
            else if (half > 0 && x == cx + half)
                c = '\\';
            else if (hash == 0) {
                c = 'o';
                color = ornament_colors[(x + y) & 3];
            } else if (hash2 == 0) {
                c = '+';
                color = ornament_colors
                    [(x * 2 + y + 1) & 3];
            }
            canvas_put(x, y, c, color);
            hash += 4;
            if (hash >= 11)
                hash -= 11;
            hash2 += 13;
            if (hash2 >= 17)
                hash2 -= 17;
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

/* キャンバスを 1 フレーム分として出す。初回は全画面、
 * 2 コマ目からは前コマとの差分だけを出す (雪と飾りの
 * 瞬きしか動かないので、全画面を毎コマ送るより
 * 桁違いに軽い。Wasm エミュレータ上では UART への
 * 1 バイトごとの書き込みが効くため)。
 * 差分は行ごとに、変わったセルの連続区間へカーソルを
 * 飛ばして出す。短い不変区間 (4 セル以下) は飛ばす
 * よりそのまま出した方が短いので区間に含める */
static void render_frame(void)
{
    int x, y;
    if (!prev_valid) {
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
    } else {
        for (y = 0; y < rows; y++) {
            int color = -1; /* この行でいま出ている色 */
            x = 0;
            while (x < cols) {
                int start, end, gap;
                /* 変わったセルを探す */
                while (x < cols &&
                       canvas[y][x] == prev_canvas[y][x] &&
                       canvas_color[y][x] == prev_color[y][x])
                    x++;
                if (x >= cols)
                    break;
                start = x;
                end = x;
                gap = 0;
                /* 区間を伸ばす。不変が 5 セル続いたら切る */
                for (x = start + 1; x < cols; x++) {
                    if (canvas[y][x] == prev_canvas[y][x] &&
                        canvas_color[y][x] ==
                            prev_color[y][x]) {
                        if (++gap > 4)
                            break;
                    } else {
                        gap = 0;
                        end = x;
                    }
                }
                out_goto(y, start);
                for (x = start; x <= end; x++) {
                    int c = canvas_color[y][x];
                    if (use_color && c != color) {
                        out_s("\x1b[");
                        out_dec(c);
                        out_c('m');
                        color = c;
                    }
                    out_c(canvas[y][x]);
                }
                x = end + 1;
            }
            if (use_color && color > 0)
                out_s("\x1b[0m");
        }
    }
    /* 次コマの差分用に控える */
    for (y = 0; y < rows; y++)
        for (x = 0; x < cols; x++) {
            prev_canvas[y][x] = canvas[y][x];
            prev_color[y][x] = canvas_color[y][x];
        }
    prev_valid = 1;
    out_flush();
}


/* --- BGM: 単音ジングルベル -----------------------------------
 * 曲はジングルベルのサビ (1857年、James Lord Pierpont
 * 作曲、パブリックドメイン。歌詞・編曲・録音・訳詞は
 * 使っていない)。音符は
 * MIDI 番号と拍数で持ち、1 拍 1875 サンプル
 * (8000Hz で 234.375ms) で全 64 拍 = 120000
 * サンプル = ちょうど 15 秒。既定の 60 コマ x
 * 250ms = 15 秒とぴったり合うので、既定では曲の
 * 最後の音 (ド) で終わる。1 拍 230ms だった頃は
 * 曲が 280ms 短く、終わり際に頭へ戻って最初の
 * 「ミミ」が余計に鳴っていた (2026-12-25)。
 * 長く降らせれば曲は繰り返す。
 * 音色は 2 オペレータ FM の鈴っぽい単音で、
 * 簡易エンベロープ (アタック 3ms、リリース 50ms) を
 * かける。変調器は搬送波の 3.01 倍の周波数で、
 * 変調の深さは音符の頭で最大、指数的に減衰する
 * (鈴の倍音が先に消える形)。生成は整数演算だけ
 * (karei の FM 描画とは桁が違う)。サンプルレートは
 * 単音には十分な 8000Hz に落としてある: Wasm
 * エミュレータ上では生成そのものより、カーネルの
 * 送出と MMIO 書き込みのサンプルあたりコストが
 * 効くため (doc/wasm-audio-design.md の実測参照) */
#define BGM_RATE 8000
#define BGM_BEAT_SAMPLES 1875 /* 64 拍でちょうど 15 秒 */
#define BGM_AMP 15000

static const short sine_table[256] = {
    0, 804, 1608, 2410, 3212, 4011, 4808, 5602,
    6393, 7179, 7962, 8739, 9512, 10278, 11039, 11793,
    12539, 13279, 14010, 14732, 15446, 16151, 16846, 17530,
    18204, 18868, 19519, 20159, 20787, 21403, 22005, 22594,
    23170, 23731, 24279, 24811, 25329, 25832, 26319, 26790,
    27245, 27683, 28105, 28510, 28898, 29268, 29621, 29956,
    30273, 30571, 30852, 31113, 31356, 31580, 31785, 31971,
    32137, 32285, 32412, 32521, 32609, 32678, 32728, 32757,
    32767, 32757, 32728, 32678, 32609, 32521, 32412, 32285,
    32137, 31971, 31785, 31580, 31356, 31113, 30852, 30571,
    30273, 29956, 29621, 29268, 28898, 28510, 28105, 27683,
    27245, 26790, 26319, 25832, 25329, 24811, 24279, 23731,
    23170, 22594, 22005, 21403, 20787, 20159, 19519, 18868,
    18204, 17530, 16846, 16151, 15446, 14732, 14010, 13279,
    12539, 11793, 11039, 10278, 9512, 8739, 7962, 7179,
    6393, 5602, 4808, 4011, 3212, 2410, 1608, 804,
    0, -804, -1608, -2410, -3212, -4011, -4808, -5602,
    -6393, -7179, -7962, -8739, -9512, -10278, -11039, -11793,
    -12539, -13279, -14010, -14732, -15446, -16151, -16846, -17530,
    -18204, -18868, -19519, -20159, -20787, -21403, -22005, -22594,
    -23170, -23731, -24279, -24811, -25329, -25832, -26319, -26790,
    -27245, -27683, -28105, -28510, -28898, -29268, -29621, -29956,
    -30273, -30571, -30852, -31113, -31356, -31580, -31785, -31971,
    -32137, -32285, -32412, -32521, -32609, -32678, -32728, -32757,
    -32767, -32757, -32728, -32678, -32609, -32521, -32412, -32285,
    -32137, -31971, -31785, -31580, -31356, -31113, -30852, -30571,
    -30273, -29956, -29621, -29268, -28898, -28510, -28105, -27683,
    -27245, -26790, -26319, -25832, -25329, -24811, -24279, -23731,
    -23170, -22594, -22005, -21403, -20787, -20159, -19519, -18868,
    -18204, -17530, -16846, -16151, -15446, -14732, -14010, -13279,
    -12539, -11793, -11039, -10278, -9512, -8739, -7962, -7179,
    -6393, -5602, -4808, -4011, -3212, -2410, -1608, -804,
};

struct bgm_note {
    unsigned char midi; /* 60=C4 62=D4 64=E4 65=F4 67=G4 */
    unsigned char beats;
};
static const struct bgm_note bgm_melody[] = {
    { 64, 1 }, { 64, 1 }, { 64, 2 },
    { 64, 1 }, { 64, 1 }, { 64, 2 },
    { 64, 1 }, { 67, 1 }, { 60, 1 }, { 62, 1 },
    { 64, 4 },
    { 65, 1 }, { 65, 1 }, { 65, 1 }, { 65, 1 },
    { 65, 1 }, { 64, 1 }, { 64, 1 }, { 64, 1 },
    { 64, 1 }, { 62, 1 }, { 62, 1 }, { 64, 1 },
    { 62, 2 }, { 67, 2 },
    { 64, 1 }, { 64, 1 }, { 64, 2 },
    { 64, 1 }, { 64, 1 }, { 64, 2 },
    { 64, 1 }, { 67, 1 }, { 60, 1 }, { 62, 1 },
    { 64, 4 },
    { 65, 1 }, { 65, 1 }, { 65, 1 }, { 65, 1 },
    { 65, 1 }, { 64, 1 }, { 64, 1 }, { 64, 1 },
    { 67, 1 }, { 67, 1 }, { 65, 1 }, { 62, 1 },
    { 60, 4 },
};
#define BGM_NOTES (int)(sizeof(bgm_melody) / sizeof(bgm_melody[0]))

static int bgm_on;          /* audio_open できたか */
static int bgm_note_idx;    /* いまの音符 */
static int bgm_note_pos;    /* 音符内のサンプル位置 */
static int bgm_note_len;    /* 音符のサンプル数 */
static unsigned int bgm_phase;     /* 搬送波の位相 (32bit 固定小数) */
static unsigned int bgm_phase_inc; /* 1 サンプル分の位相増分 */
static unsigned int bgm_mod_phase; /* 変調器の位相 */
static unsigned int bgm_mod_inc;   /* 変調器の位相増分 (搬送波の 3.01 倍) */
static int bgm_mod_amp;            /* 変調の深さ (位相単位 >> 16) */
static int bgm_acc;         /* コマ時間→サンプル数の端数 */
/* エンベロープは「振幅そのもの」を 16bit 固定小数で
 * 持ち、サンプルごとに増分を足すだけにする。
 * 割り算は音符の頭で増分を決めるときだけ
 * (Wasm エミュレータ上ではサンプルごとの割り算が
 * 実時間予算を圧迫したため) */
static int bgm_env;         /* いまの振幅 (16bit 固定小数) */
static int bgm_env_attack;  /* アタック中の 1 サンプル増分 */
static int bgm_env_decay;   /* 減衰中の 1 サンプル増分 (負) */
static int bgm_env_release; /* リリース中の増分 (負) */
#define BGM_ATTACK (BGM_RATE * 3 / 1000)   /* 3ms */
#define BGM_RELEASE (BGM_RATE * 50 / 1000) /* 50ms */

/* MIDI 番号から周波数 (centi-Hz)。使う音だけ */
static int bgm_freq_centi(int midi)
{
    switch (midi) {
    case 60: return 26163; /* C4 */
    case 62: return 29366; /* D4 */
    case 64: return 32963; /* E4 */
    case 65: return 34923; /* F4 */
    case 67: return 39200; /* G4 */
    default: return 44000;
    }
}

static void bgm_note_start(void)
{
    const struct bgm_note *n = &bgm_melody[bgm_note_idx];
    bgm_note_len = n->beats * BGM_BEAT_SAMPLES;
    bgm_note_pos = 0;
    bgm_phase = 0;
    bgm_phase_inc = (unsigned int)(
        (unsigned long long)bgm_freq_centi(n->midi)
        * 4294967296ULL / (BGM_RATE * 100));
    /* 変調器は搬送波の 3.01 倍。整数倍から少しずらすと
     * 鈴らしい非調和な倍音になる。深さの初期値は
     * 位相で約 2.9e8 (約 0.45 ラジアン) 分で、
     * >> 16 した形で持つ */
    bgm_mod_phase = 0;
    bgm_mod_inc = bgm_phase_inc * 3 + bgm_phase_inc / 100;
    bgm_mod_amp = 4500;
    /* エンベロープの増分をここで決める。アタックで
     * BGM_AMP まで立ち上げ、音符全体で 5 割ほど
     * 減衰し (鈴の余韻)、終わり 50ms で落とす。
     * 音符の切れ目が聞こえる形にする */
    bgm_env = 0;
    bgm_env_attack = (BGM_AMP << 16) / BGM_ATTACK;
    bgm_env_decay = -((BGM_AMP / 2) << 16)
        / bgm_note_len;
    bgm_env_release = -((BGM_AMP * 11 / 20) << 16)
        / BGM_RELEASE;
}

/* 1 コマ分 (delay_ms) の PCM を生成して流す。
 * 戻り値: 0 = OK、-1 = Ctrl-C で打ち切られた */
static int bgm_play_frame(int delay_ms)
{
    static short pcm[1024];
    int total, done = 0;

    if (!bgm_on || delay_ms <= 0)
        return 0;
    bgm_acc += delay_ms * BGM_RATE;
    total = bgm_acc / 1000;
    bgm_acc %= 1000;
    while (done < total) {
        int chunk = total - done;
        int i, off = 0;
        if (chunk > 1024)
            chunk = 1024;
        /* 区間ごとに生成する。区間は「同じ音符・同じ
         * エンベロープ相」の範囲に切り、状態は
         * ローカルに持って回す (グローバルへの
         * 読み書きと割り算をサンプル単位から追い出す) */
        i = 0;
        while (i < chunk) {
            int seg, env_step;
            unsigned int phase, phase_inc;
            int env;
            if (bgm_note_pos >= bgm_note_len) {
                bgm_note_idx =
                    (bgm_note_idx + 1) % BGM_NOTES;
                bgm_note_start();
            }
            seg = chunk - i;
            if (bgm_note_pos < BGM_ATTACK) {
                env_step = bgm_env_attack;
                if (seg > BGM_ATTACK - bgm_note_pos)
                    seg = BGM_ATTACK - bgm_note_pos;
            } else if (bgm_note_len - bgm_note_pos
                       <= BGM_RELEASE) {
                env_step = bgm_env_release;
            } else {
                env_step = bgm_env_decay;
                if (seg > bgm_note_len - BGM_RELEASE
                          - bgm_note_pos)
                    seg = bgm_note_len - BGM_RELEASE
                        - bgm_note_pos;
            }
            if (seg > bgm_note_len - bgm_note_pos)
                seg = bgm_note_len - bgm_note_pos;
            phase = bgm_phase;
            phase_inc = bgm_phase_inc;
            env = bgm_env;
            bgm_note_pos += seg;
            while (seg-- > 0) {
                /* 2 オペレータ FM: 変調器のサインで
                 * 搬送波の位相をずらす。深さ bgm_mod_amp は
                 * サンプルごとに 1/512 ずつ指数減衰する
                 * (時定数 512 サンプル = 64ms) */
                int m = sine_table[(bgm_mod_phase >> 24)
                                   & 0xFF];
                int off = (m * bgm_mod_amp) << 1;
                int s = sine_table[((phase
                                     + (unsigned int)off)
                                    >> 24) & 0xFF];
                int v;
                bgm_mod_phase += bgm_mod_inc;
                bgm_mod_amp -= bgm_mod_amp >> 9;
                phase += phase_inc;
                env += env_step;
                if (env < 0)
                    env = 0;
                /* env は振幅そのもの (16bit 固定小数)
                 * なので、掛けて 32768 で割るだけで済む */
                v = s * (env >> 16);
                pcm[i++] = (short)(v >> 15);
            }
            bgm_phase = phase;
            bgm_env = env;
        }
        while (off < chunk) {
            long w = syscall3(SYS_AUDIO_WRITE,
                              (long)(pcm + off),
                              chunk - off, 0);
            if (w == -4)
                return -1; /* Ctrl-C */
            if (w <= 0) {
                /* 書けない環境では以後無音で続ける */
                bgm_on = 0;
                return 0;
            }
            off += (int)w;
        }
        done += chunk;
    }
    return 0;
}

/* 画面を片付けて終わる (色とカーソルも戻す)。
 * ESC c (RIS、端末リセット) を入れるのは Web デモ対策:
 * xterm.js は 36 行の端末を高さの足りない枠の中で
 * スクロールさせて見せるので、画面クリアとカーソル
 * ホームだけでは表示のスクロール位置が戻らず、終了後の
 * プロンプト表示と実際に打てる場所が縦にずれて見えた
 * (2026-12-25)。リセットでスクロールバックごと
 * 初期状態に戻す。LCD / OLED の画面層核 screen.c は
 * ESC c を読み捨てるので、後ろの画面クリアとカーソル
 * ホームでそちらも片付く。スクロールバックが消えるのは
 * ユーザー了承済みの割り切り。文字列を分けてあるのは
 * "\x1bc" と書くと 16 進エスケープが c まで食って
 * 0x1bc になるため */
static void cleanup_exit(long status)
{
    out_s("\x1b[0m\x1b[?25h\x1b" "c\x1b[2J\x1b[H");
    exit_(status);
}

__attribute__((section(".text.start")))
void _start(int argc, char **argv, char **envp)
{
    int delay_ms = 250; /* 雪らしく、既定はゆっくり */
    int frames = 60;    /* 既定の速さで約 15 秒 */
    int quiet = 0;      /* -q: BGM なし */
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
            } else if (a[j] == 'q') {
                quiet = 1;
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

    /* BGM を開く。開けなければ (他が使用中など) 無音で
     * 続ける。-s 0 では音も鳴らさない */
    bgm_on = 0;
    if (!quiet && delay_ms > 0 &&
        syscall3(SYS_AUDIO_OPEN, BGM_RATE, 1, 0) == 0) {
        bgm_on = 1;
        bgm_note_idx = 0;
        bgm_acc = 0;
        bgm_note_start();
    }

    out_s("\x1b[2J\x1b[?25l"); /* 画面クリア、カーソル隠し */
    out_flush();

    for (frame = 0; frame < frames; frame++) {
        long frame_start = syscall3(SYS_UPTIME, 0, 0, 0);
        draw_scene(frame);
        render_frame();
        flakes_update(frame);

        /* BGM は 1 コマ分を流す。鳴っている間は
         * sleep しない: audio_write の待ち (Web デモの
         * FIFO 満杯、実機の I2S リング満杯) が実時間への
         * ペーシングになる。ゲストの sleep で律速すると
         * Wasm エミュレータ上では音の供給が再生に
         * 追いつかず、途切れが繰り返してケロケロ
         * 聞こえた (2026-12-25)。Ctrl-C では
         * audio_close せずに終わる: カーネルの強制
         * 後始末がホスト側の再生キューも捨てる */
        if (bgm_play_frame(delay_ms) != 0)
            cleanup_exit(130); /* Ctrl-C */

        if (bgm_on) {
            /* 待ちが audio_write 側にあるので、ここでは
             * 保留シグナルだけ確認する (-s 0 と同じ作法) */
            if (syscall3(SYS_SIG_DISPOSITION, SIGINT,
                         3, 0) == 1)
                cleanup_exit(130); /* Ctrl-C */
        } else if (delay_ms > 0) {
            long elapsed = syscall3(SYS_UPTIME, 0, 0, 0)
                - frame_start;
            long remain = delay_ms - elapsed;
            if (remain > 0 &&
                syscall3(SYS_SLEEP_MS, remain, 0, 0) == -4)
                cleanup_exit(130); /* Ctrl-C */
        } else if (syscall3(SYS_SIG_DISPOSITION, SIGINT,
                            3, 0) == 1) {
            /* 待ちなしでは毎コマ保留シグナルを確認する
             * (a1 = 3 は確認と消去。sl と同じ作法) */
            cleanup_exit(130);
        }
    }

    /* 降り終わり。ただし音はまだ鳴っていることがある:
     * Web デモではホスト側の再生キューに数秒分溜まる
     * ため、書き終わりと鳴り終わりがずれて画面が先に
     * 終わっていた (2026-12-25 実測で約5.6秒)。
     * 音声時計 (syscall 53) でまだ鳴っていない分を
     * 見ながら、雪を降らせ続けて音の終わりに合わせる。
     * 残り 0.25 秒分を切ったら audio_close へ渡す
     * (close 自体も流し切りを待つので、最後は
     * ぴったり合う)。再生が進まない環境 (音の出口が
     * 無い、ホストが止まっている) では残りが減らない
     * ので、進みが止まったら諦めて閉じる。ダミー
     * (QEMU) では残り 0 が返るので何もしない */
    if (bgm_on) {
        long prev_remain = -1;
        int still = 0;
        for (;;) {
            long remain = syscall3(SYS_AUDIO_CLOCK, 1, 0, 0);
            if (remain < 0 || remain <= BGM_RATE / 4)
                break;
            if (remain == prev_remain) {
                if (++still >= 6)
                    break; /* 再生が進んでいない */
            } else {
                still = 0;
                prev_remain = remain;
            }
            draw_scene(frame);
            render_frame();
            flakes_update(frame);
            frame++;
            if (syscall3(SYS_SLEEP_MS, delay_ms, 0, 0) == -4)
                cleanup_exit(130); /* Ctrl-C */
        }
        /* 音を閉じる (残りは流し切ってから返る。
         * Ctrl-C で打ち切られたらその旨で終わる) */
        if (syscall3(SYS_AUDIO_CLOSE, 0, 0, 0) == -4)
            cleanup_exit(130);
    }
    cleanup_exit(0);
}

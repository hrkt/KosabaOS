/* paint.c -- ごく簡単なお絵描きプログラム
 * (doc/wasm-display-design.md 段4 の入力接続の客)
 *
 *   paint
 *     全画面を白にして、ポインタで線を引く。
 *     ボタン押下中の移動で描画、数字キー 1〜8 か
 *     下部の色見本のクリックで色替え、c で消去、
 *     q で終了。
 *
 * WM の窓ではなく、fb_claim (70) で表示の持ち主を
 * 宣言して全画面を直接描く単独プログラム。絵そのもの
 * (canvas) と表示用バッファ (fb) を分け、fb は canvas に
 * 色見本とポインタの十字を重ねた姿にする。十字を絵に
 * 焼き込まないため。合成と fb_flush (71) は汚れた
 * 矩形だけに絞る。全面送りは 320x240x2 バイトの
 * ストアになり、Wasm デモのエミュレータでは線が
 * マウスに追いつかなかったため。ポインタ入力は
 * input_event (57)、キーは getc。表示と入力は別経路
 * なので、全画面描画中もキーは前面プログラムへ届く。
 */

#define SYS_PUTC 1
#define SYS_GETC 2
#define SYS_EXIT 3
#define SYS_MMAP 24
#define SYS_SLEEP_MS 34
#define SYS_INPUT_EVENT 57
#define SYS_FB_CLAIM 70
#define SYS_FB_FLUSH 71

#define SCREEN_W 320
#define SCREEN_H 240
#define STRIP_H 18              /* 下部の色見本の帯 */
#define DRAW_H (SCREEN_H - STRIP_H)

#define COL_BG 0xffff           /* 白 */
#define COL_STRIP 0x3186        /* 帯の地 (wm の帯と同じ) */
#define COL_FRAME 0x8410

/* 色見本。8 は白で、白地では消しゴムとして使える */
static const unsigned short palette[8] = {
    0x0000,  /* 1 黒 */
    0xf800,  /* 2 赤 */
    0x001f,  /* 3 青 */
    0x03e0,  /* 4 緑 */
    0xfd20,  /* 5 橙 */
    0xf81f,  /* 6 紫 */
    0x07ff,  /* 7 水色 */
    0xffff,  /* 8 白 */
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

/* fb_flush (71) は引数が 4 つ要るので a3 まで渡す版 */
static long syscall4(long num, long a0, long a1, long a2, long a3)
{
    register long r0 asm("a0") = a0;
    register long r1 asm("a1") = a1;
    register long r2 asm("a2") = a2;
    register long r3 asm("a3") = a3;
    register long r7 asm("a7") = num;
    asm volatile("ecall"
                 : "+r"(r0)
                 : "r"(r1), "r"(r2), "r"(r3), "r"(r7)
                 : "memory");
    return r0;
}

static void puts_(const char *s)
{
    while (*s != '\0') {
        syscall3(SYS_PUTC, *s, 0, 0);
        s++;
    }
}

static unsigned short *canvas;  /* 絵そのもの */
static unsigned short *fb;      /* 表示用 (合成済み) */
static int pen = 0;             /* palette の添字 */
static int ptr_x = SCREEN_W / 2;
static int ptr_y = SCREEN_H / 2;
static int buttons;

/* 汚れた矩形 (右下は排他)。dirty_full のときは全面。
 * 線・十字・色見本のどこが変わったかをここへ積み、
 * 合成と flush はこの矩形だけに絞る */
static int dirty = 1;
static int dirty_full = 1;
static int dr_x0, dr_y0, dr_x1, dr_y1;

static void mark_dirty(int x0, int y0, int x1, int y1)
{
    if (x0 < 0)
        x0 = 0;
    if (y0 < 0)
        y0 = 0;
    if (x1 > SCREEN_W)
        x1 = SCREEN_W;
    if (y1 > SCREEN_H)
        y1 = SCREEN_H;
    if (x1 <= x0 || y1 <= y0)
        return;
    if (!dirty || dirty_full) {
        dr_x0 = x0;
        dr_y0 = y0;
        dr_x1 = x1;
        dr_y1 = y1;
    } else {
        if (x0 < dr_x0)
            dr_x0 = x0;
        if (y0 < dr_y0)
            dr_y0 = y0;
        if (x1 > dr_x1)
            dr_x1 = x1;
        if (y1 > dr_y1)
            dr_y1 = y1;
    }
    dirty = 1;
}

static void mark_full(void)
{
    dirty = 1;
    dirty_full = 1;
}

/* ポインタ十字 (半径 5) が占める範囲 */
static void mark_cross(int x, int y)
{
    mark_dirty(x - 5, y - 5, x + 6, y + 6);
}

/* 色見本の帯。選択枠の移動はここだけが変わる */
static void mark_strip(void)
{
    mark_dirty(0, DRAW_H, SCREEN_W, SCREEN_H);
}

static void clear_canvas(void)
{
    int i;
    for (i = 0; i < SCREEN_W * SCREEN_H; i++)
        canvas[i] = COL_BG;
    mark_full();
}

/* 3x3 の筆。帯の中には描かない */
static void stamp(int x, int y)
{
    int px, py;
    for (py = y - 1; py <= y + 1; py++) {
        if (py < 0 || py >= DRAW_H)
            continue;
        for (px = x - 1; px <= x + 1; px++) {
            if (px < 0 || px >= SCREEN_W)
                continue;
            canvas[py * SCREEN_W + px] = palette[pen];
        }
    }
    mark_dirty(x - 1, y - 1, x + 2, y + 2);
}

/* 前の位置から今の位置まで点を補間して線にする。
 * イベントの間隔が開いても点線にならないため */
static void draw_line(int x0, int y0, int x1, int y1)
{
    int dx = x1 - x0, dy = y1 - y0;
    int steps = dx < 0 ? -dx : dx;
    int i;
    if ((dy < 0 ? -dy : dy) > steps)
        steps = dy < 0 ? -dy : dy;
    if (steps == 0) {
        stamp(x1, y1);
        return;
    }
    for (i = 0; i <= steps; i++)
        stamp(x0 + dx * i / steps, y0 + dy * i / steps);
}

/* 合成中の矩形。fill_fb はこの中だけに描く */
static int clip_x0, clip_y0, clip_x1, clip_y1;

static void fill_fb(int x, int y, int w, int h,
                    unsigned short color)
{
    int px, py;
    int x0 = x > clip_x0 ? x : clip_x0;
    int y0 = y > clip_y0 ? y : clip_y0;
    int x1 = x + w < clip_x1 ? x + w : clip_x1;
    int y1 = y + h < clip_y1 ? y + h : clip_y1;
    for (py = y0; py < y1; py++)
        for (px = x0; px < x1; px++)
            fb[py * SCREEN_W + px] = color;
}

/* 汚れた矩形だけ、canvas に色見本の帯とポインタの
 * 十字を重ねて送る。帯にかかる矩形では帯も合成し直す
 * ので、線が帯へはみ出して見えることはない (筆は
 * 帯の中に描かない)。十字は画素の反転で描くので、
 * 白地でも黒い線の上でも見える */
static void compose_and_flush(void)
{
    int i, n, px, py;
    if (dirty_full) {
        clip_x0 = 0;
        clip_y0 = 0;
        clip_x1 = SCREEN_W;
        clip_y1 = SCREEN_H;
    } else {
        clip_x0 = dr_x0;
        clip_y0 = dr_y0;
        clip_x1 = dr_x1;
        clip_y1 = dr_y1;
    }

    for (py = clip_y0; py < clip_y1; py++)
        for (px = clip_x0; px < clip_x1; px++)
            fb[py * SCREEN_W + px] =
                canvas[py * SCREEN_W + px];

    if (clip_y1 > DRAW_H) {
        fill_fb(0, DRAW_H, SCREEN_W, STRIP_H, COL_STRIP);
        for (n = 0; n < 8; n++) {
            int x = 4 + n * 24;
            fill_fb(x, DRAW_H + 3, 20, STRIP_H - 6,
                    palette[n]);
            if (n == pen) {
                /* 選択中の見本は白い枠で囲む */
                fill_fb(x - 2, DRAW_H + 1, 24, 2, 0xffff);
                fill_fb(x - 2, SCREEN_H - 3, 24, 2, 0xffff);
                fill_fb(x - 2, DRAW_H + 1, 2, STRIP_H - 2,
                        0xffff);
                fill_fb(x + 20, DRAW_H + 1, 2, STRIP_H - 2,
                        0xffff);
            }
        }
    }

    for (i = -5; i <= 5; i++) {
        int x = ptr_x + i, y = ptr_y;
        if (x >= clip_x0 && x < clip_x1 &&
            y >= clip_y0 && y < clip_y1)
            fb[y * SCREEN_W + x] ^= 0xffff;
        x = ptr_x;
        y = ptr_y + i;
        if (x >= clip_x0 && x < clip_x1 &&
            y >= clip_y0 && y < clip_y1)
            fb[y * SCREEN_W + x] ^= 0xffff;
    }

    syscall4(SYS_FB_FLUSH, (long)fb, SCREEN_W * 2,
             clip_x0 | (clip_y0 << 16),
             (clip_x1 - clip_x0) |
                 ((clip_y1 - clip_y0) << 16));
    dirty = 0;
    dirty_full = 0;
}

/* 帯のクリックは色替え。見本の並びと対応させる */
static int strip_pick(int x)
{
    int n = (x - 4) / 24;
    if (n < 0 || n >= 8 || x - 4 - n * 24 >= 20)
        return -1;
    return n;
}

void _start(int argc, char **argv)
{
    long addr;
    int ev[4];
    (void)argc;
    (void)argv;

    /* canvas と fb の 2 枚を 1 回の mmap で取る */
    addr = syscall3(SYS_MMAP, SCREEN_W * SCREEN_H * 2 * 2, 0, 0);
    if (addr <= 0) {
        puts_("paint: mmap failed\n");
        syscall3(SYS_EXIT, 1, 0, 0);
    }
    canvas = (unsigned short *)addr;
    fb = canvas + SCREEN_W * SCREEN_H;

    if (syscall3(SYS_FB_CLAIM, 1, 0, 0) != 0) {
        puts_("paint: fb claim failed\n");
        syscall3(SYS_EXIT, 1, 0, 0);
    }
    clear_canvas();
    compose_and_flush();
    puts_("paint: start (drag to draw, 1-8 color, "
          "c clear, q quit)\n");

    for (;;) {
        /* getc の待ちがマウスフレームの回収も兼ねる
         * (input.c の振り分けは読み取りの入口で起きる) */
        long c = syscall3(SYS_GETC, 0, 1, 0);  /* 1ms だけ待つ */
        if (c == 'q')
            break;
        if (c >= '1' && c <= '8') {
            pen = (int)(c - '1');
            mark_strip();
        } else if (c == 'c') {
            clear_canvas();
        }

        while (syscall3(SYS_INPUT_EVENT, (long)ev, 0, 0) == 1) {
            int x = ev[1], y = ev[2];
            if (ev[0] == 1) {          /* 移動 */
                /* 十字の旧位置を消し、新位置を描く分と、
                 * 線の分 (stamp が積む) が汚れ矩形になる */
                mark_cross(ptr_x, ptr_y);
                if (buttons != 0 && y < DRAW_H)
                    draw_line(ptr_x, ptr_y, x, y);
                ptr_x = x;
                ptr_y = y;
                mark_cross(ptr_x, ptr_y);
            } else if (ev[0] == 2) {   /* ボタン */
                int was = buttons;
                buttons = ev[3];
                mark_cross(ptr_x, ptr_y);
                ptr_x = x;
                ptr_y = y;
                mark_cross(ptr_x, ptr_y);
                if (buttons != 0 && was == 0) {
                    if (y >= DRAW_H) {
                        int n = strip_pick(x);
                        if (n >= 0) {
                            pen = n;
                            mark_strip();
                        }
                    } else {
                        stamp(x, y);
                    }
                }
            }
        }

        if (dirty)
            compose_and_flush();
        /* 入力の回収間隔。エミュレータでは実時間より
         * 遅く進むので、16ms だと線の追随が鈍る。
         * 矩形 flush で 1 回が軽くなった分、短くする */
        syscall3(SYS_SLEEP_MS, 4, 0, 0);
    }

    syscall3(SYS_FB_CLAIM, 0, 0, 0);
    puts_("paint: done\n");
    syscall3(SYS_EXIT, 0, 0, 0);
}

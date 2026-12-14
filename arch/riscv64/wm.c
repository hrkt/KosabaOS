/* wm.c -- ウィンドウマネージャ (WM) の最小実装
 * (doc/wm-design.md 段2)
 *
 *   wm          desktop を描いて q が押されるまで表示を持つ
 *   wm once     desktop を描いてすぐ終了する (検証用)
 *
 * 手動起動が前提で、常駐化はしない (X Window の startx
 * と同じ形。getty 常駐化は段3で判断する、ユーザーの
 * 判断 2026-12-15)。画面バッファ (320x240x2 = 150KB)
 * は自分の private mmap で持ち、fb_claim (70) で表示の
 * 持ち主を宣言してから fb_flush (71) で矩形を送る。
 * 持ち主の間、カーネル gfx の実描画は抑止されるので
 * 時計帯と LCD 端末は止まる (割り切り)。終了すれば
 * claim は自動で解放され、表示はカーネル gfx に戻る。
 *
 * 段2の到達点は「バッファ経由で desktop の見た目を
 * 再現する」までで、合成・フォーカス・ドラッグ・
 * ポインタ描画は段3。ここでは背景と窓枠・タイトルバー
 * 相当を決まった絵として描く (画素列が決定的なので、
 * virt では fb_flush の FNV で描画内容を照合できる)。
 */

#define SYS_PUTC 1
#define SYS_GETC 2
#define SYS_EXIT 3
#define SYS_MMAP 24
#define SYS_FB_CLAIM 70
#define SYS_FB_FLUSH 71

#define SCREEN_W 320
#define SCREEN_H 240

/* 色は現行 gfx (gfx.c) の desktop / 枠の色に合わせる。
 * 見た目の再現が段2の到達点なので、勝手に変えない */
#define COL_DESKTOP 0x18c3  /* RGB(24,24,24) 相当 */
#define COL_FRAME_FOCUS 0xffff
#define COL_FRAME_NORMAL 0x8410
#define COL_TITLE_FOCUS 0x0210
#define COL_TITLE_NORMAL 0x3186
#define COL_WIN_BG 0x0000
#define COL_STRIP_BG 0x3186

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

static int streq_(const char *a, const char *b)
{
    while (*a != '\0' && *a == *b) {
        a++;
        b++;
    }
    return *a == *b;
}

/* 画面バッファ (RGB565、行優先)。mmap で取る */
static unsigned short *fb;

static void fill_rect(int x, int y, int w, int h,
                      unsigned short color)
{
    int px, py;
    for (py = y; py < y + h; py++) {
        if (py < 0 || py >= SCREEN_H) {
            continue;
        }
        for (px = x; px < x + w; px++) {
            if (px < 0 || px >= SCREEN_W) {
                continue;
            }
            fb[py * SCREEN_W + px] = color;
        }
    }
}

/* 窓を 1 枚描く: 枠、タイトルバー、閉じるボタンの
 * 四角、内容領域。フォーカスのある窓は枠とタイトルが
 * 明るい (gfx.c の窓枠と同じ配色) */
static void draw_window(int x, int y, int w, int h, int focus)
{
    unsigned short frame = focus ? COL_FRAME_FOCUS
                                 : COL_FRAME_NORMAL;
    unsigned short title = focus ? COL_TITLE_FOCUS
                                 : COL_TITLE_NORMAL;
    fill_rect(x, y, w, h, COL_WIN_BG);
    fill_rect(x, y, w, 1, frame);
    fill_rect(x, y + h - 1, w, 1, frame);
    fill_rect(x, y, 1, h, frame);
    fill_rect(x + w - 1, y, 1, h, frame);
    fill_rect(x + 1, y + 1, w - 2, 12, title);
    /* 閉じるボタン相当の小さい四角 (右上) */
    fill_rect(x + w - 11, y + 3, 8, 8, frame);
    fill_rect(x + w - 9, y + 5, 4, 4, title);
}

static void draw_desktop(void)
{
    /* 背景 */
    fill_rect(0, 0, SCREEN_W, SCREEN_H, COL_DESKTOP);
    /* 重なった窓を 2 枚 (後ろは通常、手前はフォーカス) */
    draw_window(24, 24, 180, 120, 0);
    draw_window(96, 64, 200, 140, 1);
    /* 下部の帯 (時計帯と同じ高さ 24px の置き場) */
    fill_rect(0, SCREEN_H - 24, SCREEN_W, 24, COL_STRIP_BG);
    fill_rect(0, SCREEN_H - 24, SCREEN_W, 1, COL_FRAME_NORMAL);
}

void _start(int argc, char **argv)
{
    long addr;
    int once = argc >= 2 && streq_(argv[1], "once");

    addr = syscall3(SYS_MMAP, SCREEN_W * SCREEN_H * 2, 0, 0);
    if (addr <= 0) {
        puts_("wm: mmap failed\n");
        syscall3(SYS_EXIT, 1, 0, 0);
    }
    fb = (unsigned short *)addr;

    draw_desktop();

    if (syscall3(SYS_FB_CLAIM, 1, 0, 0) != 0) {
        puts_("wm: fb claim failed\n");
        syscall3(SYS_EXIT, 1, 0, 0);
    }
    if (syscall4(SYS_FB_FLUSH, (long)fb, SCREEN_W * 2, 0,
                 SCREEN_W | (SCREEN_H << 16)) != 0) {
        puts_("wm: fb flush failed\n");
        syscall3(SYS_FB_CLAIM, 0, 0, 0);
        syscall3(SYS_EXIT, 1, 0, 0);
    }
    puts_("wm: desktop drawn\n");

    if (!once) {
        puts_("wm: q to quit\n");
        for (;;) {
            long c = syscall3(SYS_GETC, 0, 0, 0);
            if (c == 'q' || c < 0) {
                break;
            }
        }
        syscall3(SYS_FB_CLAIM, 0, 0, 0);
        puts_("wm: done\n");
    }
    /* once のときは claim を握ったまま終了する。
     * 終了時の自動解放も検証対象に含めるため */
    syscall3(SYS_EXIT, 0, 0, 0);
}

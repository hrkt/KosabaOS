/* gfx.c -- 画面表示 (描画 syscall と窓) の実体
 *
 * 設計は doc/gfx-design.md、仕様は doc/syscalls.md の
 * 43〜47。役割分担:
 *   - ここ: 窓の geometry (走者番号 → 矩形)、内容領域への
 *     原点加算とクリップ、klog への要約、実描画の呼び出し
 *   - trap.c: ユーザーポインタの検証と syscall の振り分け
 *   - kernel/boards/k210/lcd.c: 実機 LCD への実描画の部品
 *   - display.c: Wasm デモの仮想ディスプレイへの実描画
 *     (doc/wasm-display-design.md)。どちらも無い環境では
 *     実描画をせず klog 要約だけが残る
 *
 * 時計帯 (画面の下 24px) は時計タスクの領分で、窓は
 * そちらへはみ出さない (クライアント領域はその上まで)。
 * 描画は syscall の処理の中だけで起き、走者の切り替えは
 * トラップの区切りでしか起きないので、1 つの原語の途中
 * で別の走者の描画が混ざることはない。 */

#include <stdint.h>
#include "board.h"
#include "display.h"  /* 仮想ディスプレイ (Wasm デモ連携) */
#include "gfx.h"
#include "klog.h"
#include "vm.h"  /* JOB_MAX */
#if BOARD_FEATURE_LCD
#include "lcd.h"
#endif

/* --- geometry ------------------------------------------------------
 * 論理画面は当面 320x240 固定。LCD のある環境では lcd.h の
 * 値が正本。クライアント領域は画面から時計帯 (24px) を
 * 除いた上側で、窓はその中で固定レイアウトに割る:
 * 前面 (走者 0) は全体、ジョブは 2x2 グリッドの 1 マス */

#if BOARD_FEATURE_LCD
#define PANEL_W LCD_WIDTH
#define PANEL_H LCD_HEIGHT
#else
#define PANEL_W 320
#define PANEL_H 240
#endif

#define STRIP_H 24                      /* 帯の窓の高さ (下部) */
#define TITLE_H 13                      /* タイトルバーの高さ */
#define BORDER 1                        /* 枠の太さ */
#define DESKTOP_COLOR 0x18c3            /* RGB(24,24,24) 相当 */

/* レイアウト要求の持ち主 (走者番号、-1 = 無し)。
 * 帯はカーネルの予約ではなく、要求したジョブの窓である
 * (doc/userland-design.md 決定 4)。全画面の要求がある間、
 * 帯の窓の描画は抑止される (帯の持ち主が我慢する側) */
static int strip_runner = -1;
static int full_runner = -1;

/* 表示の持ち主 (WM、fb_claim 70)。level は exec の段・
 * ジョブの段 (vm.h の台帳番号) で、-1 は持ち主なし。
 * 持ち主が居る間、カーネル gfx の実描画は抑止される
 * (画面は WM のバッファのもの。時計帯と LCD 端末は
 * 止まる割り切り、doc/wm-design.md 段2) */
static int fb_owner_level = -1;

/* 帯を除いた高さ (帯の持ち主が居なければ全面) */
static int client_h(void)
{
    return strip_runner >= 0 ? PANEL_H - STRIP_H : PANEL_H;
}

/* 窓の矩形 (枠とタイトルバーを含む) を走者番号から決める */
static void window_rect(int runner, int *x, int *y, int *w, int *h)
{
    if (runner == full_runner && full_runner >= 0) {
        *x = 0;
        *y = 0;
        *w = PANEL_W;
        *h = PANEL_H;
    } else if (runner == strip_runner && strip_runner >= 1) {
        *x = 0;
        *y = PANEL_H - STRIP_H;
        *w = PANEL_W;
        *h = STRIP_H;
    } else if (runner <= 0) {
        *x = 0;
        *y = 0;
        *w = PANEL_W;
        *h = client_h();
    } else {
        int cell_w = PANEL_W / 2;
        int cell_h = client_h() / 2;
        int idx = (runner - 1) % JOB_MAX;
        *x = (idx % 2) * cell_w;
        *y = (idx / 2) * cell_h;
        *w = cell_w;
        *h = cell_h;
    }
}

/* 内容領域 (プログラムが描ける範囲) の原点と大きさ */
static void content_rect(int runner, int *x, int *y, int *w, int *h)
{
    int wx, wy, ww, wh;
    /* 全画面の持ち主が居る間、帯の窓は描けない (空を返す) */
    if (runner == strip_runner && strip_runner >= 1 &&
        full_runner >= 0 && full_runner != runner) {
        *x = 0;
        *y = 0;
        *w = 0;
        *h = 0;
        return;
    }
    window_rect(runner, &wx, &wy, &ww, &wh);
    if (runner == strip_runner && strip_runner >= 1) {
        /* 帯の窓はタイトルバーを持たず、枠だけ */
        *x = wx + BORDER;
        *y = wy + BORDER;
        *w = ww - BORDER * 2;
        *h = wh - BORDER * 2;
        return;
    }
    *x = wx + BORDER;
    *y = wy + TITLE_H;
    *w = ww - BORDER * 2;
    *h = wh - TITLE_H - BORDER;
}

int gfx_screen_w(void)
{
    return PANEL_W;
}

int gfx_screen_h(void)
{
    return PANEL_H;
}

/* --- klog への要約 (ログ専用。両環境で同じ行が残る) --------------- */

static void lk_hex16(uint32_t v)
{
    int i;
    lkputs("0x");
    for (i = 12; i >= 0; i -= 4) {
        int d = (int)((v >> i) & 0xF);
        lkputc((char)(d < 10 ? '0' + d : 'a' + (d - 10)));
    }
}

static void log_call(const char *what, int runner)
{
    lkputs("gfx: ");
    lkputs(what);
    lkputs(" r=");
    lkput_dec((uint64_t)runner);
}

static void log_xy(const char *nx, int x, const char *ny, int y)
{
    lkputc(' ');
    lkputs(nx);
    lkputc('=');
    lkput_dec((uint64_t)x);
    lkputc(' ');
    lkputs(ny);
    lkputc('=');
    lkput_dec((uint64_t)y);
}

static void log_color(uint32_t color)
{
    lkputs(" color=");
    lk_hex16(color);
    if (fb_owner_level >= 0) {
        /* 実描画は抑止中 (WM が表示の持ち主)。virt の
         * 検証でも抑止が効いていることが読めるよう、
         * 要約行に印を残す */
        lkputs(" (fb owned)");
    }
    lkputc('\n');
}

/* --- 実描画の入口 --------------------------------------------------
 * 描画先は環境で決まる: 実機 LCD (BOARD_FEATURE_LCD)、
 * Wasm デモの仮想ディスプレイ (display.c、プローブで
 * 在るときだけ)、どちらも無ければ何もしない (klog 要約
 * だけが残る従来のダミー)。fb_claim の持ち主が居る間の
 * 抑止は呼び出し側 (draw_fill 等) が見る */

static void fill_abs(int x, int y, int w, int h, uint32_t color)
{
    if (w <= 0 || h <= 0) {
        return;
    }
#if BOARD_FEATURE_LCD
    lcd_fill_rect((uint32_t)x, (uint32_t)y, (uint32_t)w,
                  (uint32_t)h, (uint16_t)color);
#else
    display_fill_rect(x, y, w, h, (uint16_t)color);
#endif
}

static void text_abs(int x, int y, const char *s, int scale,
                     uint32_t color, int cx, int cy, int cw, int ch)
{
#if BOARD_FEATURE_LCD
    lcd_draw_text_clip((uint32_t)x, (uint32_t)y, s,
                       (uint32_t)scale, (uint16_t)color,
                       (uint32_t)cx, (uint32_t)cy, (uint32_t)cw,
                       (uint32_t)ch);
#else
    display_draw_text_clip(x, y, s, scale, (uint16_t)color,
                           cx, cy, cw, ch);
#endif
}

static void draw_fill(int x, int y, int w, int h, uint32_t color)
{
    if (fb_owner_level >= 0) {
        return;   /* 画面は WM のもの。カーネルは描かない */
    }
    fill_abs(x, y, w, h, color);
}

/* 矩形 (絶対座標) を内容領域 (cx, cy, cw, ch) でクリップして
 * 塗る。交わりが無ければ何もしない */
static void fill_clipped(int cx, int cy, int cw, int ch,
                         int x, int y, int w, int h, uint32_t color)
{
    int x0 = x > cx ? x : cx;
    int y0 = y > cy ? y : cy;
    int x1 = x + w < cx + cw ? x + w : cx + cw;
    int y1 = y + h < cy + ch ? y + h : cy + ch;
    if (x1 > x0 && y1 > y0) {
        draw_fill(x0, y0, x1 - x0, y1 - y0, color);
    }
}

/* --- syscall の実体 ------------------------------------------------- */

int gfx_info(int runner, uint32_t out[4])
{
    int cx, cy, cw, ch;
    content_rect(runner, &cx, &cy, &cw, &ch);
    out[0] = (uint32_t)PANEL_W;
    out[1] = (uint32_t)PANEL_H;
    out[2] = (uint32_t)cw;
    out[3] = (uint32_t)ch;
    log_call("info", runner);
    lkputs(" win=");
    lkput_dec((uint64_t)cw);
    lkputc('x');
    lkput_dec((uint64_t)ch);
    lkputc('\n');
    return 0;
}

void gfx_clear(int runner, uint32_t color)
{
    color &= 0xFFFF;
    int cx, cy, cw, ch;
    content_rect(runner, &cx, &cy, &cw, &ch);
    log_call("clear", runner);
    log_color(color);
    draw_fill(cx, cy, cw, ch, color);
}

void gfx_rect(int runner, int x, int y, int w, int h, uint32_t color)
{
    color &= 0xFFFF;
    int cx, cy, cw, ch;
    content_rect(runner, &cx, &cy, &cw, &ch);
    log_call("rect", runner);
    log_xy("x", x, "y", y);
    log_xy("w", w, "h", h);
    log_color(color);
    fill_clipped(cx, cy, cw, ch, cx + x, cy + y, w, h, color);
}

void gfx_text(int runner, int x, int y, const char *s, int scale,
              uint32_t color)
{
    int cx, cy, cw, ch;
    content_rect(runner, &cx, &cy, &cw, &ch);
    color &= 0xFFFF;
    if (scale < 1) {
        scale = 1;
    }
    if (scale > 4) {
        scale = 4;
    }
    log_call("text", runner);
    log_xy("x", x, "y", y);
    lkputs(" \"");
    lkputs(s);
    lkputs("\" scale=");
    lkput_dec((uint64_t)scale);
    log_color(color);
    if (fb_owner_level < 0) {
        text_abs(cx + x, cy + y, s, scale, color, cx, cy, cw, ch);
    }
}

/* --- 窓の状態と枠 (段B) ---------------------------------------------
 * 窓の生滅とフォーカスは trap.c の出来事 (ジョブ開始・終了・
 * 回収、コンソールの持ち主の変更) に連れて変わる。枠と
 * タイトルバーは内容領域の外側にだけ描くので、フォーカスの
 * 描き直しでプログラムの絵が消えることはない (フレーム
 * バッファを持たない ST7789 では、これが共存の条件)。
 * タイトルは字形表に小文字が無いので、表示のときだけ
 * 大文字に寄せる (klog には元の名前が残る) */

#define FRAME_FOCUS 0xffff   /* 白 */
#define FRAME_NORMAL 0x8410  /* 灰 RGB(128,128,128) 相当 */
#define FRAME_DONE 0x4208    /* 暗い灰 RGB(64,64,64) 相当 */
#define TITLE_BG_FOCUS 0x0210   /* 濃い青緑 RGB(0,64,128) 相当 */
#define TITLE_BG_NORMAL 0x3186  /* RGB(48,48,48) 相当 */
#define TITLE_BG_DONE 0x18c3    /* デスクトップ色 */
#define TITLE_FG_FOCUS 0xffff
#define TITLE_FG_NORMAL 0xbdd7  /* RGB(184,184,184) 相当 */
#define TITLE_FG_DONE 0x8410

struct gfx_win_state {
    int used;
    int done;
    char title[32];
};

static struct gfx_win_state win_state[JOB_MAX + 1];
static int focus_runner = 0;

static void copy_title(char *dst, const char *src)
{
    int i = 0;
    while (src[i] != '\0' && i < 31) {
        dst[i] = src[i];
        i++;
    }
    dst[i] = '\0';
}

static void log_event(const char *what, int runner)
{
    lkputs("gfx: ");
    lkputs(what);
    lkputs(" r=");
    lkput_dec((uint64_t)runner);
}

/* 枠とタイトルバーを描く (描画先が無い環境では fill_abs /
 * text_abs が何もしない)。色は状態 (フォーカス / 通常 /
 * 終了) で決まる */
static void draw_frame(int runner)
{
    const struct gfx_win_state *st = &win_state[runner];
    int x, y, w, h;
    uint32_t frame, tbg, tfg;
    char disp[40];
    int i = 0, n = 0;

    if (!st->used) {
        return;
    }
    window_rect(runner, &x, &y, &w, &h);
    if (runner == focus_runner) {
        frame = FRAME_FOCUS;
        tbg = TITLE_BG_FOCUS;
        tfg = TITLE_FG_FOCUS;
    } else if (st->done) {
        frame = FRAME_DONE;
        tbg = TITLE_BG_DONE;
        tfg = TITLE_FG_DONE;
    } else {
        frame = FRAME_NORMAL;
        tbg = TITLE_BG_NORMAL;
        tfg = TITLE_FG_NORMAL;
    }
    draw_fill(x, y, w, BORDER, frame);
    draw_fill(x, y + h - BORDER, w, BORDER, frame);
    draw_fill(x, y, BORDER, h, frame);
    draw_fill(x + w - BORDER, y, BORDER, h, frame);
    if (runner == strip_runner && strip_runner >= 1) {
        return;   /* 帯の窓はタイトルバーを持たない */
    }
    draw_fill(x + BORDER, y + BORDER, w - BORDER * 2,
              TITLE_H - BORDER, tbg);
    /* タイトルは大文字に寄せて描く (字形表の都合) */
    while (st->title[i] != '\0' && n < 39) {
        char c = st->title[i++];
        if (c >= 'a' && c <= 'z') {
            c = (char)(c - 'a' + 'A');
        }
        disp[n++] = c;
    }
    if (st->done) {
        const char *sfx = " DONE";
        while (*sfx != '\0' && n < 39) {
            disp[n++] = *sfx++;
        }
    }
    disp[n] = '\0';
    if (fb_owner_level >= 0) {
        return;   /* 枠もタイトルも WM の画面には描かない */
    }
    text_abs(x + 4, y + 3, disp, 1, tfg, x + BORDER,
             y + BORDER, w - BORDER * 2, TITLE_H - BORDER);
}

void gfx_init(void)
{
    win_state[0].used = 1;
    win_state[0].done = 0;
    copy_title(win_state[0].title, "FG");
    focus_runner = 0;
    log_event("open", 0);
    lkputs(" \"FG\"\n");
    log_event("focus", 0);
    lkputc('\n');
    draw_frame(0);
}

void gfx_window_open(int runner, const char *title)
{
    int cx, cy, cw, ch;
    if (runner < 1 || runner > JOB_MAX) {
        return;
    }
    win_state[runner].used = 1;
    win_state[runner].done = 0;
    copy_title(win_state[runner].title, title);
    log_event("open", runner);
    lkputs(" \"");
    lkputs(win_state[runner].title);
    lkputs("\"\n");
    /* 前の持ち主の残像を残さないよう、内容を消してから枠 */
    content_rect(runner, &cx, &cy, &cw, &ch);
    draw_fill(cx, cy, cw, ch, DESKTOP_COLOR);
    draw_frame(runner);
}

void gfx_window_done(int runner)
{
    if (runner < 1 || runner > JOB_MAX || !win_state[runner].used) {
        return;
    }
    win_state[runner].done = 1;
    log_event("done", runner);
    lkputc('\n');
    draw_frame(runner);
}

void gfx_window_close(int runner)
{
    int x, y, w, h;
    int held;
    if (runner < 1 || runner > JOB_MAX || !win_state[runner].used) {
        return;
    }
    win_state[runner].used = 0;
    win_state[runner].done = 0;
    log_event("close", runner);
    lkputc('\n');
    /* 枠ごとデスクトップ色に戻す */
    window_rect(runner, &x, &y, &w, &h);
    draw_fill(x, y, w, h, DESKTOP_COLOR);
    /* レイアウト要求を持っていたら解放し、残りの窓の
     * 並びが変わるので全面を描き直す */
    held = (runner == strip_runner || runner == full_runner);
    if (runner == strip_runner) {
        strip_runner = -1;
    }
    if (runner == full_runner) {
        full_runner = -1;
    }
    if (held) {
        gfx_desktop_repaint();
    }
}

void gfx_set_focus(int runner)
{
    int old;
    if (runner == focus_runner) {
        return;
    }
    old = focus_runner;
    focus_runner = runner;
    log_event("focus", runner);
    lkputc('\n');
    draw_frame(old);
    draw_frame(runner);
}

void gfx_fg_title(const char *title)
{
    copy_title(win_state[0].title, title);
    draw_frame(0);
}

/* レイアウト要求 (syscall 51)。mode: 0 = 自分の要求を解放、
 * 1 = 帯の窓、2 = 全画面。要求が通ると並びが変わるので
 * 全面を描き直す (窓の中身は戻せない。他の窓の持ち主は
 * 自分の cadence で描き直すのが前提で、時計は毎秒描く) */
int gfx_layout(int runner, int mode)
{
    if (mode == 1) {
        if (runner < 1) {
            return -1;   /* 帯はジョブだけが持てる */
        }
        if (strip_runner >= 0 && strip_runner != runner) {
            return -1;
        }
        strip_runner = runner;
    } else if (mode == 2) {
        if (full_runner >= 0 && full_runner != runner) {
            return -1;
        }
        full_runner = runner;
    } else if (mode == 0) {
        if (runner == strip_runner) {
            strip_runner = -1;
        }
        if (runner == full_runner) {
            full_runner = -1;
        }
    } else {
        return -1;
    }
    log_event("layout", runner);
    lkputs(" mode=");
    lkput_dec((uint64_t)mode);
    lkputc('\n');
    gfx_desktop_repaint();
    return 0;
}

int gfx_strip_runner(void)
{
    return strip_runner;
}

void gfx_desktop_repaint(void)
{
    int r;
    /* 全面をデスクトップ色に戻してから、使用中の窓の
     * 枠・タイトルだけを描き直す。未使用のジョブのマスは
     * デスクトップ色のままが正しい姿 */
    draw_fill(0, 0, PANEL_W, PANEL_H, DESKTOP_COLOR);
    for (r = 0; r <= JOB_MAX; r++) {
        if (win_state[r].used) {
            draw_frame(r);
        }
    }
}

void gfx_line(int runner, int x0, int y0, int x1, int y1,
              uint32_t color)
{
    color &= 0xFFFF;
    int cx, cy, cw, ch;
    content_rect(runner, &cx, &cy, &cw, &ch);
    log_call("line", runner);
    log_xy("x0", x0, "y0", y0);
    log_xy("x1", x1, "y1", y1);
    log_color(color);
    if (fb_owner_level >= 0) {
        return;   /* 抑止中 (上の log_color の印が記録) */
    }
    /* Bresenham。点は内容領域の中だけを 1x1 で塗る */
    {
        int dx = x1 > x0 ? x1 - x0 : x0 - x1;
        int sx = x0 < x1 ? 1 : -1;
        int dy = y1 > y0 ? y0 - y1 : y1 - y0;  /* -|dy| */
        int sy = y0 < y1 ? 1 : -1;
        int err = dx + dy;
        int px = x0, py = y0;
        for (;;) {
            if (px >= 0 && px < cw && py >= 0 && py < ch) {
                fill_abs(cx + px, cy + py, 1, 1, color);
            }
            if (px == x1 && py == y1) {
                break;
            }
            {
                int e2 = 2 * err;
                if (e2 >= dy) {
                    err += dy;
                    px += sx;
                }
                if (e2 <= dx) {
                    err += dx;
                    py += sy;
                }
            }
        }
    }
}

/* --- 表示バッファの口 (WM 段2、syscall 70 / 71) --------------------
 * バッファは WM 自身の private mmap で、カーネルは
 * 「表示の持ち主は誰か」と「矩形を LCD へ送る」だけを
 * 持つ (doc/wm-design.md 案B)。矩形の画素列の読み出しと
 * LCD への行送出は trap.c 側 (ユーザーメモリの検証と
 * 一緒にやるため) で、ここは持ち主の管理と klog 要約。
 * 持ち主の間は上の draw_fill 等が実描画を抑止するので、
 * 時計帯と LCD 端末は止まる (割り切り)。解放したら
 * 窓枠を描き直し、時計や vtcon は自分の cadence で
 * 中身を描き直す (レイアウト要求の変更と同じ前提) */

int gfx_fb_owner_level(void)
{
    return fb_owner_level;
}

static void fb_release_common(int level, const char *how)
{
    fb_owner_level = -1;
    lkputs("gfx: fb release level=");
    lkput_dec((uint64_t)level);
    lkputs(" (");
    lkputs(how);
    lkputs(")\n");
    /* 画面がカーネル gfx に戻る。枠とタイトルだけでも
     * 描き直しておく (中身は各走者が描き直す) */
    gfx_desktop_repaint();
}

int gfx_fb_claim(int level, int on)
{
    if (on == 1) {
        if (fb_owner_level >= 0 && fb_owner_level != level) {
            lkputs("gfx: fb claim denied level=");
            lkput_dec((uint64_t)level);
            lkputs(" owner=");
            lkput_dec((uint64_t)fb_owner_level);
            lkputc('\n');
            return -1;
        }
        if (fb_owner_level != level) {
            fb_owner_level = level;
            lkputs("gfx: fb claim level=");
            lkput_dec((uint64_t)level);
            lkputc('\n');
        }
        return 0;
    }
    if (on == 0) {
        if (fb_owner_level != level) {
            return -1;   /* 持っていない者の解放は受けない */
        }
        fb_release_common(level, "claim off");
        return 0;
    }
    return -1;
}

/* 持ち主のプログラムが終わったときの自動解放。
 * trap.c の終了経路 (exec の子終了・ジョブ終了・
 * 強制終了・セッション終了) から呼ばれる。持ち主で
 * なければ何もしない */
void gfx_fb_release_level(int level)
{
    if (fb_owner_level == level) {
        fb_release_common(level, "exit");
    }
}

/* fb_flush (71) の klog 要約。virt では実送出の代わりに
 * この行が検証の証拠になり、LCD のある環境でも同じ行が
 * 残る (gfx の他の要約行と同じ流儀)。fnv はクリップ後の
 * 矩形の画素列 (行優先、RGB565 のバイト列) の
 * FNV-1a 64bit */
void gfx_fb_flush_log(int level, int x, int y, int w, int h,
                      uint64_t fnv)
{
    int i;
    lkputs("gfx: fb flush level=");
    lkput_dec((uint64_t)level);
    log_xy("x", x, "y", y);
    log_xy("w", w, "h", h);
    lkputs(" fnv=");
    for (i = 60; i >= 0; i -= 4) {
        int d = (int)((fnv >> i) & 0xF);
        lkputc((char)(d < 10 ? '0' + d : 'a' + (d - 10)));
    }
    lkputc('\n');
}

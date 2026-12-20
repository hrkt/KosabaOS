/* vtcon.c -- LCD 側の端末エミュレータ (VT 週末版 W2)。
 * doc/syscalls.md 54/55 番。
 *
 * getty が時計と並ぶスタートアップジョブとして起こす。
 * セッションの出力の行き先 (54) を見回り、LCD (または
 * 両方) の間だけ全画面を取って (51)、LCD キューに溜まった
 * putc 出力を 55 で drain して文字グリッドに描く。
 * グリッドは 53 桁 x 30 行 (5x7 scale 1、1 字 6x8px)。
 *
 * グリッド・カーソル・dirty・ストリーム解釈は画面層の核
 * (screen.c、doc/screen-layer-design.md 段2) に移した。
 * ここに残るのは LCD backend (dirty な行を gfx で描く、
 * カーソルは下線) とセッションの見回りだけ。
 *
 * フォントは当面 gfx_text (46) のカーネル側 5x7 を使う
 * (clock と同じ立場。libdashi のフォントマネージャが
 * 来たら乗り換える)。
 *
 * virt では LCD が見えないので、観測の口は「LCD 期間に
 * drain したバイト数」: serial に戻ったときに
 * "vtcon: drained <n>" をカーネルログへ 1 行だけ残す
 * (test.sh の AS が dmesg で読む)。起動の行も同じく
 * ログ専用で、コンソールには出さない。
 * 実機での絵の確認は W5。
 */

#include "screen.h"

#define SYS_EXIT 3
#define SYS_SLEEP_MS 34
#define SYS_KLOG_WRITE 36
#define SYS_GFX_RECT 45
#define SYS_GFX_TEXT 46
#define SYS_GFX_LAYOUT 51
#define SYS_CONSOLE_SET_OUT 54
#define SYS_CONSOLE_READ 55

#define COL(r, g, b) \
    ((((r) >> 3) << 11) | (((g) >> 2) << 5) | ((b) >> 3))
#define BG COL(16, 16, 16)      /* 端末の地色 */
#define FG COL(220, 220, 220)   /* 文字色 */
#define CUR COL(255, 255, 255)  /* カーソル */

#define COLS 53
#define ROWS 30
#define CELL_W 6
#define CELL_H 8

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

/* 起動・診断の行はコンソールに出さず、カーネルログへ
 * (klog_write、36)。常駐ジョブの印字がプロンプトの
 * 前後に割り込むのを避けるためで、dmesg では追える */
static void log_(const char *s)
{
    long n = 0;
    while (s[n] != '\0') {
        n++;
    }
    syscall3(SYS_KLOG_WRITE, (long)s, n, 0);
}

/* "<prefix><数>\n" の 1 行をログへ。1 回の klog_write で
 * 書くので、他の記録と行の途中で混ざらない */
static void log_dec(const char *prefix, long v)
{
    char buf[64];
    char rev[24];
    int n = 0, m = 0;
    while (*prefix != '\0') {
        buf[n++] = *prefix++;
    }
    if (v == 0) {
        rev[m++] = '0';
    }
    while (v > 0) {
        rev[m++] = (char)('0' + (v % 10));
        v /= 10;
    }
    while (m > 0) {
        buf[n++] = rev[--m];
    }
    buf[n++] = '\n';
    syscall3(SYS_KLOG_WRITE, (long)buf, n, 0);
}

static void exit_(long status)
{
    syscall3(SYS_EXIT, status, 0, 0);
    for (;;) {
    }
}

static scr_t scr;               /* 画面層の核 (グリッド一式) */
static long drained = 0;        /* 今回の LCD 期間の読み出し数 */
static int claimed = 0;         /* 全画面を取っているか */
static int prev_row = 0;        /* カーソルがあった行 */

static void draw_row(int r)
{
    char line[COLS + 1];
    scr_line(&scr, r, line);
    /* 空白は字形を描かないので、行全体を地色で消してから描く */
    syscall3(SYS_GFX_RECT, 0 | ((long)(r * CELL_H) << 16),
             (long)(COLS * CELL_W) | ((long)CELL_H << 16), BG);
    syscall3(SYS_GFX_TEXT, 0 | ((long)(r * CELL_H) << 16),
             (long)line, FG | (1 << 16));
}

static void draw_cursor(void)
{
    /* 下線ブロック (5x1) をカーソル位置に置く */
    syscall3(SYS_GFX_RECT,
             (long)(scr.cur_col * CELL_W) |
                 ((long)(scr.cur_row * CELL_H + 7) << 16),
             (long)5 | ((long)1 << 16), CUR);
}

static void drain_and_draw(void)
{
    char buf[256];
    int i;
    long n;

    for (;;) {
        n = syscall3(SYS_CONSOLE_READ, (long)buf, 256, 0);
        if (n <= 0) {
            break;
        }
        drained += n;
        for (i = 0; i < n; i++) {
            scr_putc(&scr, buf[i]);
        }
    }
    /* カーソルがいた行も描き直す (下線の残りを消すため) */
    scr.dirty[prev_row] = 1;
    for (i = 0; i < ROWS; i++) {
        if (scr.dirty[i]) {
            draw_row(i);
            scr.dirty[i] = 0;
        }
    }
    draw_cursor();
    prev_row = scr.cur_row;
}

__attribute__((section(".text.start")))
void _start(void)
{
    long mode;

    scr_init(&scr, COLS, ROWS);
    log_("vtcon: start\n");
    for (;;) {
        mode = syscall3(SYS_CONSOLE_SET_OUT, -1, 0, 0);
        if (mode == 1 || mode == 2) {
            if (!claimed) {
                if (syscall3(SYS_GFX_LAYOUT, 2, 0, 0) == 0) {
                    claimed = 1;
                    scr_mark_all(&scr);
                }
            }
            if (claimed) {
                drain_and_draw();
            }
        } else {
            if (claimed) {
                /* serial に戻った直後: キューに残った最後の
                 * 出力を drain してから窓を返す (見回りの
                 * 周期の間に戻ると、残りが宙に浮くため) */
                drain_and_draw();
                syscall3(SYS_GFX_LAYOUT, 0, 0, 0);
                claimed = 0;
            }
            if (drained > 0) {
                log_dec("vtcon: drained ", drained);
                drained = 0;
            }
        }
        syscall3(SYS_SLEEP_MS, 100, 0, 0);
    }
}

/* oledcon.c -- OLED 側のコンソールクライアント
 * (画面層の応用、doc/screen-layer-design.md)。
 *
 * vtcon (LCD) の OLED 版。セッションの出力の行き先
 * (syscall 54) が LCD キュー (1) か両方 (2) の間、キュー
 * に溜まった putc 出力を console_read (55) で drain し、
 * 画面層の核 (screen.c) のグリッド (21 桁 x 8 行) へ
 * 流して、dirty な行を oled_line (56) で描く。
 *
 * キューを drain する常駐は 1 つだけという約束で、
 * getty が /etc/OLEDCON があるときに vtcon の代わりに
 * こちらを起こす (doc/userland-design.md 決定 7 の型)。
 * 行き先が両方ならシリアルも保守路として生き続ける。
 *
 * カーソルは OLED には下線を引けないので、カーソル位置
 * のセルが空白なら '_' を埋め込んで行ごと送る (文字が
 * あるセルでは文字を優先し、カーソルは見えない)。
 *
 * virt では OLED が無いので oled_line は -1 を返し、
 * 描画は虚空へ消える。観測の口は vtcon と同じで、
 * serial に戻ったときに "oledcon: drained <n>" を
 * カーネルログへ残す (test.sh の AZ が dmesg で読む)。
 * 起動の行もログ専用。絵の確認は実機 (基板2 + SSD1315)。
 */

#include "screen.h"

#define SYS_EXIT 3
#define SYS_SLEEP_MS 34
#define SYS_KLOG_WRITE 36
#define SYS_OLED_CLEAR 49
#define SYS_CONSOLE_SET_OUT 54
#define SYS_CONSOLE_READ 55
#define SYS_OLED_LINE 56

#define COLS 21
#define ROWS 8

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
static long drained = 0;        /* 今回の有効期間の読み出し数 */
static int active = 0;          /* キューが行き先に入っているか */
static int prev_cur_row = 0;    /* 前回描いたカーソル行 */
static int prev_cur_col = 0;    /* 前回描いたカーソル桁 */

static void draw_row(int r)
{
    char line[COLS + 1];
    scr_line(&scr, r, line);
    /* カーソルは空白セルなら '_' として埋め込む */
    if (r == scr.cur_row && line[scr.cur_col] == ' ') {
        line[scr.cur_col] = '_';
    }
    syscall3(SYS_OLED_LINE, r, (long)line, 0);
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
    /* カーソルが動いたら、元の行 ( '_' を消す) と新しい
     * 行 ( '_' を出す) の両方を描き直す */
    if (scr.cur_row != prev_cur_row || scr.cur_col != prev_cur_col) {
        scr.dirty[prev_cur_row] = 1;
        scr.dirty[scr.cur_row] = 1;
    }
    for (i = 0; i < ROWS; i++) {
        if (scr.dirty[i]) {
            draw_row(i);
            scr.dirty[i] = 0;
        }
    }
    prev_cur_row = scr.cur_row;
    prev_cur_col = scr.cur_col;
}

__attribute__((section(".text.start")))
void _start(void)
{
    long mode;

    scr_init(&scr, COLS, ROWS);
    log_("oledcon: start\n");
    for (;;) {
        mode = syscall3(SYS_CONSOLE_SET_OUT, -1, 0, 0);
        if (mode == 1 || mode == 2) {
            if (!active) {
                active = 1;
                scr_init(&scr, COLS, ROWS);
                scr_mark_all(&scr);
                syscall3(SYS_OLED_CLEAR, 0, 0, 0);
            }
            drain_and_draw();
        } else {
            if (active) {
                /* serial に戻った直後: キューに残った最後の
                 * 出力を drain してから終える (vtcon と同じ) */
                drain_and_draw();
                active = 0;
            }
            if (drained > 0) {
                log_dec("oledcon: drained ", drained);
                drained = 0;
            }
        }
        syscall3(SYS_SLEEP_MS, 100, 0, 0);
    }
}

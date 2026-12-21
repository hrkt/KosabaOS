/* screen.c -- 画面層の核の実装 (doc/screen-layer-design.md)。
 * vtcon.c が内蔵していたグリッド管理を切り出したもの。
 *
 * CSI 最小セット (2026-12-21 追加):
 *   CSI n A/B/C/D   カーソルを上下左右へ n (既定 1)
 *   CSI n E/F       次/前の行の先頭へ n 行
 *   CSI n G / `     列 n へ (1 起算)
 *   CSI n d         行 n へ (1 起算)
 *   CSI r;c H/f     行 r 列 c へ (1 起算、既定 1;1)
 *   CSI n J         画面消去 (0=カーソル以降、1=先頭から
 *                   カーソルまで、2/3=全部)
 *   CSI n K         行内消去 (0=カーソル以降、1=行頭から
 *                   カーソルまで、2=行全部)
 *   CSI n X         カーソル位置から n 文字消去
 *   CSI s / u       カーソル保存 / 復帰 (ESC 7 / 8 も同じ)
 * カーソルは常にグリッド内に丸める (端で止まる)。
 * 色 (CSI ... m) や表示モード (h/l) など、グリッドに
 * 対応物の無いものと未知のシーケンスは、従来どおり
 * 最終バイトまで読み捨てる。private marker (?) 付きも
 * 同じく読み捨てる。
 *
 * 参照は ECMA-48 の CSI の形 (パラメータバイト
 * 0x30〜0x3F、中間バイト 0x20〜0x2F、最終バイト
 * 0x40〜0x7E) と、VT100 系端末で広く使われる上記の
 * 意味。既存実装のソースは参照していない。
 */
#include "screen.h"

void scr_init(scr_t *s, int cols, int rows)
{
    int r, c;
    if (cols > SCR_MAX_COLS)
        cols = SCR_MAX_COLS;
    if (rows > SCR_MAX_ROWS)
        rows = SCR_MAX_ROWS;
    if (cols < 1)
        cols = 1;
    if (rows < 1)
        rows = 1;
    s->cols = cols;
    s->rows = rows;
    for (r = 0; r < rows; r++) {
        for (c = 0; c < cols; c++)
            s->grid[r][c] = ' ';
        s->dirty[r] = 0;
    }
    s->cur_row = 0;
    s->cur_col = 0;
    s->esc = 0;
    s->csi_nparams = 0;
    s->csi_private = 0;
    s->saved_row = 0;
    s->saved_col = 0;
}

void scr_mark_all(scr_t *s)
{
    int r;
    for (r = 0; r < s->rows; r++)
        s->dirty[r] = 1;
}

static void scr_scroll_up(scr_t *s)
{
    int r, c;
    for (r = 0; r < s->rows - 1; r++) {
        for (c = 0; c < s->cols; c++)
            s->grid[r][c] = s->grid[r + 1][c];
    }
    for (c = 0; c < s->cols; c++)
        s->grid[s->rows - 1][c] = ' ';
    scr_mark_all(s);
}

/* カーソルを次の行へ進める (末尾ではスクロール) */
static void scr_next_row(scr_t *s)
{
    s->cur_row++;
    if (s->cur_row >= s->rows) {
        scr_scroll_up(s);
        s->cur_row = s->rows - 1;
    }
}

static int clamp(int v, int lo, int hi)
{
    if (v < lo)
        return lo;
    if (v > hi)
        return hi;
    return v;
}

/* CSI パラメータ i を読む。省略 (-1) と 0 は既定値に
 * 置き換える (移動量や位置は 0 を 1 と同じに扱う端末の
 * 流儀)。消去系のように 0 が意味を持つものは呼び出し側で
 * 生の値を見る */
static int csi_param(const scr_t *s, int i, int dflt)
{
    if (i >= s->csi_nparams || s->csi_params[i] <= 0)
        return dflt;
    return s->csi_params[i];
}

static int csi_param_raw(const scr_t *s, int i)
{
    if (i >= s->csi_nparams || s->csi_params[i] < 0)
        return 0;
    return s->csi_params[i];
}

/* 行 r の列 c0..c1 (両端含む) を空白にする */
static void scr_erase_span(scr_t *s, int r, int c0, int c1)
{
    int c;
    if (r < 0 || r >= s->rows)
        return;
    c0 = clamp(c0, 0, s->cols - 1);
    c1 = clamp(c1, 0, s->cols - 1);
    for (c = c0; c <= c1; c++)
        s->grid[r][c] = ' ';
    s->dirty[r] = 1;
}

static void scr_erase_display(scr_t *s, int mode)
{
    int r;
    if (mode == 0) {
        scr_erase_span(s, s->cur_row, s->cur_col, s->cols - 1);
        for (r = s->cur_row + 1; r < s->rows; r++)
            scr_erase_span(s, r, 0, s->cols - 1);
    } else if (mode == 1) {
        for (r = 0; r < s->cur_row; r++)
            scr_erase_span(s, r, 0, s->cols - 1);
        scr_erase_span(s, s->cur_row, 0, s->cur_col);
    } else {
        /* 2 = 全部、3 = スクロールバック含め全部。
         * グリッドしか持たないので同じ扱い */
        for (r = 0; r < s->rows; r++)
            scr_erase_span(s, r, 0, s->cols - 1);
    }
}

static void scr_erase_line(scr_t *s, int mode)
{
    if (mode == 0)
        scr_erase_span(s, s->cur_row, s->cur_col, s->cols - 1);
    else if (mode == 1)
        scr_erase_span(s, s->cur_row, 0, s->cur_col);
    else
        scr_erase_span(s, s->cur_row, 0, s->cols - 1);
}

/* CSI の最終バイトを受けて実行する */
static void scr_csi_final(scr_t *s, char final)
{
    int n;
    if (s->csi_private)
        return; /* ? 付きは全部読み捨てる */
    switch (final) {
    case 'A': /* 上 */
        s->cur_row = clamp(s->cur_row - csi_param(s, 0, 1),
                           0, s->rows - 1);
        break;
    case 'B': /* 下 */
    case 'e':
        s->cur_row = clamp(s->cur_row + csi_param(s, 0, 1),
                           0, s->rows - 1);
        break;
    case 'C': /* 右 */
    case 'a':
        s->cur_col = clamp(s->cur_col + csi_param(s, 0, 1),
                           0, s->cols - 1);
        break;
    case 'D': /* 左 */
        s->cur_col = clamp(s->cur_col - csi_param(s, 0, 1),
                           0, s->cols - 1);
        break;
    case 'E': /* 次の行の先頭 */
        s->cur_row = clamp(s->cur_row + csi_param(s, 0, 1),
                           0, s->rows - 1);
        s->cur_col = 0;
        break;
    case 'F': /* 前の行の先頭 */
        s->cur_row = clamp(s->cur_row - csi_param(s, 0, 1),
                           0, s->rows - 1);
        s->cur_col = 0;
        break;
    case 'G': /* 列指定 (1 起算) */
    case '`':
        s->cur_col = clamp(csi_param(s, 0, 1) - 1,
                           0, s->cols - 1);
        break;
    case 'd': /* 行指定 (1 起算) */
        s->cur_row = clamp(csi_param(s, 0, 1) - 1,
                           0, s->rows - 1);
        break;
    case 'H': /* 位置指定 (1 起算) */
    case 'f':
        s->cur_row = clamp(csi_param(s, 0, 1) - 1,
                           0, s->rows - 1);
        s->cur_col = clamp(csi_param(s, 1, 1) - 1,
                           0, s->cols - 1);
        break;
    case 'J':
        scr_erase_display(s, csi_param_raw(s, 0));
        break;
    case 'K':
        scr_erase_line(s, csi_param_raw(s, 0));
        break;
    case 'X': /* n 文字消去 */
        n = csi_param(s, 0, 1);
        scr_erase_span(s, s->cur_row, s->cur_col,
                       s->cur_col + n - 1);
        break;
    case 's': /* カーソル保存 */
        s->saved_row = s->cur_row;
        s->saved_col = s->cur_col;
        break;
    case 'u': /* カーソル復帰 */
        s->cur_row = clamp(s->saved_row, 0, s->rows - 1);
        s->cur_col = clamp(s->saved_col, 0, s->cols - 1);
        break;
    default:
        /* m (色) / h / l (モード) / 未知は読み捨て */
        break;
    }
}

void scr_putc(scr_t *s, char c)
{
    if (s->esc == 2) {
        /* CSI の途中: パラメータバイト (0x30〜0x3F) と
         * 中間バイト (0x20〜0x2F) を読み、最終バイト
         * (0x40〜0x7E) で実行する */
        if (c >= '0' && c <= '9') {
            int i = s->csi_nparams - 1;
            if (i >= 0 && i < SCR_CSI_MAX_PARAMS) {
                int v = s->csi_params[i];
                if (v < 0)
                    v = 0;
                /* 桁あふれ防止に上限で止める */
                if (v < 10000)
                    v = v * 10 + (c - '0');
                s->csi_params[i] = v;
            }
            return;
        }
        if (c == ';' || c == ':') {
            if (s->csi_nparams < SCR_CSI_MAX_PARAMS) {
                s->csi_params[s->csi_nparams] = -1;
                s->csi_nparams++;
            }
            return;
        }
        if (c >= 0x3C && c <= 0x3F) {
            /* < = > ? は private marker */
            s->csi_private = 1;
            return;
        }
        if (c >= 0x20 && c <= 0x2F)
            return; /* 中間バイトは読み捨て */
        if (c >= 0x40 && c <= 0x7E) {
            scr_csi_final(s, c);
            s->esc = 0;
            return;
        }
        /* それ以外 (制御文字など) はシーケンスを打ち切って
         * 通常処理へ落とす */
        s->esc = 0;
    } else if (s->esc == 1) {
        if (c == '[') {
            s->esc = 2;
            s->csi_nparams = 1;
            s->csi_params[0] = -1;
            s->csi_private = 0;
            return;
        }
        if (c == '7') { /* カーソル保存 */
            s->saved_row = s->cur_row;
            s->saved_col = s->cur_col;
            s->esc = 0;
            return;
        }
        if (c == '8') { /* カーソル復帰 */
            s->cur_row = clamp(s->saved_row, 0, s->rows - 1);
            s->cur_col = clamp(s->saved_col, 0, s->cols - 1);
            s->esc = 0;
            return;
        }
        if (c >= 0x20 && c <= 0x2F)
            return; /* 中間バイト (文字集合指定など) */
        if (c >= 0x30 && c <= 0x7E) {
            /* その他の ESC シーケンスは読み捨て */
            s->esc = 0;
            return;
        }
        s->esc = 0;
    }
    if (c == 0x1B) {
        s->esc = 1;
        return;
    }
    if (c == '\n') {
        s->cur_col = 0;
        scr_next_row(s);
        s->dirty[s->cur_row] = 1;
        return;
    }
    if (c == '\r') {
        s->cur_col = 0;
        return;
    }
    if (c == 0x08 || c == 0x7F) {
        if (s->cur_col > 0) {
            s->cur_col--;
            s->grid[s->cur_row][s->cur_col] = ' ';
            s->dirty[s->cur_row] = 1;
        }
        return;
    }
    if (c >= 0x20 && c < 0x7F) {
        s->grid[s->cur_row][s->cur_col] = c;
        s->dirty[s->cur_row] = 1;
        s->cur_col++;
        if (s->cur_col >= s->cols) {
            s->cur_col = 0;
            scr_next_row(s);
        }
        return;
    }
    /* その他の制御文字は捨てる */
}

void scr_put_at(scr_t *s, int row, int col, char c)
{
    if (row < 0 || row >= s->rows || col < 0 || col >= s->cols)
        return;
    s->grid[row][col] = c;
    s->dirty[row] = 1;
}

void scr_line(const scr_t *s, int row, char *out)
{
    int c;
    for (c = 0; c < s->cols; c++)
        out[c] = s->grid[row][c];
    out[s->cols] = '\0';
}

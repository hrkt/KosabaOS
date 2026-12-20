/* screen.c -- 画面層の核の実装 (doc/screen-layer-design.md)。
 * vtcon.c が内蔵していたグリッド管理を切り出したもの。
 * 振る舞いは vtcon の従来実装と同一に保つ (段2 の条件は
 * LCD で回帰なし)。
 */
#include "screen.h"

void scr_init(scr_t *s, int cols, int rows)
{
    int r, c;
    if (cols > SCR_MAX_COLS)
        cols = SCR_MAX_COLS;
    if (rows > SCR_MAX_ROWS)
        rows = SCR_MAX_ROWS;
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

void scr_putc(scr_t *s, char c)
{
    if (s->esc) {
        /* ESC シーケンス: 最終バイト (0x40〜0x7E) まで読む */
        if (c >= 0x40 && c <= 0x7E)
            s->esc = 0;
        return;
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

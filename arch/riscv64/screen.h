/* screen.h -- 画面層の核 (doc/screen-layer-design.md 段2)。
 *
 * 文字グリッド + カーソル + dirty 管理 + 入力ストリームの
 * 解釈を、表示先に依らない形で持つ。ユーザープログラムが
 * screen.c と一緒にコンパイルして使う共有ソースで、
 * カーネルには入れない。
 *
 * backend は持たない: dirty な行を取り出して描くのは
 * クライアントの仕事 (LCD は gfx、OLED は syscall 56)。
 * カーソル描画もクライアント側 (LCD は下線、OLED は
 * セル書き換えと、形が違うため)。
 */
#ifndef KOSABAOS_SCREEN_H
#define KOSABAOS_SCREEN_H

/* グリッドの上限は LCD 端末 (vtcon) の 53x30 を取る。
 * 実際の幅・高さは scr_init の cols / rows で決める
 * (OLED は 21x8) */
#define SCR_MAX_COLS 53
#define SCR_MAX_ROWS 30

typedef struct {
    int cols;
    int rows;
    char grid[SCR_MAX_ROWS][SCR_MAX_COLS];
    unsigned char dirty[SCR_MAX_ROWS];
    int cur_row;
    int cur_col;
    int esc; /* ESC シーケンスの途中なら 1 */
} scr_t;

/* グリッドを空白で初期化し、カーソルを左上に置く */
void scr_init(scr_t *s, int cols, int rows);

/* 全行を dirty にする (画面を取り直したとき用) */
void scr_mark_all(scr_t *s);

/* ストリーム解釈つきで 1 文字入れる (vtcon が使う)。
 * \n / \r / \b / DEL を処理し、ESC シーケンスは最終
 * バイト (0x40〜0x7E) まで読み飛ばす。満行で折り返し、
 * 末尾ではスクロールする。その他の制御文字は捨てる */
void scr_putc(scr_t *s, char c);

/* グリッドへ直接 1 文字書く (エディタが使う)。
 * 範囲外は無視する */
void scr_put_at(scr_t *s, int row, int col, char c);

/* 行を NUL 終端の文字列として out に取り出す
 * (out は cols + 1 バイト以上あること) */
void scr_line(const scr_t *s, int row, char *out);

#endif

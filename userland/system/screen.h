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
 *
 * ストリーム解釈は CSI (ESC [ ...) の最小セットを持つ
 * (2026-12-21、sl 風ジョークソフトのために追加)。
 * 対応範囲は screen.c の冒頭コメントと
 * doc/screen-layer-design.md に書く。色 (SGR) はグリッドが
 * 文字だけを持つため解釈せず読み捨てる。
 */
#ifndef KOSABAOS_SCREEN_H
#define KOSABAOS_SCREEN_H

/* グリッドの上限は LCD 端末 (vtcon) の 53x30 を取る。
 * 実際の幅・高さは scr_init の cols / rows で決める
 * (OLED は 21x8) */
#define SCR_MAX_COLS 53
#define SCR_MAX_ROWS 30

/* CSI のパラメータは最大 4 個まで覚える (位置指定は
 * 2 個で足りる。余分は読み捨てる) */
#define SCR_CSI_MAX_PARAMS 4

typedef struct {
    int cols;
    int rows;
    char grid[SCR_MAX_ROWS][SCR_MAX_COLS];
    unsigned char dirty[SCR_MAX_ROWS];
    int cur_row;
    int cur_col;
    int esc; /* 0 = 通常、1 = ESC の直後、2 = CSI の途中 */
    /* CSI パラメータ解析の途中状態。csi_params[i] が -1 の
     * ときは「省略」で、最終バイトごとの既定値を使う */
    int csi_params[SCR_CSI_MAX_PARAMS];
    int csi_nparams;
    int csi_private; /* '?' 等の private marker があった */
    /* カーソル保存 (CSI s / ESC 7) の置き場 */
    int saved_row;
    int saved_col;
} scr_t;

/* グリッドを空白で初期化し、カーソルを左上に置く */
void scr_init(scr_t *s, int cols, int rows);

/* 全行を dirty にする (画面を取り直したとき用) */
void scr_mark_all(scr_t *s);

/* ストリーム解釈つきで 1 文字入れる (vtcon が使う)。
 * \n / \r / \b / DEL を処理し、CSI 最小セット
 * (カーソル移動・位置指定・消去・保存/復帰) を解釈する。
 * 未知の ESC / CSI シーケンスは最終バイトまで読み捨てる。
 * 満行で折り返し、末尾ではスクロールする。
 * その他の制御文字は捨てる */
void scr_putc(scr_t *s, char c);

/* グリッドへ直接 1 文字書く (エディタが使う)。
 * 範囲外は無視する */
void scr_put_at(scr_t *s, int row, int col, char c);

/* 行を NUL 終端の文字列として out に取り出す
 * (out は cols + 1 バイト以上あること) */
void scr_line(const scr_t *s, int row, char *out);

#endif

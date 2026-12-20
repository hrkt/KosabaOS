#ifndef KOSABAOS_GFX_H
#define KOSABAOS_GFX_H

#include <stdint.h>

/* gfx.h -- 画面表示 (描画 syscall と窓) のカーネル内 API。
 * 設計は doc/gfx-design.md、仕様は doc/syscalls.md の 43〜47。
 *
 * 窓は走者 (runner) ごとに 1 つで、geometry は走者番号から
 * 決まるレイアウト + レイアウト要求 (帯の窓・全画面、
 * syscall 51) で決まる。描画 syscall の座標は「自分の窓の
 * 内容領域の中の相対座標」で、原点の加算とクリップは
 * ここが担う。画面下部 24px の帯はカーネルの予約ではなく、
 * 要求したジョブ (時計) の窓である (doc/userland-design.md
 * 決定 4)。
 *
 * 描画先が無い環境 (virt で仮想ディスプレイも不在) では
 * 実描画をせず、呼び出しと窓の出来事を klog への要約行
 * だけで残す (オーディオダミーと同じ流儀。要約行は描画先
 * のある環境でも残るので、dmesg 経由の検証は両環境で
 * 同じになる)。 */

/* 論理画面の大きさ。LCD のある環境ではボード層 (lcd.h) の
 * 値が正本で、無い環境では現在の唯一のパネルに合わせた
 * 仮の値を返す (プログラムから見た geometry を環境で
 * 変えないため) */
int gfx_screen_w(void);
int gfx_screen_h(void);

/* syscall の実体 (trap.c の do_syscall から呼ばれる)。
 * runner は呼び出し元の走者番号 (0 = 前面、1〜 = ジョブ) */
int gfx_info(int runner, uint32_t out[4]);  /* out: 画面 w/h, 窓の内容 w/h */
int gfx_layout(int runner, int mode);  /* 51: 0 = 解放、1 = 帯、2 = 全画面 */

/* 表示バッファの口 (WM 段2、doc/wm-design.md 案B)。
 * バッファ自体は WM の private mmap で、カーネルは
 * 表示の持ち主の宣言 (70 fb_claim) と矩形送出の記録
 * (71 fb_flush) だけを持つ。持ち主は exec の段・
 * ジョブの段を表す level で区別する (前面の親子や
 * ジョブ同士を取り違えないため)。持ち主の間、
 * カーネル gfx の実描画は抑止される */
int gfx_fb_claim(int level, int on);   /* 70: 1 = 宣言、0 = 解放 */
int gfx_fb_owner_level(void);          /* 持ち主の level、無ければ -1 */
void gfx_fb_release_level(int level);  /* 終了・強制終了時の自動解放 */
void gfx_fb_flush_log(int level, int x, int y, int w, int h,
                      uint64_t fnv);   /* 71 の klog 要約行 */
int gfx_strip_runner(void);  /* 帯の窓の持ち主 (無ければ -1) */
void gfx_clear(int runner, uint32_t color);
void gfx_rect(int runner, int x, int y, int w, int h, uint32_t color);
void gfx_text(int runner, int x, int y, const char *s, int scale,
              uint32_t color);
void gfx_line(int runner, int x0, int y0, int x1, int y1,
              uint32_t color);

/* 窓の出来事 (trap.c から通知される。段B) */
void gfx_init(void);  /* 起動時に 1 回。前面の窓を開く */
void gfx_window_open(int runner, const char *title);   /* ジョブ開始 */
void gfx_window_done(int runner);                     /* ジョブ終了 */
void gfx_window_close(int runner);                    /* 回収・破棄 */
void gfx_set_focus(int runner);  /* コンソールの持ち主の変更 */
void gfx_fg_title(const char *title);  /* 前面の窓のタイトル更新 */

/* 画面全体の描き直し: 全面をデスクトップ色で消し、
 * 使用中の窓すべての枠・タイトルを描き直す。窓の中身は
 * 戻せない (カーネルは保持していない) ので、復帰範囲は
 * ここまで。レイアウト要求の変更や窓の回収で使う。
 * 出来事ではないので klog には残さない */
void gfx_desktop_repaint(void);

#endif

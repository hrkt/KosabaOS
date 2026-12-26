#ifndef KOSABAOS_UACCESS_H
#define KOSABAOS_UACCESS_H

#include <stdint.h>

/* uaccess.h -- ユーザーメモリ読み書きの境界 (実装は arch/<arch>/uaccess.c)
 *
 * ユーザー空間の仮想アドレスに対する検証とコピーを、アーキテクチャ
 * 側の仮想メモリ構造 (ページサイズ、恒等マップ/直接マップ、W^X、
 * スタックの demand paging) の後ろに隠すための最小プリミティブ群。
 * kernel/common/ は生物理アドレスへのキャストやページサイズ仮定を
 * 持たず、これらの口だけを使う。
 */

/* NUL 終端文字列を読む (最大 max-1 文字 + NUL。長ければ切り捨て)。
 * 翻訳できない住所に触れたら -1、成功は 0 */
int uaccess_copy_string(uint64_t va, char *buf, int max);

/* NUL 終端文字列を上限付きで厳密に読む (max は NUL 込みの上限)。
 * 上限以内に NUL が無いか翻訳できなければ -1。成功時は *len_out に
 * NUL 込みの長さを返す */
int uaccess_copy_string_strict(uint64_t va, char *dst, int max,
                               int *len_out);

/* カーネル → ユーザーへ n バイト写す。翻訳できなければ -1、成功は 0 */
int uaccess_copy_to_user(uint64_t va, const void *src, uint64_t n);

/* ユーザー → カーネルへ n バイト写す。翻訳できなければ -1、成功は 0 */
int uaccess_copy_from_user(void *dst, uint64_t va, uint64_t n);

/* ユーザー → カーネルへページ単位でまとめて写す (オーディオ等の大量転送用)。
 * 意味は uaccess_copy_from_user と同じ (翻訳できなければ -1) */
int uaccess_copy_from_user_bulk(void *dst, uint64_t va, uint64_t n);

/* ユーザーメモリの 64 ビットポインタ 1 本を読む (整列不問)。失敗 -1 */
int uaccess_copy_ptr(uint64_t va, uint64_t *out);

/* 範囲 [va, va + n) の全ページが翻訳可能 (未割当スタックなら伸長可)
 * であれば 1、そうでなければ 0 */
int uaccess_range_ok(uint64_t va, uint64_t n);

#endif

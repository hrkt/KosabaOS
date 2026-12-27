/* kernel/common/fdt.h -- アーキ非依存の最小 FDT (Flattened Device Tree) パーサ
 *
 * Devicetree Specification v0.4 の FDT バイナリ形式を読み取る。
 * 共通層では DTB の構造走査と生プロパティ取得だけを担い、
 * アドレス・割り込み番号・デバイス固有の解釈はボード層で行う。
 */

#ifndef KOSABAOS_FDT_H
#define KOSABAOS_FDT_H

#include <stdint.h>

/* ヘッダの妥当性検証 (magic / version / 各種オフセット境界)。妥当なら 0、不正なら -1 */
int fdt_check(const void *fdt);

/* DTB 全体サイズ (バイト)。不正なら 0 */
uint32_t fdt_totalsize(const void *fdt);

/* 絶対パスでノードを検索 ("/", "/chosen", "/memory" 等)。
 * 検索名の要素に '@' が無ければ "name@unit" にも前方一致する。
 * 見つかれば構造ブロック内オフセット (>= 0)、無ければ -1 */
int fdt_find_node(const void *fdt, const char *path);

/* compatible プロパティ (NUL 区切り文字列リスト) に compat を含む
 * 最初のノードを返す。無ければ -1 */
int fdt_find_compatible(const void *fdt, const char *compat);

/* ノード直下のプロパティを名前で取得する。
 * 見つからなければ NULL。len_out が非 NULL ならバイト長を書き込む */
const void *fdt_get_prop(const void *fdt, int node_off, const char *name,
                         int *len_out);

/* 32bit / 64bit ビッグエンディアン整数プロパティの読み出し。成功 0、失敗 -1 */
int fdt_get_u32(const void *fdt, int node_off, const char *name, uint32_t *out);
int fdt_get_u64(const void *fdt, int node_off, const char *name, uint64_t *out);

/* NUL 終端文字列プロパティの取得 (不正/未終端なら NULL) */
const char *fdt_get_string(const void *fdt, int node_off, const char *name);

/* 親ノードの #address-cells / #size-cells を使って reg[index] を読み出す。
 * 成功 0、失敗 -1 */
int fdt_get_reg(const void *fdt, int node_off, int index,
                uint64_t *addr_out, uint64_t *size_out);

#endif

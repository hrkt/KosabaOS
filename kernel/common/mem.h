#ifndef KOSABAOS_MEM_H
#define KOSABAOS_MEM_H

#include <stdint.h>

/* カーネル共通のメモリ操作 (mem.c)。
 *
 * カーネルは libc 無し (-ffreestanding -nostdlib) なので、
 * memcpy / memset / memmove はここで用意する。名前と形は
 * 標準のものに合わせてある。理由は2つ:
 *   1. コンパイラが構造体の代入や配列初期化、関数への
 *      optimize 属性の適用で勝手に memcpy / memset 呼び出しを
 *      出すことがあり、実体が無いとリンクできない
 *      (kernel/boards/virt/ramdisk.c で実際に踏んだ)。
 *   2. 手書きのバイト単位コピーが各所に散らばるのを止め、
 *      整列を守ったワード単位コピーを1か所に集める。
 *
 * 整列の約束: K210 は境界にそろっていない読み書きが
 * そのまま例外になるので、8 バイト単位で写すのは両端の
 * 整列が合うときだけにし、それ以外は 1 バイトずつ写す。
 * 呼び出し側は整列を気にしなくてよい。
 */

void *memcpy(void *dst, const void *src, uint64_t n);
void *memset(void *dst, int c, uint64_t n);
void *memmove(void *dst, const void *src, uint64_t n);

#endif

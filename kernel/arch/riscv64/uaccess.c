/* uaccess.c -- ユーザーメモリの読み書き (riscv64)
 *
 * ポインタはユーザーの仮想アドレスで渡される。現在の段の
 * 割り当て (vm.c の user_va_to_pa) で訳せる範囲だけを触る。
 * スタックの未割り当てページは、カーネル経由のコピーでも
 * demand paging が効くよう、伸ばしてから訳し直す (プログラムが
 * まだ触っていないスタック上のバッファを渡されても動くように)。
 *
 * カーネル側は恒等マップ (VA = PA) なので、翻訳後の物理アドレスを
 * そのままポインタとして読み書きする。この前提と 4KB ページ境界の
 * 切り出しを arch 層に閉じることで、共通コード側をアドレス空間の
 * 作りから切り離す。
 */

#include <stdint.h>
#include "uaccess.h"
#include "vm.h"
#include "mem.h"

static uint64_t user_pa(uint64_t va)
{
    uint64_t pa = user_va_to_pa(va);
    if (pa == 0 && vm_stack_grow(va)) {
        pa = user_va_to_pa(va);
    }
    return pa;
}

int uaccess_copy_string(uint64_t va, char *buf, int max)
{
    int i;
    for (i = 0; i < max - 1; i++) {
        uint64_t pa = user_pa(va + (uint64_t)i);
        char c;
        if (pa == 0) {
            return -1;
        }
        c = *(char *)pa;
        buf[i] = c;
        if (c == '\0') {
            return 0;
        }
    }
    buf[max - 1] = '\0';
    return 0;
}

int uaccess_copy_string_strict(uint64_t va, char *dst, int max,
                               int *len_out)
{
    int i;
    for (i = 0; i < max; i++) {
        uint64_t pa = user_pa(va + (uint64_t)i);
        char c;
        if (pa == 0) {
            return -1;
        }
        c = *(char *)pa;
        dst[i] = c;
        if (c == '\0') {
            *len_out = i + 1;
            return 0;
        }
    }
    return -1;  /* 上限以内に NUL が無い */
}

int uaccess_copy_to_user(uint64_t va, const void *src, uint64_t n)
{
    const unsigned char *p = (const unsigned char *)src;
    uint64_t i;
    for (i = 0; i < n; i++) {
        uint64_t pa = user_pa(va + i);
        if (pa == 0) {
            return -1;
        }
        *(unsigned char *)pa = p[i];
    }
    return 0;
}

int uaccess_copy_from_user(void *dst, uint64_t va, uint64_t n)
{
    unsigned char *p = (unsigned char *)dst;
    uint64_t i;
    for (i = 0; i < n; i++) {
        uint64_t pa = user_pa(va + i);
        if (pa == 0) {
            return -1;
        }
        p[i] = *(unsigned char *)pa;
    }
    return 0;
}

int uaccess_copy_ptr(uint64_t va, uint64_t *out)
{
    return uaccess_copy_from_user(out, va, 8);
}

/* 範囲 [va, va+n) が全部訳せるかを、ページごとに見る。
 * バイトごとに user_pa を呼ぶ版と意味は同じだが、
 * ページ表引きがページあたり 1 回で済む */
int uaccess_range_ok(uint64_t va, uint64_t n)
{
    uint64_t end = va + n;
    while (va < end) {
        if (user_pa(va) == 0) {
            return 0;
        }
        va = (va & ~4095ULL) + 4096;
    }
    return 1;
}

/* ページごとに訳して、そのページの中は一気に写す版。
 * 意味は uaccess_copy_from_user と同じ (訳せないページが
 * あれば -1)。大きな塊を運ぶ経路 (オーディオ) では、
 * バイトごとのページ表引き直しが実時間の予算を食い
 * 潰すので、こちらを使う (doc/audio-driver-design.md
 * の追補 2) */
int uaccess_copy_from_user_bulk(void *dst, uint64_t va, uint64_t n)
{
    unsigned char *p = (unsigned char *)dst;
    while (n > 0) {
        uint64_t pa = user_pa(va);
        uint64_t room, take;
        if (pa == 0) {
            return -1;
        }
        room = 4096 - (va & 4095);
        take = (n < room) ? n : room;
        memcpy(p, (const unsigned char *)pa, take);
        p += take;
        va += take;
        n -= take;
    }
    return 0;
}

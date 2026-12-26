/* uaccess.c -- ユーザーメモリの読み書き (arm64)
 *
 * カーネルは物理メモリを恒等マップ (VA = PA) しており、
 * ユーザー空間の VA は現在の段のページ台帳 (vm.c の user_va_to_pa)
 * 経由で物理アドレスへ翻訳して読み書きする。未割り当てスタック
 * ページへのアクセスでは demand paging (vm_stack_grow) を呼ぶ。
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
    return -1;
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

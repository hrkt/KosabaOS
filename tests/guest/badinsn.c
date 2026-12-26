/* badinsn.c -- エミュレーションできないトラップの検証プログラム
 *
 *   run badinsn     違法命令 (0x00000000) を実行する
 *   run badinsn fp  浮動小数点の misaligned アクセス (fld)
 *
 * どちらも M シムでは処理できず、段2 の転送でカーネルへ
 * 届いて、このプログラムだけが終了する (基板は死なない)。
 * "badinsn: before" の後に "badinsn: SURVIVED" が出たら失敗
 * (落ちずに通り抜けてしまった)。virt では違法命令は最初から
 * S へ届くので、同じ「プログラムだけ終了」になる (fp の方は
 * QEMU が misaligned を許容するので通ってしまう。実機専用)。
 * 詳細は doc/trap-recovery-design.md。
 */

#include <stdint.h>
#include "kosaba_syscall.h"

#define SYS_PUTC 1
#define SYS_EXIT 3

static long syscall3(long num, long a0, long a1, long a2)
{
    return kosaba_syscall3((long)num, (long)a0, (long)a1, (long)a2);
}

static void print(const char *s)
{
    while (*s)
        syscall3(SYS_PUTC, *s++, 0, 0);
}

static int streq(const char *a, const char *b)
{
    while (*a && *a == *b) {
        a++;
        b++;
    }
    return *a == *b;
}

static char buf[32];

int _start(int argc, char **argv)
{
    print("badinsn: before\n");
    if (argc >= 2 && streq(argv[1], "fp")) {
        /* 浮動小数点の misaligned アクセス */
        double d;
#if defined(__aarch64__)
        __asm__ volatile("ldr %d0, [%1, #1]" : "=w"(d) : "r"(buf));
#else
        __asm__ volatile("fld %0, 1(%1)" : "=f"(d) : "r"(buf));
#endif
        (void)d;
    } else {
        /* 違法命令 (全 0 は unimp) */
        __asm__ volatile(".word 0x00000000");
    }
    print("badinsn: SURVIVED\n");
    syscall3(SYS_EXIT, 0, 0, 0);
    return 0;
}

#ifndef KOSABAOS_USER_SYSCALL_H
#define KOSABAOS_USER_SYSCALL_H

/* kosaba_syscall.h -- ユーザープログラム共通のシステムコール呼び出し口
 *
 * 仕様の正本は doc/syscalls.md。
 *   - riscv64: ecall、番号 a7、引数 a0〜a4、戻り値 a0
 *   - aarch64: svc #0、番号 x8、引数 x0〜x4、戻り値 x0
 */

#if defined(__aarch64__)

static inline long kosaba_syscall5(long num, long a0, long a1, long a2,
                                   long a3, long a4)
{
    register long x0 asm("x0") = a0;
    register long x1 asm("x1") = a1;
    register long x2 asm("x2") = a2;
    register long x3 asm("x3") = a3;
    register long x4 asm("x4") = a4;
    register long x8 asm("x8") = num;
    __asm__ volatile("svc #0"
                     : "+r"(x0)
                     : "r"(x1), "r"(x2), "r"(x3), "r"(x4), "r"(x8)
                     : "memory");
    return x0;
}

static inline long kosaba_syscall3(long num, long a0, long a1, long a2)
{
    register long x0 asm("x0") = a0;
    register long x1 asm("x1") = a1;
    register long x2 asm("x2") = a2;
    register long x8 asm("x8") = num;
    __asm__ volatile("svc #0"
                     : "+r"(x0)
                     : "r"(x1), "r"(x2), "r"(x8)
                     : "memory");
    return x0;
}

static inline long kosaba_syscall2(long num, long a0, long a1)
{
    register long x0 asm("x0") = a0;
    register long x1 asm("x1") = a1;
    register long x8 asm("x8") = num;
    __asm__ volatile("svc #0"
                     : "+r"(x0)
                     : "r"(x1), "r"(x8)
                     : "memory");
    return x0;
}

static inline long kosaba_syscall1(long num, long a0)
{
    register long x0 asm("x0") = a0;
    register long x8 asm("x8") = num;
    __asm__ volatile("svc #0"
                     : "+r"(x0)
                     : "r"(x8)
                     : "memory");
    return x0;
}

static inline long kosaba_syscall0(long num)
{
    register long x0 asm("x0") = 0;
    register long x8 asm("x8") = num;
    __asm__ volatile("svc #0"
                     : "+r"(x0)
                     : "r"(x8)
                     : "memory");
    return x0;
}

#else /* riscv64 */

static inline long kosaba_syscall5(long num, long a0, long a1, long a2,
                                   long a3, long a4)
{
    register long r0 asm("a0") = a0;
    register long r1 asm("a1") = a1;
    register long r2 asm("a2") = a2;
    register long r3 asm("a3") = a3;
    register long r4 asm("a4") = a4;
    register long r7 asm("a7") = num;
    __asm__ volatile("ecall"
                     : "+r"(r0)
                     : "r"(r1), "r"(r2), "r"(r3), "r"(r4), "r"(r7)
                     : "memory");
    return r0;
}

static inline long kosaba_syscall3(long num, long a0, long a1, long a2)
{
    register long r0 asm("a0") = a0;
    register long r1 asm("a1") = a1;
    register long r2 asm("a2") = a2;
    register long r7 asm("a7") = num;
    __asm__ volatile("ecall"
                     : "+r"(r0)
                     : "r"(r1), "r"(r2), "r"(r7)
                     : "memory");
    return r0;
}

static inline long kosaba_syscall2(long num, long a0, long a1)
{
    register long r0 asm("a0") = a0;
    register long r1 asm("a1") = a1;
    register long r7 asm("a7") = num;
    __asm__ volatile("ecall"
                     : "+r"(r0)
                     : "r"(r1), "r"(r7)
                     : "memory");
    return r0;
}

static inline long kosaba_syscall1(long num, long a0)
{
    register long r0 asm("a0") = a0;
    register long r7 asm("a7") = num;
    __asm__ volatile("ecall"
                     : "+r"(r0)
                     : "r"(r7)
                     : "memory");
    return r0;
}

static inline long kosaba_syscall0(long num)
{
    register long r0 asm("a0") = 0;
    register long r7 asm("a7") = num;
    __asm__ volatile("ecall"
                     : "+r"(r0)
                     : "r"(r7)
                     : "memory");
    return r0;
}

#endif

#endif

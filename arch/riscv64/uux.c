/* uux.c -- ホストブリッジ経由で外部サービスを引く
 * ユーザープログラム (doc/host-bridge-design.md 段1)
 *
 *   run uux.elf wiki <語>
 *     リクエスト行 "wiki <語>\n" を syscall 59
 *     (host_bridge) でホスト側 (Wasm デモの JS) へ送り、
 *     応答の本文を標準出力へ出す。サービスの振り分けは
 *     ホスト側の仕事で、ここは引数を空白でつないで
 *     送るだけ。Nish のリダイレクトでファイルへも流せる
 *     (run uux.elf wiki KosabaOS > out.txt)。
 *
 *   ホストブリッジが無い環境 (実機・本物の QEMU) では
 *   "uux: host bridge not available" を標準エラーへ出して
 *   ステータス 1 で終わる。ホスト側のエラー (ERR 行) も
 *   標準エラーへ出してステータス 1。使い方が違えば
 *   ステータス 2。
 *
 * 応答の形は doc/syscalls.md のホストブリッジの節:
 *   OK <本文バイト数>\n<本文>   または   ERR <理由>\n
 */

#define SYS_EXIT 3
#define SYS_WRITE 10
#define SYS_HOST_BRIDGE 59

/* 応答バッファ。本文上限 64KB + 状態行の分。静的に持つ
 * (データ領域の BSS。virt でも k210 でも収まる大きさ) */
static char resp_buf[64 * 1024 + 1024];

static long syscall5(long num, long a0, long a1, long a2,
                     long a3, long a4)
{
    register long r0 asm("a0") = a0;
    register long r1 asm("a1") = a1;
    register long r2 asm("a2") = a2;
    register long r3 asm("a3") = a3;
    register long r4 asm("a4") = a4;
    register long r7 asm("a7") = num;
    asm volatile("ecall"
                 : "+r"(r0)
                 : "r"(r1), "r"(r2), "r"(r3), "r"(r4),
                   "r"(r7)
                 : "memory");
    return r0;
}

static void write_str(long fd, const char *s)
{
    long n = 0;
    while (s[n] != '\0') {
        n++;
    }
    syscall5(SYS_WRITE, fd, (long)s, n, 0, 0);
}

void _start(int argc, char **argv)
{
    char req[1024];
    long req_len = 0;
    long n;
    int i;

    if (argc < 2) {
        write_str(2, "usage: uux <service> [args...]\n");
        syscall5(SYS_EXIT, 2, 0, 0, 0, 0);
    }

    /* 引数を空白でつないでリクエスト行を作る */
    for (i = 1; i < argc; i++) {
        const char *a = argv[i];
        long j;
        if (i > 1) {
            if (req_len >= (long)sizeof(req) - 2) {
                break;
            }
            req[req_len++] = ' ';
        }
        for (j = 0; a[j] != '\0'; j++) {
            if (req_len >= (long)sizeof(req) - 2) {
                break;
            }
            req[req_len++] = a[j];
        }
    }
    req[req_len++] = '\n';

    n = syscall5(SYS_HOST_BRIDGE, (long)req, req_len,
                 (long)resp_buf, (long)sizeof(resp_buf), 0);
    if (n == -1) {
        write_str(2, "uux: host bridge not available\n");
        syscall5(SYS_EXIT, 1, 0, 0, 0, 0);
    }
    if (n == -2) {
        write_str(2, "uux: host bridge timeout\n");
        syscall5(SYS_EXIT, 1, 0, 0, 0, 0);
    }
    if (n == -3) {
        write_str(2, "uux: host bridge busy\n");
        syscall5(SYS_EXIT, 1, 0, 0, 0, 0);
    }
    if (n < 0) {
        write_str(2, "uux: host bridge error\n");
        syscall5(SYS_EXIT, 1, 0, 0, 0, 0);
    }

    /* 状態行の終わり (最初の改行) を探す */
    {
        long eol = 0;
        while (eol < n && resp_buf[eol] != '\n') {
            eol++;
        }
        if (n >= 3 && resp_buf[0] == 'O' && resp_buf[1] == 'K' &&
            resp_buf[2] == ' ') {
            /* 本文を標準出力へ。末尾に改行が無ければ足す */
            long body = eol + 1;
            if (body < n) {
                syscall5(SYS_WRITE, 1, (long)(resp_buf + body),
                         n - body, 0, 0);
                if (resp_buf[n - 1] != '\n') {
                    write_str(1, "\n");
                }
            }
            syscall5(SYS_EXIT, 0, 0, 0, 0, 0);
        }
        /* ERR 行 (または想定外の形) はそのまま標準エラーへ */
        write_str(2, "uux: ");
        syscall5(SYS_WRITE, 2, (long)resp_buf,
                 eol < n ? eol + 1 : n, 0, 0);
        syscall5(SYS_EXIT, 1, 0, 0, 0, 0);
    }
}

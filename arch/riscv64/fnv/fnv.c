/* fnv.c -- ファイルの FNV-1a-64 を出す小さいコマンド
 *
 *   run fnv.elf <path> [path ...]
 *
 * 各ファイルについて 1 行出す:
 *   fnv=<16桁16進> size=<バイト数> <path>
 * 開けないファイルはエラーを出して次へ進む。
 * 終了ステータス: 0 = 全部成功、1 = どれか失敗、
 * 2 = 引数なし。
 *
 * IwaC の C サブセットで書く (recv.c と同じ流儀)。
 * 入口は main(argc, argv)、出力は組み込み putc、
 * システムコールは組み込み syscall3。文字リテラルは
 * 使わず文字コードを数で書く。ファイルスコープには
 * char 配列だけ置く。
 *
 * FNV-1a-64: basis 0xCBF29CE484222325、
 * prime 0x100000001B3。RECV.ELF の DONE 行や
 * カーネルの audio close ログと同じ値になる。
 */

#define SYS_OPEN 4
#define SYS_READ 5
#define SYS_CLOSE 6

char g_buf[4096];   /* 読みバッファ */

void out_str(char *s)
{
    while (*s != 0) {
        putc(*s);
        s = s + 1;
    }
}

void out_dec(int64 v)
{
    char tmp[24];
    int64 n;
    n = 0;
    if (v == 0) {
        putc(48);
        return;
    }
    while (v > 0) {
        tmp[n] = (char)(48 + v % 10);
        n = n + 1;
        v = v / 10;
    }
    while (n > 0) {
        n = n - 1;
        putc(tmp[n]);
    }
}

/* FNV-1a-64 の値を 16 桁 16 進 (小文字) で出す */
void out_fnv(int64 v)
{
    int64 i;
    int64 d;
    i = 0;
    while (i < 16) {
        d = (v >> 60) & 15;
        if (d < 10) {
            putc((int32)(48 + d));
        } else {
            putc((int32)(87 + d));
        }
        v = v << 4;
        i = i + 1;
    }
}

/* 1 ファイル分。0 = 成功、1 = 失敗 */
int32 fnv_one(char *path)
{
    int64 fd;
    int64 n;
    int64 i;
    int64 size;
    int64 fnv;
    int64 fnv_prime;

    fd = syscall3(SYS_OPEN, path, 0, 0);
    if (fd < 0) {
        out_str("fnv: cannot open ");
        out_str(path);
        putc(10);
        return 1;
    }
    fnv = 52210;
    fnv = (fnv << 16) | 40164;
    fnv = (fnv << 16) | 33826;
    fnv = (fnv << 16) | 8997;
    fnv_prime = ((int64)256 << 32) + 435;
    size = 0;
    while (1) {
        n = syscall3(SYS_READ, fd, g_buf, 4096);
        if (n < 0) {
            out_str("fnv: read error ");
            out_str(path);
            putc(10);
            syscall3(SYS_CLOSE, fd, 0, 0);
            return 1;
        }
        if (n == 0) {
            break;
        }
        i = 0;
        while (i < n) {
            fnv = (fnv ^ (int64)(g_buf[i] & 255)) * fnv_prime;
            i = i + 1;
        }
        size = size + n;
    }
    syscall3(SYS_CLOSE, fd, 0, 0);
    out_str("fnv=");
    out_fnv(fnv);
    out_str(" size=");
    out_dec(size);
    putc(32);
    out_str(path);
    putc(10);
    return 0;
}

int32 main(int32 argc, char **argv)
{
    int32 i;
    int32 rc;
    int32 r;
    if (argc < 2) {
        out_str("usage: fnv <path> [path ...]");
        putc(10);
        return 2;
    }
    rc = 0;
    i = 1;
    while (i < argc) {
        r = fnv_one(argv[i]);
        if (r != 0) {
            rc = 1;
        }
        i = i + 1;
    }
    return rc;
}

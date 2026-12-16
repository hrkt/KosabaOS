/* oled.c -- SSD1315 OLED に文字列を出すユーザープログラム
 * (doc/oled-design.md、syscall 48 / 49)
 *
 *   run oled <単語> [単語...]   引数を空白でつないで表示
 *   run oled clear              消去する
 *   run oled line <行> <単語...> 1 行だけ描く (syscall 56)
 *
 * 折り返しはカーネル側 (ssd1315.c) が行う。文字は
 * そのまま出る (小文字も字形がある)。
 * 単語 "|" と "\\n" は改行の合図 (ima と同じ。Nish では
 * | がパイプ演算子なので、シェルからは \\n と書く)。表示できたら
 * "oled: done" と出してステータス 0、OLED が無い環境では
 * "oled: no display" と出してステータス 3、引数が無ければ
 * 使い方を出してステータス 2 で終わる
 * (test.sh のシナリオ AI、test-k210.py の K27 が見る)。
 */

#define SYS_PUTC 1
#define SYS_EXIT 3
#define SYS_OLED_TEXT 48
#define SYS_OLED_CLEAR 49
#define SYS_OLED_LINE 56

static long syscall3(long num, long a0, long a1, long a2)
{
    register long r0 asm("a0") = a0;
    register long r1 asm("a1") = a1;
    register long r2 asm("a2") = a2;
    register long r7 asm("a7") = num;
    asm volatile("ecall"
                 : "+r"(r0)
                 : "r"(r1), "r"(r2), "r"(r7)
                 : "memory");
    return r0;
}

static void putc_(char c) { syscall3(SYS_PUTC, c, 0, 0); }

static void puts_(const char *s)
{
    while (*s != '\0') {
        putc_(*s);
        s++;
    }
}

static void exit_(long status)
{
    syscall3(SYS_EXIT, status, 0, 0);
    for (;;) {
    }
}

static int str_eq(const char *a, const char *b)
{
    while (*a && *a == *b) {
        a++;
        b++;
    }
    return *a == *b;
}

void _start(int argc, char **argv)
{
    char buf[176];
    int n = 0;
    int i, k;

    if (argc < 2) {
        puts_("usage: run oled <words...> | clear\n");
        exit_(2);
    }

    if (argc >= 3 && str_eq(argv[1], "line")) {
        /* run oled line <行 0-7> <単語...>: 1 行だけ描く
         * (syscall 56、doc/screen-layer-design.md 段2) */
        long r;
        if (argc < 4 || argv[2][0] < '0' || argv[2][0] > '7' ||
            argv[2][1] != '\0') {
            puts_("usage: run oled line <0-7> <words...>\n");
            exit_(2);
        }
        for (i = 3; i < argc; i++) {
            if (i > 3 && n < (int)sizeof(buf) - 1)
                buf[n++] = ' ';
            for (k = 0; argv[i][k] && n < (int)sizeof(buf) - 1; k++)
                buf[n++] = argv[i][k];
        }
        buf[n] = '\0';
        r = syscall3(SYS_OLED_LINE, argv[2][0] - '0', (long)buf, 0);
        if (r == -2) {
            puts_("usage: run oled line <0-7> <words...>\n");
            exit_(2);
        }
        if (r != 0) {
            puts_("oled: no display\n");
            exit_(3);
        }
        puts_("oled: line done\n");
        exit_(0);
    }

    if (argc == 2 && str_eq(argv[1], "clear")) {
        if (syscall3(SYS_OLED_CLEAR, 0, 0, 0) != 0) {
            puts_("oled: no display\n");
            exit_(3);
        }
        puts_("oled: cleared\n");
        exit_(0);
    }

    /* 引数を空白 1 つでつなぐ (入りきらない分は切る)。
     * 単語 "\\n" は改行の合図 "|" に置き換える */
    for (i = 1; i < argc; i++) {
        if (i > 1 && n < (int)sizeof(buf) - 1)
            buf[n++] = ' ';
        if (str_eq(argv[i], "\\n")) {
            if (n < (int)sizeof(buf) - 1)
                buf[n++] = '|';
            continue;
        }
        for (k = 0; argv[i][k] && n < (int)sizeof(buf) - 1; k++)
            buf[n++] = argv[i][k];
    }
    buf[n] = '\0';

    if (syscall3(SYS_OLED_TEXT, (long)buf, 0, 0) != 0) {
        puts_("oled: no display\n");
        exit_(3);
    }
    puts_("oled: done\n");
    exit_(0);
}

/* screen-test.c -- 画面層核 (screen.c) のホスト側単体テスト。
 *
 * CSI 最小セットの解釈を、グリッドとカーソル位置で確かめる。
 * QEMU を介さずホストの cc で回せる形にしてある:
 *
 *   cc -I userland/system -o /tmp/screen-test \
 *      tests/host/screen-test.c userland/system/screen.c
 *   /tmp/screen-test
 *
 * test.sh シナリオ CG がこれを回す。失敗があれば終了
 * コード 1 で、どの確認で落ちたかを出す。
 */
#include <stdio.h>
#include <string.h>

#include "screen.h"

static scr_t scr;
static int checks;
static int fails;

static void feed(const char *s)
{
    while (*s != '\0') {
        scr_putc(&scr, *s);
        s++;
    }
}

static void expect_line(int row, const char *want)
{
    char buf[SCR_MAX_COLS + 1];
    int i;
    checks++;
    scr_line(&scr, row, buf);
    /* 末尾の空白は比べない */
    for (i = (int)strlen(buf) - 1; i >= 0 && buf[i] == ' '; i--)
        buf[i] = '\0';
    if (strcmp(buf, want) != 0) {
        printf("FAIL line %d: got [%s] want [%s]\n", row, buf, want);
        fails++;
    }
}

static void expect_cursor(int row, int col)
{
    checks++;
    if (scr.cur_row != row || scr.cur_col != col) {
        printf("FAIL cursor: got (%d,%d) want (%d,%d)\n",
               scr.cur_row, scr.cur_col, row, col);
        fails++;
    }
}

int main(void)
{
    /* 基本の印字と改行 (従来の振る舞い) */
    scr_init(&scr, 10, 4);
    feed("ab\ncd");
    expect_line(0, "ab");
    expect_line(1, "cd");
    expect_cursor(1, 2);

    /* 位置指定 CSI H と上書き */
    feed("\x1b[1;4HX");
    expect_line(0, "ab X");
    expect_cursor(0, 4);
    feed("\x1b[HY");
    expect_line(0, "Yb X");
    expect_cursor(0, 1);

    /* 上下左右と端での丸め */
    feed("\x1b[2B\x1b[3C");
    expect_cursor(2, 4);
    feed("\x1b[99A\x1b[99D");
    expect_cursor(0, 0);
    feed("\x1b[99B\x1b[99C");
    expect_cursor(3, 9);

    /* 列・行指定 */
    feed("\x1b[3G");
    expect_cursor(3, 2);
    feed("\x1b[2d");
    expect_cursor(1, 2);

    /* 次/前の行の先頭 */
    feed("\x1b[E");
    expect_cursor(2, 0);
    feed("\x1b[2F");
    expect_cursor(0, 0);

    /* 行末消去 (Nish の行編集が使う形) */
    scr_init(&scr, 10, 4);
    feed("hello world");
    feed("\x1b[1;6H\x1b[K");
    expect_line(0, "hello");
    expect_cursor(0, 5);

    /* 行頭消去と行全部消去 */
    feed("\x1b[2K");
    expect_line(0, "");
    feed("\x1b[Habcdef\x1b[1;4H\x1b[1K");
    expect_line(0, "    ef");

    /* 画面クリア (Nish の clear が使う形) */
    scr_init(&scr, 10, 4);
    feed("one\ntwo\nthree");
    feed("\x1b[2J\x1b[H");
    expect_line(0, "");
    expect_line(1, "");
    expect_line(2, "");
    expect_cursor(0, 0);

    /* カーソル以降 / 先頭からの画面消去 */
    feed("aa\nbb\ncc");
    feed("\x1b[2;2H\x1b[J");
    expect_line(0, "aa");
    expect_line(1, "b");
    expect_line(2, "");
    feed("\x1b[2;1Hzz\x1b[1J");
    expect_line(0, "");
    expect_line(1, "");

    /* n 文字消去 */
    scr_init(&scr, 10, 4);
    feed("abcdef\x1b[1;2H\x1b[3X");
    expect_line(0, "a   ef");

    /* カーソル保存 / 復帰 (CSI s/u と ESC 7/8) */
    feed("\x1b[3;5H\x1b[s\x1b[1;1H\x1b[u");
    expect_cursor(2, 4);
    feed("\x1b" "7\x1b[1;1H\x1b" "8");
    expect_cursor(2, 4);

    /* 色と private marker と未知は読み捨てて文字が残る */
    scr_init(&scr, 10, 4);
    feed("\x1b[1;31mred\x1b[0m \x1b[?25l\x1b[?25hplain");
    expect_line(0, "red plain");

    /* 文字集合指定などの ESC シーケンスも読み捨てる */
    feed("\x1b(B!");
    expect_line(0, "red plain!");

    /* 折り返しとスクロール (従来の振る舞い) */
    scr_init(&scr, 5, 2);
    feed("1234567890ab");
    expect_line(0, "67890");
    expect_line(1, "ab");

    /* OLED の 21x8 でも壊れない */
    scr_init(&scr, 21, 8);
    feed("\x1b[8;20H*\x1b[1;1Htop");
    expect_line(0, "top");
    expect_cursor(0, 3);
    {
        char buf[SCR_MAX_COLS + 1];
        scr_line(&scr, 7, buf);
        checks++;
        if (buf[19] != '*') {
            printf("FAIL oled corner: [%s]\n", buf);
            fails++;
        }
    }

    /* dirty が立つこと (消去と印字) */
    scr_init(&scr, 10, 4);
    feed("x");
    checks++;
    if (!scr.dirty[0]) {
        printf("FAIL dirty after print\n");
        fails++;
    }
    scr.dirty[0] = 0;
    feed("\x1b[2J");
    checks++;
    if (!scr.dirty[0] || !scr.dirty[3]) {
        printf("FAIL dirty after clear\n");
        fails++;
    }

    printf("screen-test: %d checks, %d fails\n", checks, fails);
    return fails != 0;
}

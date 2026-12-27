/* kernel.c -- KosabaOS カーネル本体 (riscv64)
 *
 * start.S がスタックと .bss の準備をしてから呼ぶ、C 側の入口。
 *   1. UART を初期化する
 *   2. トラップ (例外・割り込み) の受け口を有効にし、
 *      タイマ割り込みで 1 秒ごとに tick と出す (ステップ 2)
 *   3. Sv39 ページングを有効にする (恒等マッピング)
 *   4. hello を出す
 *   5. 打たれたキーをそのまま打ち返す (echo) を繰り返す。
 *      例外として 'x' キーはページフォルトのデモ、'u' キーは
 *      ユーザープログラムの実行 (ステップ 4) を起動する
 * echo のループはタイマ割り込みに何度も割り込まれるが、
 * レジスタの退避と復元のおかげで何事もなく続きが動く。
 */

#include <stdint.h>
#include "board.h"
#include "uart.h"
#include "klog.h"
#include "trap.h"
#include "vm.h"
#include "page.h"
#include "proc.h"
#include "elf.h"
#include "fs.h"
#include "ssd1315.h"
#include "wdt.h"
#include "smp.h"
#include "time.h"
#include "saver.h"  /* 入力活動の記録とキー待ちの申告 */
#include "input.h"  /* 入力の振り分け (デバイスフレームの横取り) */
#include "bridge.h" /* ホストブリッジのプローブ (Wasm デモ連携) */
#include "display.h" /* 仮想ディスプレイのプローブ (Wasm デモ連携) */
#include "host_audio.h" /* 仮想オーディオのプローブ (Wasm デモ連携) */
#include "gfx.h"    /* プローブ後のデスクトップ描き直し用 */
#include "version.h" /* カーネルのバージョン文字列 */
#if defined(BOARD_FEATURE_EARLY_INIT) && BOARD_FEATURE_EARLY_INIT
extern void board_early_init(void);
#endif
#if BOARD_FEATURE_LCD
#include "lcd.h"  /* ボード付属 LCD へのステータス表示 (k210 のみ) */

/* LCD の NOW 行: プロジェクトの現在地。ステップが進んだら
 * ここを書き換える (済んだものはステージ行へ移す) */
#define LCD_NOW_TEXT "NOW: STEP5 NISH + EXEC"
#endif

#if BOARD_FEATURE_SMODE_PATH
/* user.S: ユーザーモードへ降り、プログラムが exit したら戻る */
extern void user_launch(unsigned long entry, unsigned long user_stack_top,
                        unsigned long argc, unsigned long argv,
                        unsigned long envp);
#endif

#if BOARD_FEATURE_SMODE_PATH
/* ユーザープログラムを名前で実行する (ステップ 4 で導入、
 * ELF 化とファイルシステム経由の取得はステップ 6)。
 * ファイルシステムから名前で引いて、ローダ (elf.c) で配置
 * してから降りる。プログラムが exit するか保護違反で
 * 終わると、ここへ戻ってくる。 */
static void start_user_named(const char *name)
{
    struct fs_file *f = fs_find(name);
    struct user_pages *up = vm_pages(0);  /* 根のプログラムは段 0 */
    uint64_t entry;

    if (f == 0) {
        kputs("\n[kernel] file not found\n");
        return;
    }
    /* 前のプログラムのページが残っていれば返してから、
     * 段 0 の台帳へ読み直す (ページは実需割り当て) */
    vm_pages_release(0);
    entry = elf_load_to(f, up);
    if (entry == 0 || vm_stack_prepare(up, 16384) != 0) {
        vm_pages_release(0);
        kputs("\n[kernel] failed to load user program\n");
        return;
    }
    kputs("\n[kernel] starting ");
    kputs(name);
    kputc('\n');
    proc_set_cwd("/");  /* 直接起動はルートから始める (段4) */
    /* カーネルから直接起動する場合の引数は {プログラム名} のみ。
     * 環境は固定の初期環境を渡す (環境変数段0、
     * doc/env-design.md)。通常の根は getty で、getty が
     * 出力先に合わせて TERM を分けて常駐と Nish へ渡し直す。
     * ここでの TERM=vt100 は起動直後のシリアルコンソールに
     * 合わせた値。PATH は Nish の固定検索順 (cwd → /bin →
     * /usr/bin → /mnt/sd) をそのまま写したもので、検索の
     * 環境化は段2。COLUMNS / TZ / USER / LOGNAME は置かない
     * (理由は env-design.md 2.6) */
    {
        static const char *const initial_env[] = {
            "PATH=.:/bin:/usr/bin:/mnt/sd",
            "HOME=/",
            "SHELL=/bin/nish",
            "TERM=vt100",
            "LANG=C.UTF-8",
            "TMPDIR=/tmp",
            "PWD=/",
        };
        const char *tokens[1];
        uint64_t argv_va, envp_va, sp;
        int envc = (int)(sizeof(initial_env) /
                         sizeof(initial_env[0]));
        int env_total = 0;
        int i;
        for (i = 0; i < envc; i++) {
            int j = 0;
            while (initial_env[i][j] != '\0') {
                j++;
            }
            env_total += j + 1;  /* NUL 込み */
        }
        tokens[0] = name;
        sp = user_stack_setup_argv_env(up, 1, tokens, envc,
                                       initial_env, &argv_va,
                                       &envp_va);
        if (sp == 0) {
            vm_pages_release(0);
            kputs("\n[kernel] failed to load user program\n");
            return;
        }
        vm_apply_pages(0);  /* 台帳をページ表へ反映してから降りる */
        trap_fg_root_name(name);  /* ps の run 0 行の表示名 */
        trap_fg_root_env(envp_va, envc, env_total);
        user_launch(entry, sp, 1, argv_va, envp_va);
    }
    vm_pages_release(0);  /* 終わったらページをプールへ返す */
    kputs("\n[kernel] back from user program\n");
}
#endif /* BOARD_FEATURE_SMODE_PATH */

/* カーネルコンソールの 1 文字待ち。待ちの間もスケジューラを
 * 回し、寝ているタスク (時計) が起きられるようにする
 * (スケジューラ段2)。コンソールの入力待ちで OS の他の仕事が
 * 止まらないための口で、待ちの合間に sched_poll() を呼ぶ */
static char console_getc(void)
{
    int c;

    while ((c = input_try_getc()) < 0) {
        sched_poll();
    }
    /* 入力活動 (スクリーンセーバーの物差し。コンソールの
     * キー入力と行入力の両方がここを通る) */
    saver_note_activity();
    return (char)c;
}

/* カーネルコンソールの行入力: エコーと BS だけの最小実装。
 * 入った文字数を返す (buf は NUL 終端される) */
static int console_read_line(char *buf, int cap)
{
    int n = 0;

    for (;;) {
        char c = console_getc();
        if (c == '\n' || c == '\r') {
            uart_puts("\r\n");
            break;
        }
        if ((c == '\b' || c == 0x7F) && n > 0) {
            n--;
            uart_puts("\b \b");
            continue;
        }
        if (c >= ' ' && c < 0x7F && n < cap - 1) {
            buf[n++] = c;
            uart_putc(c);
        }
    }
    buf[n] = 0;
    return n;
}

/* 壁時計を 1 行出す (コンソール + ログ、doc/time.md)。
 * 形は "wall: 2026-11-06 14:05:22 UTC (epoch ...)"、
 * 未設定なら "wall: (RTC not set)" */
static void print_wall_clock(void)
{
    struct datetime dt;
    char buf[20];

    if (time_read(&dt) != 0) {
        kputs("wall: (RTC not set)\n");
        return;
    }
    time_format(&dt, buf);
    kputs("wall: ");
    kputs(buf);
    kputs(" UTC (epoch ");
    kput_dec(time_to_epoch(&dt));
    kputs(")\n");
}

/* 't' キー: 壁時計を出して、設定の行入力に入る。
 * プロンプトと入力のエコーは UART にだけ出し、結果の
 * 行は kputs で出す (コンソールと klog の両方に残る) */
static void console_wall_clock(void)
{
    char line[32];
    struct datetime dt;

    uart_putc('\n');
    print_wall_clock();
    uart_puts("set time? (YYYY-MM-DD hh:mm:ss, empty = keep): ");
    if (console_read_line(line, (int)sizeof(line)) == 0) {
        kputs("time: kept\n");
        return;
    }
    if (time_parse(line, &dt) != 0) {
        kputs("time: bad format (want YYYY-MM-DD hh:mm:ss)\n");
        return;
    }
    if (time_set(&dt) != 0) {
        kputs("time: cannot set on this board\n");
        return;
    }
    time_format(&dt, line);
    kputs("time set: ");
    kputs(line);
    kputs(" UTC\n");
    print_wall_clock();  /* 読み戻して確かめる */
}

#if BOARD_FEATURE_LCD
/* スプラッシュの進行ブロック (doc/userland-design.md 決定 2:
 * 生存・進行の表示はピクセル操作で)。枠でなく薄い塗りで
 * 5 つ並べ、初期化が進むたびに 1 つずつ緑に点ける。
 * 対応: 0=ボード初期化、1=トラップ/VM/スケジューラ、
 * 2=ファイルシステム、3=シェル起動、4=カーネルコンソール */
static void splash_block(uint32_t i, int lit)
{
    lcd_fill_rect(28 + i * 32, 116, 24, 12,
                  lit ? LCD_RGB(140, 240, 140) : LCD_RGB(70, 70, 70));
}

static void splash_blocks_draw(void)
{
    uint32_t i;
    for (i = 0; i < 5; i++) {
        splash_block(i, 0);
    }
}
#endif

/* 起動スプラッシュのロゴ (ASCII アート)。OpenSBI のバナーの
 * 直後に出し、ここから KosabaOS が始まることを示す。
 * 静かな起動の方針 (常駐の起動ログは dmesg 側) とは別で、
 * ロゴはログではなく顔としてコンソールに出す。
 *
 * 出力は kputs なので UART 固定で、OLED (21 桁) や LCD 端末
 * (vtcon、53 桁) には届かない。コンソールの行き先は getty が
 * 後から切り替える形で、過去のカーネル出力が端末側へ
 * 流し直されることもない。約 38 桁のロゴ行が OLED で
 * 折り返して崩れる心配は、この経路では起きない。
 *
 * 形は assets/logo.svg の K ロゴ (直線の K の開いた所に
 * 縞模様の抽象サバ) を 9 行の ASCII で描いたもの。K は
 * #、サバは o で、縞は空白の2本として残してある。縦棒と
 * シェブロンの斜線は、どちらも 4 文字分の太さに揃えた。 */
static void print_boot_logo(void)
{
    kputs("\n"
          "####          ####\n"
          "####       ####\n"
          "####    ####\n"
          "#### ####   oo oo oooo  oo\n"
          "########  <o oooo ooooooooo   KosabaOS\n"
          "#### ####   oo oo oooo  oo\n"
          "####    ####\n"
          "####       ####\n"
          "####          ####\n"
          "\n");
}

void kmain(void)
{
    uart_init();
    print_boot_logo();
#if defined(BOARD_FEATURE_EARLY_INIT) && BOARD_FEATURE_EARLY_INIT
    board_early_init();
#endif
#if BOARD_FEATURE_LCD
    /* LCD にロゴと状態表示を出す。ロゴはビットマップ、
     * 進行はブロックの点灯で示す (doc/userland-design.md
     * 決定 2)。残りの行は実測値 (クロック・ファイル数) を
     * 含む読み出しで、当面はテキストのまま */
    lcd_init();
    lcd_fill_rect(0, 0, LCD_WIDTH, LCD_HEIGHT, LCD_RGB(24, 24, 24));
    lcd_draw_logo(64, 12, LCD_WHITE);
    /* ボード名 + 実測クロック (board_cpu_freq は sysctl 読み戻し) */
    lcd_draw_text(88, 48, "BOARD K210", 2, LCD_RGB(150, 150, 150));
    {
        uint32_t w = lcd_draw_u32(214, 48, board_cpu_freq() / 1000000,
                                  2, LCD_RGB(150, 150, 150));
        lcd_draw_text(214 + w + 6, 48, "MHZ", 2, LCD_RGB(150, 150, 150));
    }
    /* プロジェクトのゴールと現在地 */
    lcd_draw_text(22, 74, "GOAL: HELLO WORLD ON HW", 2, LCD_RGB(140, 240, 140));
    lcd_draw_text(28, 94, LCD_NOW_TEXT, 2, LCD_RGB(255, 210, 110));
    splash_blocks_draw();
    splash_block(0, 1);  /* ボード初期化まで来た */
#endif
#if BOARD_FEATURE_SMODE_PATH
    trap_init();  /* タイマ割り込みを開始 (1 秒ごとに tick と表示) */
    page_init();  /* ページアロケータ (プールはボード依存) */
    /* 起動時の基本情報をログに残す (dmesg で読み返せる) */
    kputs("page: pool total ");
    kput_dec(page_total_count());
    kputs(", free ");
    kput_dec(page_free_count());
    kputc('\n');
    vm_init();    /* Sv39 ページングを有効にする (ステップ 3) */
    bridge_probe(); /* ホストブリッジの有無 (doc/host-bridge-design.md。
                     * プローブ読みのフォルトを trap_handler が
                     * 受け止めるので、スケジューラ開始前に行う) */
    display_probe(); /* 仮想ディスプレイの有無
                      * (doc/wasm-display-design.md。bridge と同じ形) */
    host_audio_probe(); /* 仮想オーディオの有無
                         * (doc/wasm-audio-design.md。bridge と同じ形) */
    if (display_present()) {
        /* gfx_init の窓枠はプローブ前に描かれて届いていない
         * ので、デスクトップと枠を描き直す (帯や端末の中身は
         * 各走者の cadence で描かれる) */
        gfx_desktop_repaint();
    }
    smp_start();  /* hart1 を起こす (SMP 段1)。ページ表が
                   * 有効になってからでないと渡せない */
    sched_start();  /* 時計タスクの常駐開始 (スケジューラ段2)。
                     * 以後、入力待ちの間も時計が進む */
    board_wdt_start();  /* ウォッチドッグ開始 (段3)。餌やりは
                         * 時計タスクの起床が担う */
    oled_bootstrap();  /* OLED (SSD1315) の起動表示。無くても
                        * 起動は続ける (doc/oled-design.md) */
#endif
#if BOARD_FEATURE_MMODE_TRAP
    mtrap_init(); /* M モードのタイマ割り込み (CLINT 直叩き、k210) */
#endif
#if BOARD_FEATURE_LCD
    splash_block(1, 1);  /* トラップ・VM・スケジューラまで来た */
#endif
    fs_init();    /* RAM ファイルシステム (ステップ 6) */
#if BOARD_FEATURE_LCD
    splash_block(2, 1);  /* ファイルシステムまで来た */
    /* 機械の状態: hart1 は SMP 段1で起こす、FS のファイル数 */
    lcd_draw_text(28, 198, "HART1 SMP FS", 2, LCD_RGB(150, 150, 150));
    {
        uint32_t w = lcd_draw_u32(196, 198, (uint64_t)fs_count(),
                                  2, LCD_RGB(150, 150, 150));
        lcd_draw_text(196 + w + 6, 198, "FILES", 2, LCD_RGB(150, 150, 150));
    }
#endif
    kputs("hello from KosabaOS " BOARD_HELLO_SUFFIX "\n");

    /* どの版のカーネルか 1 行残す (実機・Wasm デモで
     * 焼けている版を確かめるため)。kputs なので klog にも
     * 残り、dmesg で読み返せる。ブート後は uname が
     * kernel_version syscall (35) で同じ文字列を出す */
    kputs("version: KosabaOS ");
    kputs(KERNEL_VERSION_STRING);
    kputs("\n");

    /* 壁時計の状態を 1 行残す (doc/time.md)。
     * k210 ではこの最初の読みが RTC の遅延初期化を兼ねる */
    {
        struct datetime dt;
        char tbuf[20];
        if (time_read(&dt) == 0) {
            time_format(&dt, tbuf);
            kputs("time: wall clock ");
            kputs(tbuf);
            kputs(" UTC\n");
        } else {
            kputs("time: no wall clock (RTC not set or absent)\n");
        }
    }

#if BOARD_FEATURE_SMODE_PATH
    /* 最初のユーザープログラムは番人 getty (段4)。
     * getty が常駐プログラムを起こし、シェル Nish を
     * 前面で exec する。Nish で exit すると getty も
     * 終わり、下のカーネルコンソールに落ちる */
#if BOARD_FEATURE_LCD
    splash_block(3, 1);  /* getty を起こすところまで来た */
#endif
    start_user_named("sbin/getty");
    kputs("[kernel] kernel console "
          "(u: uprog, s: getty, m: multitask, l: files, "
          "x: fault, p: pages, t: time)\n");
#endif

#if BOARD_FEATURE_LCD
    splash_block(4, 1);  /* カーネルコンソールが受け付けられる */
    /* 帯 (画面下部) は時計 clock の窓なので、カーネルは
     * ここでは何も描かない (doc/userland-design.md 決定 4) */
#endif

    for (;;) {
        char c;
        c = console_getc();  /* 待ちの間は常駐タスクも進む */
#if BOARD_FEATURE_SMODE_PATH
        if (c == 'x') {
            vm_fault_demo();   /* 'x' キーでページフォルトのデモ */
        }
        if (c == 'u') {
            start_user_named("sbin/uprog");  /* 'u' キーで実行 */
            continue;
        }
        if (c == 's') {
            start_user_named("sbin/getty");  /* 's' キーで getty
                                             * (番人経由で Nish) */
            continue;
        }
        if (c == 'm') {
            proc_demo();       /* 'm' キーでマルチタスクのデモ */
            continue;
        }
        if (c == 'p') {
            page_demo();       /* 'p' キーでページアロケータのデモ */
            continue;
        }
#endif
        if (c == 'l') {
            uart_putc('\n');
            fs_list();         /* 'l' キーでファイル一覧 */
            continue;
        }
        if (c == 't') {
            console_wall_clock();  /* 't' キーで壁時計の表示と設定 */
            continue;
        }
        uart_putc(c);          /* そのまま打ち返す */
    }
}

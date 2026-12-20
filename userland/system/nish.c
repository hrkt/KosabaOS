/* nish.c -- KosabaOS のシェル "Nish" (ユーザー空間のプログラム)
 *
 * U モードで動く対話プログラム。文字の出し入れもファイルの
 * 読み書きもプログラムの実行も、全部システムコール経由
 * (仕様は doc/syscalls.md)。
 *
 * 起動すると最初に立ち上がる「主役」のプログラム。
 * exit するとカーネルのコンソールに落ちる。
 *
 * コマンド:
 *   help            この一覧
 *   nils [ディレクトリ]  ファイル一覧 (省略時は cwd)
 *   nicat <名前>    ファイルの中身を表示
 *     (nils / nicat は Nish 組み込み。外部版 ls / cat と
 *     被らないよう ni 接頭辞を付け、ディスク無しのときの
 *     最低限の手段として残す)
 *   write <名前> <本文>  ファイルを作って本文を書く
 *   nirm <名前>     ファイルを消す (組み込み。素の rm は
 *                   外部版の名前なので ni 接頭辞)
 *   chmod <+x|-x|8進> <名前>  ファイルのモードを変える
 *   nimkdir <名前>  ディレクトリを作る (組み込み。同上)
 *   nirmdir <名前>  空のディレクトリを消す (組み込み。同上)
 *   cd <名前>       ディレクトリを移る (省略時は /)
 *   pwd             現在のディレクトリを表示
 *   <名前> [引数..]  プログラムを実行 (終わると戻ってくる)。
 *     Unix の sh 風に run は省略できる。名前の解決は
 *     「組み込みコマンドが優先。次に実行ビットのある
 *     ファイルを cwd → /bin → /usr/bin → /mnt/sd の順に、
 *     名前そのまま → 名前.elf の順で探す」(/mnt/sd は
 *     8.3 名の大文字化で
 *     当たるので小文字で打ってもよい。旧い名前.elf の
 *     形も互換で受ける)。パスを含む指定はそのまま使う。
 *     実在するが実行ビットが無い名前は permission
 *     denied になる (chmod +x で実行可能にできる)
 *   <名前> [引数..] &   バックグラウンドで実行
 *   <名前> [引数..] > <ファイル>    標準出力をファイルへ
 *   <名前> [引数..] >> <ファイル>   標準出力をファイルへ追記
 *   <名前> [引数..] 2> <ファイル>   標準エラーをファイルへ
 *   <名前> [引数..] < <ファイル>    標準入力をファイルから
 *     リダイレクトはプログラム実行だけに付く (組み込み
 *     コマンドには付かない)。複数指定可
 *   <名前> [引数..] | <名前> [引数..]
 *     2 段のパイプライン (doc/pipe-design.md 段0)。
 *     各段はジョブとして起動し、終了ステータスは最後の
 *     段のもの。組み込みコマンドは段にしない。末尾の & で全体を
 *     バックグラウンドにする
 *   run <名前> [引数..]  上と同じ実行の旧い書き方 (互換用)。
 *     解決の仕方は裸の形式と同じ
 *   jobs            バックグラウンドジョブの一覧
 *   fg [番号]       ジョブを前面にして終わるまで待つ
 *   nikill [-INT|-TERM|-KILL] <pid|%ジョブ番号>
 *                   PID (または % 付きジョブ番号) へ
 *                   シグナルを送る (省略時は KILL。
 *                   組み込み。素の kill は外部版の名前なので
 *                   ni 接頭辞を付け、nils / nicat / niecho と
 *                   同じ流儀にした)
 *   Ctrl-C          前面プログラムへ SIGINT。プロンプト
 *                   入力中は行キャンセルになる
 *   set [-v|+v]     ジョブ終了表示の切り替え (起動時 -v も可)。
 *     既定では前面実行とパイプラインの正常終了は出さず、
 *     非0・フォルトだけ出す。-v では各プログラムの
 *     job: done <パス> status=<値> を出す。バックグラウンド
 *     ジョブの完了通知は既定でも出す
 *   niecho <本文>   本文をそのまま表示 (組み込み。外部版
 *                   echo と被るため ni 接頭辞)
 *   ps              カーネルタスクと PID の一覧
 *   dmesg           カーネルログを表示
 *   clear           画面を消す
 *   exit            シェルを終わってカーネルに帰る
 *
 * 行編集: ←→ でカーソル移動、↑↓ で履歴 (最大 8 件)、
 * バックスペースで削除ができる。
 */

#define SYS_PUTC 1
#define SYS_GETC 2
#define SYS_EXIT 3
#define SYS_OPEN 4
#define SYS_READ 5
#define SYS_CLOSE 6
#define SYS_READDIR 7
#define SYS_EXEC 8
#define SYS_CREATE 9
#define SYS_WRITE 10
#define SYS_TASKS 11
#define SYS_UNLINK 12
#define SYS_MKDIR 13
#define SYS_RMDIR 14
#define SYS_CHDIR 15
#define SYS_GETCWD 16
#define SYS_LSEEK 17
#define SYS_DUP2 18
#define SYS_FD_KIND 19
#define SYS_JOB_RUN 20
#define SYS_JOB_LIST 21
#define SYS_JOB_WAIT 22
#define SYS_JOB_KILL 23
#define SYS_SIG_DISPOSITION 28
#define SYS_SAVER_QUERY 52
#define SYS_CONSOLE_SET_OUT 54
#define SYS_CONSOLE_READ 55
#define SYS_KLOG_READ 30
#define SYS_CHMOD 60
#define SYS_FILE_MODE 61
#define SYS_PIPE 67
#define SYS_GETPID 83
#define SYS_KILL 84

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
static long getc_(void) { return syscall3(SYS_GETC, 0, 0, 0); }
static long getc_to_(long ms) { return syscall3(SYS_GETC, 0, ms, 0); }

static int job_notified_mask;  /* Done 通知済みのジョブ番号のビット */
static int verbose_jobs;       /* -v: 前面・パイプ各段の終了も出す */

static void puts_(const char *s)
{
    while (*s != '\0') {
        putc_(*s);
        s++;
    }
}

/* 0 以上の整数を10進で出す (終了ステータスの表示用) */
static void put_dec_(long v)
{
    char buf[20];
    int n = 0;

    if (v == 0) {
        putc_('0');
        return;
    }
    while (v > 0) {
        buf[n++] = (char)('0' + (v % 10));
        v /= 10;
    }
    while (n > 0) {
        putc_(buf[--n]);
    }
}

/* 符号つき 10 進を出す (-v の status=-2 用) */
static void put_sdec_(long v)
{
    if (v < 0) {
        putc_('-');
        put_dec_(-v);
    } else {
        put_dec_(v);
    }
}

/* -v のときだけ、前面実行やパイプライン各段の終了を
 * 1 行で出す。カーネル側の同じ記録は dmesg 専用で、
 * 普段の画面を埋めない */
static void report_job_done(const char *path, long status)
{
    if (!verbose_jobs) {
        return;
    }
    puts_("job: done ");
    puts_(path);
    puts_(" status=");
    put_sdec_(status);
    putc_('\n');
}

/* シグナル終了の表示。ステータスは -(100 + 番号)。
 * SIGINT は ^C のエコーで分かるので出さず、それ以外は
 * 理由を出す (doc/signal-design.md) */
static void report_signal(const char *who, long status)
{
    long sig = -status - 100;
    if (sig == 2) {
        return;
    }
    puts_(who);
    puts_(": terminated by signal ");
    put_dec_(sig);
    putc_('\n');
}

static int streq(const char *a, const char *b)
{
    while (*a != '\0' && *b != '\0') {
        if (*a != *b) {
            return 0;
        }
        a++;
        b++;
    }
    return *a == *b;
}

static int strlen_(const char *s)
{
    int n = 0;
    while (s[n] != '\0') {
        n++;
    }
    return n;
}

static void strcpy_(char *dst, const char *src)
{
    int i = 0;
    while (src[i] != '\0') {
        dst[i] = src[i];
        i++;
    }
    dst[i] = '\0';
}

/* --- 行編集つきの 1 行入力 ------------------------------------------
 * buf の中身を画面と一致させながら編集する。カーソル位置 pos、
 * 長さ len。矢印キーは ESC [ A/B/C/D の並びで届く。 */

#define HIST_MAX 8
#define LINE_MAX 128
static char history[HIST_MAX][LINE_MAX];
static int hist_count = 0;

static const char *PROMPT = "nish> ";

/* 画面上の行を消して、プロンプトと buf を描き直す */
static void redraw(const char *buf)
{
    putc_('\r');
    puts_(PROMPT);
    puts_(buf);
    puts_("\033[K");  /* 行末までの残りを消す */
}

/* セーバーの合図 (saver_query 52) が来ていたら saver
 * を起こして前面で待つ (doc/screensaver-design.md)。
 * 表示は saver の仕事で、シェルは起動係に徹する。
 * キーが押されると saver が終わり、ここへ戻る */
static void maybe_start_saver(const char *buf)
{
    long no;

    if (syscall3(SYS_SAVER_QUERY, 0, 0, 0) != 1) {
        return;
    }
    no = syscall3(SYS_JOB_RUN, (long)"/sbin/saver",
                  (long)"saver", 0);
    if (no > 0) {
        syscall3(SYS_JOB_WAIT, no, 0, 0);
        job_notified_mask &= ~(1 << (int)no);
    }
    redraw(buf);
}

/* UTF-8 の継続バイト (0x80〜0xBF) か。行編集で
 * マルチバイト文字を途中で切らないために使う */
static int is_utf8_cont(unsigned char c)
{
    return c >= 0x80 && c < 0xC0;
}

static void readline(char *buf)
{
    int len = 0;
    int pos = 0;
    int nav = -1;             /* 履歴をたどっている位置 (-1 = 新規) */
    char saved[LINE_MAX];     /* たどり始める前の入力 */

    buf[0] = '\0';
    saved[0] = '\0';
    for (;;) {
        long c;

        if (len == 0) {
            /* 空行の間は 1 秒で見回り、セーバーの合図を拾う */
            c = getc_to_(1000);
            if (c == -1) {
                maybe_start_saver(buf);
                continue;
            }
        } else {
            c = getc_();
        }

        if (c == -4 || c == 0x03) {
            /* Ctrl-C: 行キャンセル。カーネルが ^C と改行を
             * 出しているので、空行として戻ってプロンプトを
             * 出し直す。0x03 が文字で届いた場合 (raw の
             * 残りなど) はここで同じ見た目にする。
             * 履歴には入れない */
            if (c == 0x03) {
                puts_("^C\n");
            }
            buf[0] = '\0';
            return;
        }

        if (c == 0x1B) {      /* 矢印キーなどの ESC シーケンス */
            long c2 = getc_();
            long c3;
            if (c2 != '[') {
                continue;
            }
            c3 = getc_();
            if (c3 == 'D') {           /* ← */
                if (pos > 0) {
                    /* UTF-8 の 1 文字分戻る (継続バイトを
                     * 飛ばして先行バイトの頭へ)。
                     * カーソルの桁数は端末側の文字幅と
                     * ずれることがある (全角は 2 桁) が、
                     * 行の中身は壊れない */
                    pos--;
                    while (pos > 0 &&
                           is_utf8_cont((unsigned char)buf[pos]))
                        pos--;
                    puts_("\033[D");
                }
            } else if (c3 == 'C') {    /* → */
                if (pos < len) {
                    pos++;
                    while (pos < len &&
                           is_utf8_cont((unsigned char)buf[pos]))
                        pos++;
                    puts_("\033[C");
                }
            } else if (c3 == 'A' || c3 == 'B') {  /* ↑ / ↓: 履歴 */
                int target;
                if (c3 == 'A') {
                    if (hist_count == 0) {
                        continue;
                    }
                    if (nav == -1) {
                        strcpy_(saved, buf);
                        target = hist_count - 1;
                    } else if (nav > 0) {
                        target = nav - 1;
                    } else {
                        continue;
                    }
                } else {
                    if (nav == -1) {
                        continue;
                    }
                    target = nav + 1;
                }
                if (target >= hist_count) {
                    strcpy_(buf, saved);
                    nav = -1;
                } else {
                    strcpy_(buf, history[target]);
                    nav = target;
                }
                len = strlen_(buf);
                pos = len;
                redraw(buf);
            }
            continue;
        }

        if (c == '\r' || c == '\n') {
            putc_('\n');
            buf[len] = '\0';
            if (len > 0) {
                /* 履歴へ追加 (満杯なら古い順にずらす) */
                if (hist_count == HIST_MAX) {
                    int i;
                    for (i = 1; i < HIST_MAX; i++) {
                        strcpy_(history[i - 1], history[i]);
                    }
                    hist_count = HIST_MAX - 1;
                }
                strcpy_(history[hist_count], buf);
                hist_count++;
            }
            return;
        }

        if (c == 0x7F || c == 0x08) {  /* バックスペース */
            if (pos > 0) {
                int i;
                int start = pos - 1;
                /* UTF-8 の 1 文字分消す (継続バイトを
                 * 飛ばして先行バイトまで戻る)。1 バイト
                 * だけ消すと文字の途中で切れて壊れた
                 * バイト列が残る */
                while (start > 0 &&
                       is_utf8_cont((unsigned char)buf[start]))
                    start--;
                for (i = start; i < len - (pos - start); i++) {
                    buf[i] = buf[i + (pos - start)];
                }
                len -= pos - start;
                pos = start;
                buf[len] = '\0';
                putc_('\b');
                puts_(buf + pos);
                putc_(' ');
                puts_("\033[K");
                /* カーソルを pos の位置へ戻す */
                for (i = pos; i <= len; i++) {
                    putc_('\b');
                }
            }
            continue;
        }

        /* 印字可能 ASCII と UTF-8 のバイト列 (0x80 以上) を
         * 行へ入れる。マルチバイト文字はバイトごとに届き、
         * エコーもバイトごとで端末側が組み立てる */
        if (((c >= 0x20 && c < 0x7F) || c >= 0x80) &&
            len < LINE_MAX - 1) {
            int i;
            for (i = len; i > pos; i--) {
                buf[i] = buf[i - 1];
            }
            buf[pos] = (char)c;
            len++;
            pos++;
            buf[len] = '\0';
            putc_((char)c);
            if (pos < len) {  /* 途中への挿入: 後ろを描き直す */
                puts_(buf + pos);
                for (i = pos; i < len; i++) {
                    putc_('\b');
                }
            }
        }
    }
}

/* --- コマンド ------------------------------------------------------- */

/* nils [dir]: dir の中身を 1 行 1 件で出す。ディレクトリには
 * 末尾に '/'、実行ビットのあるファイルには末尾に '*' を
 * 付ける (readdir の戻り値 2 / 3)。dir を省略したら
 * cwd を見る */
static void cmd_nils(const char *arg)
{
    char name[32];
    long i;
    int shown = 0;
    for (i = 0;; i++) {
        long r = syscall3(SYS_READDIR, i, (long)name,
                          (*arg != '\0') ? (long)arg : 0);
        if (r == 0) {
            break;
        }
        if (r < 0) {
            if (!shown) {
                puts_("nils: no such directory\n");
            }
            break;
        }
        puts_("  ");
        puts_(name);
        if (r == 2) {
            putc_('/');
        } else if (r == 3) {
            putc_('*');  /* 実行ビットのあるファイル */
        }
        putc_('\n');
        shown = 1;
    }
}

static void cmd_nimkdir(const char *arg)
{
    if (syscall3(SYS_MKDIR, (long)arg, 0, 0) < 0) {
        puts_("nimkdir: cannot create\n");
        return;
    }
    puts_("created ");
    puts_(arg);
    putc_('\n');
}

static void cmd_nirmdir(const char *arg)
{
    if (syscall3(SYS_RMDIR, (long)arg, 0, 0) < 0) {
        puts_("nirmdir: cannot remove\n");
        return;
    }
    puts_("removed ");
    puts_(arg);
    putc_('\n');
}

static void cmd_cd(const char *arg)
{
    if (*arg == '\0') {
        arg = "/";
    }
    if (syscall3(SYS_CHDIR, (long)arg, 0, 0) < 0) {
        puts_("cd: no such directory\n");
    }
}

static void cmd_pwd(void)
{
    char buf[128];
    if (syscall3(SYS_GETCWD, (long)buf, sizeof(buf), 0) < 0) {
        puts_("pwd: unavailable\n");
        return;
    }
    puts_(buf);
    putc_('\n');
}

static void cmd_nicat(const char *name)
{
    char buf[64];
    long fd, n;

    fd = syscall3(SYS_OPEN, (long)name, 0, 0);
    if (fd < 0) {
        puts_("nicat: no such file\n");
        return;
    }
    while ((n = syscall3(SYS_READ, fd, (long)buf, sizeof(buf) - 1)) > 0) {
        long i;
        for (i = 0; i < n; i++) {
            putc_(buf[i]);
        }
    }
    syscall3(SYS_CLOSE, fd, 0, 0);
}

static void cmd_nirm(const char *name)
{
    if (syscall3(SYS_UNLINK, (long)name, 0, 0) < 0) {
        puts_("nirm: cannot remove\n");
        return;
    }
    puts_("removed ");
    puts_(name);
    putc_('\n');
}

static void cmd_write(char *arg)
{
    char *text = arg;
    long fd, len;

    while (*text != '\0' && *text != ' ') {
        text++;
    }
    if (*text != ' ') {
        puts_("usage: write <name> <text>\n");
        return;
    }
    *text = '\0';
    text++;
    len = strlen_(text);
    fd = syscall3(SYS_CREATE, (long)arg, 0, 0);
    if (fd < 0) {
        puts_("write: cannot create\n");
        return;
    }
    syscall3(SYS_WRITE, fd, (long)text, len);
    syscall3(SYS_CLOSE, fd, 0, 0);
    puts_("wrote ");
    puts_(arg);
    putc_('\n');
}

/* 10 進文字列を数に直す (fg の引数用) */
static int atoi_(const char *s)
{
    int v = 0;
    while (*s >= '0' && *s <= '9') {
        v = v * 10 + (*s - '0');
        s++;
    }
    return v;
}

/* --- ジョブ制御 (スケジューラ段3、doc/jobs-design.md) --------------
 * カーネル側の job_list (21) が作るテキストは 1 行 1 ジョブで
 *   job N: pid=P <名前> running / stopped / done status=S
 * の形。Nish はそれを表示 (jobs)・解釈 (fg の対象選びと
 * Done 通知) に使う。job_notified_mask の宣言はファイル
 * 先頭寄りにある (readline のセーバー起動係も使うため) */

/* job_list のテキストから、行 [s, e) が「終わったジョブ」の
 * 行かどうかを見る (状態欄の " done status=" を探す) */
static int job_line_done(const char *buf, long s, long e)
{
    const char *pat = " done status=";
    long plen = 13;
    long k, m;
    for (k = s; k + plen <= e; k++) {
        for (m = 0; m < plen; m++) {
            if (buf[k + m] != pat[m]) {
                break;
            }
        }
        if (m == plen) {
            return 1;
        }
    }
    return 0;
}

/* 行 [s, e) が指定の名前のジョブの行かどうか。
 * 常駐ジョブの起動は段4 から getty の仕事になったので、
 * Nish は番号を知らない。名前で見分ける */
static int job_line_named(const char *buf, long s, long e,
    const char *name)
{
    long k = s + 7;  /* "job N: " の次は pid=P、その次が名前 */
    long m = 0;

    while (k < e && buf[k] != ' ') {
        k++;
    }
    k++;  /* 空白の次が名前 */

    while (name[m] != '\0') {
        if (k + m >= e || buf[k + m] != name[m]) {
            return 0;
        }
        m++;
    }
    return k + m >= e || buf[k + m] == ' ';
}

/* 行 [s, e) が常駐の基盤ジョブ (/sbin/clock と
 * /sbin/vtcon。ジョブ名は起動時のパスそのまま)
 * の行かどうか。どちらも終わらないので、素の fg の対象
 * から外すのが目的。基盤が増えたらここに足す */
static int job_line_is_resident(const char *buf, long s, long e)
{
    return job_line_named(buf, s, e, "/sbin/clock") ||
        job_line_named(buf, s, e, "/sbin/vtcon");
}

/* fg の対象の既定: 一番大きい番号の、終わっていないジョブ。
 * 終わったものしか無ければ、その中で一番大きい番号
 * (fg で回収して結果を報告できる)。どちらも無ければ -1。
 * 常駐ジョブは終わらないので、素の fg の対象から外す
 * (選ぶと fg が永久に待つ)。番号を明示した fg は従来どおり */
static long job_pick_fg(void)
{
    char buf[256];
    long n = syscall3(SYS_JOB_LIST, (long)buf, sizeof(buf) - 1, 0);
    long i = 0;
    long pick = -1;
    long pick_done = -1;

    if (n <= 0) {
        return -1;
    }
    buf[n] = '\0';
    while (i < n) {
        long s = i;
        while (i < n && buf[i] != '\n') {
            i++;
        }
        if (i - s >= 6 && buf[s] == 'j' && buf[s + 4] >= '1' &&
            buf[s + 4] <= '9') {
            long no = buf[s + 4] - '0';
            if (job_line_is_resident(buf, s, i)) {
                /* 常駐の基盤ジョブは対象にしない */
            } else if (job_line_done(buf, s, i)) {
                if (no > pick_done) {
                    pick_done = no;
                }
            } else if (no > pick) {
                pick = no;
            }
        }
        i++;
    }
    return pick >= 0 ? pick : pick_done;
}

/* プロンプトを出す前の Done 通知 (Linux の縮小形)。
 * 終わったジョブがいれば 1 回だけ知らせ、その次の
 * プロンプトのときに回収する (fg すればその場で回収) */
static void job_notify(void)
{
    char buf[256];
    long n = syscall3(SYS_JOB_LIST, (long)buf, sizeof(buf) - 1, 0);
    long i = 0;
    int present = 0;

    if (n <= 0) {
        job_notified_mask = 0;
        return;
    }
    buf[n] = '\0';
    while (i < n) {
        long s = i, m;
        int no;
        while (i < n && buf[i] != '\n') {
            i++;
        }
        if (i - s >= 6 && buf[s] == 'j') {
            no = buf[s + 4] - '0';
            if (no >= 1 && no <= 15) {
                present |= (1 << no);
                if (job_line_done(buf, s, i)) {
                    if (job_notified_mask & (1 << no)) {
                        /* 通知済み: 静かに回収する */
                        syscall3(SYS_JOB_WAIT, no, 0, 0);
                        job_notified_mask &= ~(1 << no);
                        present &= ~(1 << no);
                    } else {
                        /* 行そのものが通知文になる */
                        for (m = s; m < i; m++) {
                            putc_(buf[m]);
                        }
                        putc_('\n');
                        job_notified_mask |= (1 << no);
                    }
                }
            }
        }
        i++;
    }
    job_notified_mask &= present;  /* 消えたジョブの分は落とす */
}

static void cmd_jobs(void)
{
    char buf[256];
    long n = syscall3(SYS_JOB_LIST, (long)buf, sizeof(buf), 0);
    long i;

    if (n <= 0) {
        puts_("no jobs\n");
        return;
    }
    for (i = 0; i < n; i++) {
        putc_(buf[i]);
    }
}

/* job_list から番号 no のジョブ名を out へ写す。
 * fg の -v 表示用で、見つからなければ空文字列にする */
static void job_name_of(long no, char *out, int out_max)
{
    char buf[256];
    long n = syscall3(SYS_JOB_LIST, (long)buf, sizeof(buf) - 1, 0);
    long i = 0;

    out[0] = '\0';
    if (n <= 0) {
        return;
    }
    buf[n] = '\0';
    while (i < n) {
        long s = i;
        while (i < n && buf[i] != '\n') {
            i++;
        }
        if (i - s >= 8 && buf[s] == 'j' &&
            buf[s + 4] - '0' == no) {
            long k = s + 7;  /* "job N: pid=P " の次が名前 */
            int m = 0;
            while (k < i && buf[k] != ' ') {
                k++;
            }
            k++;
            while (k < i && buf[k] != ' ' && m < out_max - 1) {
                out[m++] = buf[k++];
            }
            out[m] = '\0';
            return;
        }
        i++;
    }
}

/* fg [番号]: ジョブを前面にして終わるまで待つ。
 * 結果の出し方は run に倣う。既定では非0・フォルトだけ、
 * -v では正常終了も job: done の形で出す */
static void cmd_fg(char *arg)
{
    char name[LINE_MAX];
    long no;
    long r;

    if (*arg != '\0') {
        no = atoi_(arg);
    } else {
        no = job_pick_fg();
    }
    if (no <= 0) {
        puts_("fg: no job\n");
        return;
    }
    job_name_of(no, name, sizeof(name));
    r = syscall3(SYS_JOB_WAIT, no, 0, 0);
    job_notified_mask &= ~(1 << (int)no);  /* 回収したので通知不要 */
    if (r == -1) {
        puts_("fg: no such job\n");
    } else if (verbose_jobs && name[0] != '\0') {
        report_job_done(name, r);
    } else if (r == -2) {
        puts_("fg: program faulted\n");
    } else if (r <= -100) {
        report_signal("fg", r);
    } else if (r != 0) {
        puts_("fg: exit status ");
        put_dec_(r);
        putc_('\n');
    }
}

/* nikill [-INT|-TERM|-KILL] <pid|%ジョブ番号>:
 * シグナルを送る。素の数字は PID 指定で kill (84) を
 * 使う。% 付きはジョブ番号指定で job_kill (23) を
 * 使う互換形 (sh の kill %1 と同じ書き方)。
 * 省略時は SIGKILL で、ジョブ対象なら即座に強制終了
 * して回収する。常駐プログラムの停止・再起動
 * (nikill して run し直す) のための口でもある。
 * 素の kill は外部版 (OpenBSD 移植) の名前として
 * 空けてあるので、組み込みは nils / nicat / niecho と
 * 同じ ni 接頭辞にした */
static void cmd_nikill(char *arg)
{
    long no;
    long r;
    long sig = 9;  /* SIGKILL */
    int by_job = 0;

    if (arg[0] == '-') {
        char *sp = arg;
        while (*sp != '\0' && *sp != ' ') {
            sp++;
        }
        if (*sp == ' ') {
            *sp = '\0';
            sp++;
            while (*sp == ' ') {
                sp++;
            }
        }
        if (streq(arg, "-INT") || streq(arg, "-2")) {
            sig = 2;
        } else if (streq(arg, "-TERM") || streq(arg, "-15")) {
            sig = 15;
        } else if (streq(arg, "-KILL") || streq(arg, "-9")) {
            sig = 9;
        } else {
            puts_("usage: nikill [-INT|-TERM|-KILL] <pid|%job>\n");
            return;
        }
        arg = sp;
    }
    if (arg[0] == '%') {
        by_job = 1;
        arg++;
    }
    if (*arg == '\0') {
        puts_("usage: nikill [-INT|-TERM|-KILL] <pid|%job>\n");
        return;
    }
    no = atoi_(arg);
    if (no <= 0) {
        puts_("usage: nikill [-INT|-TERM|-KILL] <pid|%job>\n");
        return;
    }
    r = by_job ? syscall3(SYS_JOB_KILL, no, sig, 0)
               : syscall3(SYS_KILL, no, sig, 0);
    if (r == -1) {
        puts_(by_job ? "nikill: no such job\n"
                     : "nikill: no such pid\n");
    } else if (sig == 9) {
        if (by_job) {
            job_notified_mask &= ~(1 << (int)no);  /* 回収済み */
        }
        puts_(by_job ? "killed job " : "killed pid ");
        put_dec_(no);
        putc_('\n');
    } else {
        /* 終われば Done 通知で理由付きステータスが出る。
         * 無視・捕捉設定なら走り続ける */
        puts_("sent ");
        puts_(sig == 2 ? "SIGINT" : "SIGTERM");
        puts_(by_job ? " to job " : " to pid ");
        put_dec_(no);
        putc_('\n');
    }
}

/* set [-v|+v]: ジョブ終了表示の切り替え。引数なしは
 * 現在の状態を表示する。起動時の nish -v でも同じ状態に
 * なる。バックグラウンドジョブの完了通知は、この設定に
 * かかわらず出す */
static void cmd_set(char *arg)
{
    if (*arg == '\0') {
        puts_(verbose_jobs ? "verbose jobs on\n"
                           : "verbose jobs off\n");
    } else if (streq(arg, "-v")) {
        verbose_jobs = 1;
        puts_("verbose jobs on\n");
    } else if (streq(arg, "+v")) {
        verbose_jobs = 0;
        puts_("verbose jobs off\n");
    } else {
        puts_("usage: set [-v|+v]\n");
    }
}

/* --- リダイレクト (stderr 段2、doc/stderr-design.md) ---------
 * コマンド並びの中の > >> 2> 2>> < を解釈する。形は
 * Unix の素直なもの: prog > out / >out / 2> err /
 * < in / 複数指定可。演算子の前の数字 (0/1/2) が対象 fd で、
 * 省略時は > が 1、< が 0。同じ fd へ複数指定したら
 * 最後が勝つ (先に指定したファイルは作られない)。
 * 2>&1 の形はまだ無い。組み込みコマンド (nils や niecho 等)
 * へのリダイレクトは対象外で、プログラム実行だけに付く。
 * パイプは下記の cmd_pipeline が段ごとにこの解釈を使う。
 *
 * やり方は「元の fd 0/1/2 を空き番号へ退避 → ファイルを
 * 開いて dup2 で差し替え → exec / job_run (子は fd 0/1/2 を
 * 引き継ぐ、doc/syscalls.md 標準 fd の節) → 戻ったら
 * 退避から復元」。ジョブ起動の場合は起動直後に復元する
 * (ジョブ側は引き継いだコピーを持っている)。
 * > は create の切り捨て方式 (同名は空になる)、>> は
 * create の追記方式 (a1 = 1) で開いて lseek で末尾へ
 * 寄せてから渡す、< は open。ただし行き先が /dev 配下
 * (デバイスファイル、doc/dev-design.md 段1) のときは
 * create ではなく書き専用 open (a1 = 1) を使う
 * (>> も同じで lseek はしない。デバイスに切り捨てや
 * 末尾の意味が無いため)。開けない先があれば、
 * 差し替えを全部戻してからエラーを出して実行しない */

#define REDIR_READ 0    /* < : open して読む */
#define REDIR_TRUNC 1   /* > : create (切り捨て) */
#define REDIR_APPEND 2  /* >> : create 追記方式 + lseek 末尾 */

struct redir {
    char path[LINE_MAX];  /* set のときだけ有効 */
    int set;
    int mode;
};

/* 語をコマンド並び (cmd) の末尾へ空白区切りで足す */
static void cmd_add_word(char *cmd, int *cmdlen, const char *word,
    int wordlen)
{
    int i;
    if (*cmdlen > 0) {
        cmd[(*cmdlen)++] = ' ';
    }
    for (i = 0; i < wordlen; i++) {
        cmd[(*cmdlen)++] = word[i];
    }
    cmd[*cmdlen] = '\0';
}

/* コマンド並びを、リダイレクトを取り除いたコマンド並び
 * (cmd、プログラム名＋引数) と fd ごとの指定 (redirs) と
 * バックグラウンド指定 (bg) に分ける。arg は書き換える
 * (語の区切りを NUL にする)。構文エラーならメッセージを
 * 出して -1 */
static int parse_run(char *arg, char *cmd, struct redir redirs[3],
    int *bg, const char *who)
{
    int cmdlen = 0;
    int len = strlen_(arg);
    char *p = arg;

    *bg = 0;
    redirs[0].set = redirs[1].set = redirs[2].set = 0;
    cmd[0] = '\0';

    /* 末尾の空白を落としてから、末尾の & を見る (従来どおり) */
    while (len > 0 && arg[len - 1] == ' ') {
        arg[--len] = '\0';
    }
    if (len > 0 && arg[len - 1] == '&') {
        *bg = 1;
        arg[--len] = '\0';
    }

    for (;;) {
        char *tok;

        while (*p == ' ') {
            p++;
        }
        if (*p == '\0') {
            break;
        }
        tok = p;
        while (*p != '\0' && *p != ' ') {
            p++;
        }
        if (*p == ' ') {
            *p = '\0';
            p++;
        }

        /* 語の中の < > で区切りながら処理する
         * (prog>out や >out>err も拾える形) */
        while (*tok != '\0') {
            int k = 0;
            int fd, mode, oplen;
            char *rest, *name;
            int namelen;

            while (tok[k] != '\0' && tok[k] != '<' &&
                   tok[k] != '>') {
                k++;
            }
            if (tok[k] == '\0') {
                /* 演算子なし: ただの語 */
                cmd_add_word(cmd, &cmdlen, tok, k);
                break;
            }
            /* 演算子の前: 数字 1 文字 (0/1/2) なら対象 fd、
             * それ以外は語としてコマンド並びへ */
            if (k == 1 && tok[0] >= '0' && tok[0] <= '2') {
                fd = tok[0] - '0';
            } else {
                if (k > 0) {
                    cmd_add_word(cmd, &cmdlen, tok, k);
                }
                fd = (tok[k] == '<') ? 0 : 1;
            }
            if (tok[k] == '<') {
                if (tok[k + 1] == '<') {
                    puts_(who); puts_(": << is not supported\n");
                    return -1;
                }
                mode = REDIR_READ;
                oplen = 1;
            } else if (tok[k + 1] == '>') {
                mode = REDIR_APPEND;
                oplen = 2;
            } else {
                mode = REDIR_TRUNC;
                oplen = 1;
            }
            rest = tok + k + oplen;
            if (*rest == '&') {
                puts_(who); puts_(": >& is not supported yet\n");
                return -1;
            }
            if (*rest != '\0') {
                /* ファイル名は次の演算子か語の終わりまで。
                 * 名前は fd ごとのバッファへ写す (語の中の
                 * 演算子で終端できないため) */
                int i;
                name = rest;
                namelen = 0;
                while (name[namelen] != '\0' &&
                       name[namelen] != '<' &&
                       name[namelen] != '>') {
                    namelen++;
                }
                if (namelen == 0) {
                    puts_(who); puts_(": missing file name after ");
                    putc_(mode == REDIR_READ ? '<' : '>');
                    putc_('\n');
                    return -1;
                }
                for (i = 0; i < namelen; i++) {
                    redirs[fd].path[i] = name[i];
                }
                redirs[fd].path[namelen] = '\0';
                redirs[fd].set = 1;
                redirs[fd].mode = mode;
                tok = name + namelen;
                continue;  /* 演算子が残っていれば次周で拾う */
            }
            /* ファイル名は次の語 */
            while (*p == ' ') {
                p++;
            }
            if (*p == '\0') {
                puts_(who); puts_(": missing file name after ");
                putc_(mode == REDIR_READ ? '<' : '>');
                putc_('\n');
                return -1;
            }
            /* 次の語の、演算子までの部分がファイル名
             * (残りがあれば演算子として続けて解釈する) */
            name = p;
            while (*p != '\0' && *p != ' ') {
                p++;
            }
            if (*p == ' ') {
                *p = '\0';
                p++;
            }
            namelen = 0;
            while (name[namelen] != '\0' &&
                   name[namelen] != '<' &&
                   name[namelen] != '>') {
                namelen++;
            }
            if (namelen == 0) {
                puts_(who); puts_(": missing file name after ");
                putc_(mode == REDIR_READ ? '<' : '>');
                putc_('\n');
                return -1;
            }
            {
                int i;
                for (i = 0; i < namelen; i++) {
                    redirs[fd].path[i] = name[i];
                }
                redirs[fd].path[namelen] = '\0';
            }
            redirs[fd].set = 1;
            redirs[fd].mode = mode;
            tok = name + namelen;
            continue;
        }
    }
    return 0;
}

/* 退避先の fd 番号 (saved[fd]、-1 なら退避なし) を
 * 復元して閉じる。差し替えの失敗時の巻き戻しと、
 * 実行後の復元の両方で使う */
static void redir_restore(int saved[3])
{
    int fd;
    for (fd = 0; fd < 3; fd++) {
        if (saved[fd] >= 0) {
            syscall3(SYS_DUP2, saved[fd], fd, 0);
            syscall3(SYS_CLOSE, saved[fd], 0, 0);
            saved[fd] = -1;
        }
    }
}

/* リダイレクト先が /dev 配下かどうか。相対パスでも
 * 判定できるよう、cwd と合わせて要素ごとに . と .. を
 * 畳んでから先頭要素を見る (カーネルの resolve_path と
 * 同じ考え方の小さい版。判定だけが目的で、開くのは
 * 元のパス文字列のまま) */
static int redir_is_dev(const char *path)
{
    char combined[LINE_MAX * 2];
    const char *comp[32];
    int lens[32];
    int ncomp = 0;
    int i = 0, j;
    const char *p;

    if (path[0] != '/') {
        char cwd[128];
        if (syscall3(SYS_GETCWD, (long)cwd, sizeof(cwd), 0) < 0) {
            return 0;
        }
        for (j = 0; cwd[j] != '\0' && i < (int)sizeof(combined) - 2; j++) {
            combined[i++] = cwd[j];
        }
        combined[i++] = '/';
    }
    for (j = 0; path[j] != '\0' && i < (int)sizeof(combined) - 1; j++) {
        combined[i++] = path[j];
    }
    combined[i] = '\0';

    p = combined;
    while (*p != '\0') {
        const char *start;
        int len;
        while (*p == '/') {
            p++;
        }
        if (*p == '\0') {
            break;
        }
        start = p;
        while (*p != '\0' && *p != '/') {
            p++;
        }
        len = (int)(p - start);
        if (len == 1 && start[0] == '.') {
            continue;
        }
        if (len == 2 && start[0] == '.' && start[1] == '.') {
            if (ncomp > 0) {
                ncomp--;
            }
            continue;
        }
        if (ncomp >= 32) {
            return 0;
        }
        comp[ncomp] = start;
        lens[ncomp] = len;
        ncomp++;
    }
    return ncomp >= 1 && lens[0] == 3 && comp[0][0] == 'd' &&
           comp[0][1] == 'e' && comp[0][2] == 'v';
}

/* 指定された fd をファイルへ差し替える。元の行き先は
 * 空き番号 (7 から下へ探す。MAX_FD = 8) へ退避し、
 * saved に残す。開けない先があれば、差し替えを全部
 * 戻してからエラーを出し -1 を返す (実行しない) */
static int redir_apply(struct redir redirs[3], int saved[3],
    const char *who)
{
    int fd;

    saved[0] = saved[1] = saved[2] = -1;

    /* まず元の行き先を退避する。ファイルを開く前に
     * 退避しておくと、失敗時の巻き戻しでコンソールが
     * 必ず戻り、エラー表示がファイルへ吸われない */
    for (fd = 0; fd < 3; fd++) {
        int slot;
        if (!redirs[fd].set) {
            continue;
        }
        for (slot = 7; slot >= 3; slot--) {
            if (syscall3(SYS_FD_KIND, slot, 0, 0) < 0) {
                break;  /* 空き番号 */
            }
        }
        if (slot < 3 ||
            syscall3(SYS_DUP2, fd, slot, 0) != slot) {
            redir_restore(saved);
            puts_(who); puts_(": no free fd for redirection\n");
            return -1;
        }
        saved[fd] = slot;
    }

    for (fd = 0; fd < 3; fd++) {
        long f;
        if (!redirs[fd].set) {
            continue;
        }
        if (redirs[fd].mode == REDIR_READ) {
            f = syscall3(SYS_OPEN, (long)redirs[fd].path, 0, 0);
        } else if (redir_is_dev(redirs[fd].path)) {
            /* /dev 配下は書き専用 open (a1 = 1)。> も >>
             * も同じで、lseek で末尾へ寄せたりはしない */
            f = syscall3(SYS_OPEN, (long)redirs[fd].path, 1, 0);
        } else {
            /* > は切り捨て (a1 = 0)、>> は追記用 (a1 = 1) */
            f = syscall3(SYS_CREATE, (long)redirs[fd].path,
                         redirs[fd].mode == REDIR_APPEND ? 1 : 0,
                         0);
            if (f >= 0 && redirs[fd].mode == REDIR_APPEND) {
                /* 末尾へ寄せてから渡す */
                syscall3(SYS_LSEEK, f, 0, 2);
            }
        }
        if (f < 0) {
            redir_restore(saved);
            puts_(who); puts_(": cannot open ");
            puts_(redirs[fd].path);
            putc_('\n');
            return -1;
        }
        syscall3(SYS_DUP2, f, fd, 0);
        syscall3(SYS_CLOSE, f, 0, 0);
    }
    return 0;
}

/* --- コマンド名の解決 (sh 風の使い勝手) -----------------------
 * 組み込みでない名前は実行ファイルとして探す。順序は
 *   cwd → /bin (RAM FS の復旧用) → /usr/bin (ディスク側
 *   rootfs) → /mnt/sd
 * で、各場所で「名前そのまま → 名前.elf」の順に試す。
 * こうすると wc hello.txt のように run も .elf もなしで
 * 打てるし、cwd を移っても埋め込みプログラムや SD 上の
 * プログラムに届く。同名では /bin が勝つので、ディスク側が
 * 壊れていても復旧用コマンドが使える (rootfs 段1)。
 * /usr/bin の論理名は LFN で当たり、/mnt/sd は FAT の 8.3 名
 * 変換で大文字化されるので、小文字で打っても FOO.ELF に
 * 当たる。ディスクが無ければ /usr/bin の候補は file_mode の
 * -1 で自然に読み飛ばされる。
 * パスを含む指定 (/mnt/sd/FOO や ./foo) は場所の検索をせず、
 * そのまま → .elf 補完の順だけ試す (Unix の sh と同じく、
 * パスを書いたらその場所を指すという約束)。
 * /sbin (起動・常駐系) と /test (テスト用) は検索に
 * 入れない。裸で打つものではないので、パスで指定する
 * か cd してから打つ形にする (2026-12-15 の配置整理)。
 * 候補の判定は file_mode (61) で行い、実行ビットのある
 * ものだけをコマンドとする (doc/syscalls.md のモードの
 * 節)。実在するが実行ビットが無いものは候補から外して
 * 探し続け、最後まで実行できるものが無ければ
 * permission denied として区別する (bash と同じ流儀)。
 * 旧い run wc.elf の形は、.elf を外した名前も候補に
 * 入れることで互換を保つ (埋め込みプログラムの名前から
 * .elf を外したため) */

/* 候補の判定: 1 = 実行できる、0 = 無い、
 * -1 = あるが実行ビットが無い */
static int candidate_kind(const char *path)
{
    long mode = syscall3(SYS_FILE_MODE, (long)path, 0, 0);
    if (mode < 0) {
        return 0;
    }
    return (mode & 0111) != 0 ? 1 : -1;
}

/* 名前が .elf で終わっているか (大文字小文字は問わない。
 * 付いている名前へ二重に補完しないためと、旧名の互換で
 * 外した形も試すため) */
static int has_elf_suffix(const char *name)
{
    int n = strlen_(name);
    const char *e;
    if (n < 4) {
        return 0;
    }
    e = name + n - 4;
    return e[0] == '.' &&
        (e[1] == 'e' || e[1] == 'E') &&
        (e[2] == 'l' || e[2] == 'L') &&
        (e[3] == 'f' || e[3] == 'F');
}

/* prefix + name + suffix を out へ組み立てて判定する。
 * 収まらない候補は試さない (無い扱い) */
static int try_candidate(char *out, int out_max, const char *prefix,
    const char *name, const char *suffix)
{
    int len = strlen_(prefix) + strlen_(name) + strlen_(suffix);
    int i = 0;
    const char *p;
    if (len >= out_max) {
        return 0;
    }
    for (p = prefix; *p != '\0'; p++) {
        out[i++] = *p;
    }
    for (p = name; *p != '\0'; p++) {
        out[i++] = *p;
    }
    for (p = suffix; *p != '\0'; p++) {
        out[i++] = *p;
    }
    out[i] = '\0';
    return candidate_kind(out);
}

/* 1 つの場所 (prefix) で名前の候補を試す。実行できる
 * ものがあれば out に入れて 1。あるが実行できないもの
 * しか無ければ -1、無ければ 0 */
static int try_in_dir(char *out, int out_max, const char *prefix,
    const char *name)
{
    int r = try_candidate(out, out_max, prefix, name, "");
    int denied = (r < 0);
    if (r > 0) {
        return 1;
    }
    if (has_elf_suffix(name)) {
        /* 旧名 (wc.elf) の互換: .elf を外した形も試す */
        char bare[LINE_MAX];
        int n = strlen_(name) - 4;
        int i;
        for (i = 0; i < n; i++) {
            bare[i] = name[i];
        }
        bare[n] = '\0';
        r = try_candidate(out, out_max, prefix, bare, "");
    } else {
        /* SD 上の FOO.ELF 等への補完 */
        r = try_candidate(out, out_max, prefix, name, ".elf");
    }
    if (r > 0) {
        return 1;
    }
    return (denied || r < 0) ? -1 : 0;
}

/* コマンド名 name を実行ファイルのパスへ解決して out へ
 * 書く。実行できるものがあれば 1、実在するが実行ビット
 * が無いものしか無ければ -1、無ければ 0 */
static int resolve_command(const char *name, char *out, int out_max)
{
    static const char *const dirs[] = {
        "", "/bin/", "/usr/bin/", "/mnt/sd/"
    };
    int has_slash = 0;
    int denied = 0;
    int d;
    const char *p;

    for (p = name; *p != '\0'; p++) {
        if (*p == '/') {
            has_slash = 1;
        }
    }
    if (has_slash) {
        return try_in_dir(out, out_max, "", name);
    }
    for (d = 0; d < 4; d++) {
        int r = try_in_dir(out, out_max, dirs[d], name);
        if (r > 0) {
            return 1;
        }
        if (r < 0) {
            denied = 1;  /* 後ろの場所に実行できるものが
                          * あるかもしれないので探し続ける */
        }
    }
    return denied ? -1 : 0;
}

/* プログラム実行の本体。arg は「プログラム名＋渡したい
 * 引数」の並び全体に、リダイレクトと末尾の & が混ざり
 * 得る。parse_run でリダイレクトを取り除いた並びを作り、
 * 名前を resolve_command で実行ファイルのパスへ解決して
 * a0 に、並び全体を a1 に渡すと、子は argv として
 * 受け取る (入口の約束、doc/syscalls.md)。argv[0] は
 * 打ったとおりの名前のままになる (Unix の sh と同じで、
 * getprogname 系が見る名前も打った形になる)。末尾に &
 * が付いていたらバックグラウンド起動 (job_run)。
 * via_run は旧い run 形式で来たかどうか。エラーの出し方
 * を従来の "run: ..." のままにするための区別で、解決の
 * 仕方はどちらの形式でも同じ */
static void cmd_run(char *arg, int via_run)
{
    char cmd[LINE_MAX];
    char name[LINE_MAX];
    char path[LINE_MAX + 16];
    struct redir redirs[3];
    int saved[3];
    int bg;
    int i = 0;
    long r;
    const char *who;

    /* エラー表示の頭は、run 形式なら "run"、裸の形式なら
     * コマンド名そのもの (wc: command not found の形)。
     * 名前は parse 前に先頭の語から拾う */
    while (arg[i] != '\0' && arg[i] != ' ' && arg[i] != '<' &&
           arg[i] != '>' && i < LINE_MAX - 1) {
        name[i] = arg[i];
        i++;
    }
    name[i] = '\0';
    who = via_run ? "run" : name;

    if (parse_run(arg, cmd, redirs, &bg, who) != 0) {
        return;
    }
    if (cmd[0] == '\0') {
        puts_(who);
        puts_(": cannot start\n");
        return;
    }
    i = 0;
    while (cmd[i] != '\0' && cmd[i] != ' ') {
        name[i] = cmd[i];
        i++;
    }
    name[i] = '\0';
    who = via_run ? "run" : name;

    /* 解決できなければ実行しない。リダイレクト先の
     * ファイルも作らない (打鍵ミスで空ファイルが増える
     * より、こちらが素直だと思う)。実在するが実行ビット
     * が無い場合は permission denied と区別する */
    {
        int resolved = resolve_command(name, path, sizeof(path));
        if (resolved <= 0) {
            if (resolved < 0) {
                puts_(who);
                puts_(": permission denied\n");
            } else if (via_run) {
                puts_("run: cannot start\n");
            } else {
                puts_(name);
                puts_(": command not found\n");
            }
            return;
        }
    }

    if (redir_apply(redirs, saved, who) != 0) {
        return;  /* エラーは表示済み、実行しない */
    }
    if (bg) {
        r = syscall3(SYS_JOB_RUN, (long)path, (long)cmd, 0);
        redir_restore(saved);
        if (r < 0) {
            puts_(who);
            puts_(": cannot start\n");
            return;
        }
        puts_("job ");
        put_dec_(r);
        puts_(": ");
        puts_(path);
        puts_(" started\n");
        job_notified_mask &= ~(1 << (int)r);
        return;
    }

    r = syscall3(SYS_EXEC, (long)path, (long)cmd, 0);
    redir_restore(saved);
    if (r == -1) {
        puts_(who);
        puts_(": cannot start\n");
    } else if (verbose_jobs) {
        report_job_done(path, r);
    } else if (r == -2) {
        puts_(who);
        puts_(": program faulted\n");
    } else if (r <= -100) {
        report_signal(who, r);
    } else if (r != 0) {
        /* 子の終了ステータス (exit の引数) がそのまま戻る */
        puts_(who);
        puts_(": exit status ");
        put_dec_(r);
        putc_('\n');
    }
}

/* --- パイプライン (doc/pipe-design.md 段0) -----------------------
 * `a | b` の 2 段だけを扱う。各段をジョブとして起動し、
 * Nish が全段の終了を待つ。exec の親は凍結するので、両端を
 * exec の親子には置けないためである。組み立ては、全段の
 * 解決とジョブ枠の確認を先に済ませ、パイプを作って段を
 * 起動し、渡した端は Nish がその場で閉じる順序にする
 * (閉じ忘れると読み手が EOF を受け取れない)。
 * リダイレクトは段ごとに解釈し、明示リダイレクトが
 * パイプより勝つ (a >out | b では b が EOF を読む)。
 * 組み込みコマンドは段にしない。
 * 終了ステータスは最後の段のもの。途中の段がフォルト
 * した場合は、その旨を表示する */

struct pipe_stage {
    char text[LINE_MAX];       /* 段の文字列 (parse_run が書き換える) */
    char cmd[LINE_MAX];        /* リダイレクトを除いた並び */
    char name[LINE_MAX];       /* コマンド名 */
    char path[LINE_MAX + 16];  /* 解決した実行ファイル */
    struct redir redirs[3];
    int bg;
    long job;
};

/* 空きジョブ枠の数。JOB_MAX はカーネルの vm.h と同じ 4
 * (常駐 2 本で残り 2 本が通常の形) */
static int free_job_slots(void)
{
    char buf[256];
    long n = syscall3(SYS_JOB_LIST, (long)buf, sizeof(buf) - 1, 0);
    long i;
    int used = 0;
    if (n <= 0) {
        return 4;
    }
    for (i = 0; i < n; i++) {
        if (buf[i] == '\n') {
            used++;
        }
    }
    return 4 - used;
}

/* 標準 fd 1 本を空き番号へ退避する。退避先を返す (-1 = 失敗) */
static int save_std_fd(int fd)
{
    int slot;
    for (slot = 7; slot >= 3; slot--) {
        if (syscall3(SYS_FD_KIND, slot, 0, 0) < 0) {
            break;
        }
    }
    if (slot < 3 || syscall3(SYS_DUP2, fd, slot, 0) != slot) {
        return -1;
    }
    return slot;
}

static void restore_std_fd(int fd, int slot)
{
    if (slot >= 0) {
        syscall3(SYS_DUP2, slot, fd, 0);
        syscall3(SYS_CLOSE, slot, 0, 0);
    }
}

/* 段を 1 つ起動する。pipe_fd はこの段へ渡すパイプの端
 * (段1 は書き端、段2 は読み端)、target_fd は差し替える
 * 標準 fd (段1 は 1、段2 は 0)。明示リダイレクトが
 * target_fd にあればそちらが勝ち、パイプの端は Nish が
 * 閉じるだけになる。成功したらジョブ番号、失敗したら -1
 * (エラー表示済み)。pipe_fd はどちらの場合も Nish 側では
 * 閉じ済みになる */
static long launch_stage(struct pipe_stage *st, int pipe_fd,
                         int target_fd)
{
    int saved[3];
    int saved_target = -1;
    long r;

    if (!st->redirs[target_fd].set) {
        saved_target = save_std_fd(target_fd);
        if (saved_target < 0) {
            puts_(st->name);
            puts_(": no free fd for pipeline\n");
            syscall3(SYS_CLOSE, pipe_fd, 0, 0);
            return -1;
        }
        syscall3(SYS_DUP2, pipe_fd, target_fd, 0);
    }
    /* 渡した端 (またはリダイレクトに負けた端) は Nish 側で
     * 閉じる。fd の空きをリダイレクトの退避・一時 fd に
     * 回すためでもある (MAX_FD = 8) */
    syscall3(SYS_CLOSE, pipe_fd, 0, 0);
    if (redir_apply(st->redirs, saved, st->name) != 0) {
        restore_std_fd(target_fd, saved_target);
        return -1;
    }
    r = syscall3(SYS_JOB_RUN, (long)st->path, (long)st->cmd, 0);
    redir_restore(saved);
    restore_std_fd(target_fd, saved_target);
    if (r < 0) {
        puts_(st->name);
        puts_(": cannot start\n");
        return -1;
    }
    job_notified_mask &= ~(1 << (int)r);
    return r;
}

static void cmd_pipeline(char *line)
{
    struct pipe_stage stages[2];
    char *p = line;
    char *bar = 0;
    int bars = 0;
    int i;
    unsigned int pfds[2];

    /* 旧い run 形式の頭は落とす (run a | b も受ける) */
    while (*p == ' ') {
        p++;
    }
    if (p[0] == 'r' && p[1] == 'u' && p[2] == 'n' && p[3] == ' ') {
        p += 4;
        while (*p == ' ') {
            p++;
        }
    }
    for (i = 0; p[i] != '\0'; i++) {
        if (p[i] == '|') {
            if (p[i + 1] == '|') {
                puts_("pipeline: || is not supported\n");
                return;
            }
            bars++;
            bar = p + i;
        }
    }
    if (bars != 1) {
        puts_("pipeline: only 2 stages for now\n");
        return;
    }
    *bar = '\0';
    /* 段の文字列を写す (parse_run が書き換えるため) */
    for (i = 0; p[i] != '\0' && i < LINE_MAX - 1; i++) {
        stages[0].text[i] = p[i];
    }
    stages[0].text[i] = '\0';
    for (i = 0; bar[1 + i] != '\0' && i < LINE_MAX - 1; i++) {
        stages[1].text[i] = bar[1 + i];
    }
    stages[1].text[i] = '\0';

    for (i = 0; i < 2; i++) {
        struct pipe_stage *st = &stages[i];
        int j = 0;
        int resolved;
        if (parse_run(st->text, st->cmd, st->redirs, &st->bg,
                      "pipeline") != 0) {
            return;
        }
        if (st->cmd[0] == '\0') {
            puts_("pipeline: empty stage\n");
            return;
        }
        while (st->cmd[j] != '\0' && st->cmd[j] != ' ') {
            st->name[j] = st->cmd[j];
            j++;
        }
        st->name[j] = '\0';
        /* 組み込みは段にしない。外部コマンドとして解決
         * できない名前 (niecho 等) はここで弾く */
        resolved = resolve_command(st->name, st->path,
                                   sizeof(st->path));
        if (resolved <= 0) {
            puts_(st->name);
            puts_(resolved < 0 ? ": permission denied\n"
                               : ": command not found\n");
            return;
        }
        st->job = -1;
    }
    if (stages[0].bg) {
        puts_("pipeline: & is only allowed at the end\n");
        return;
    }
    if (free_job_slots() < 2) {
        puts_("pipeline: no free job slot\n");
        return;
    }
    if (syscall3(SYS_PIPE, (long)pfds, 0, 0) != 0) {
        puts_("pipeline: cannot create pipe\n");
        return;
    }
    stages[0].job = launch_stage(&stages[0], (int)pfds[1], 1);
    if (stages[0].job < 0) {
        syscall3(SYS_CLOSE, (int)pfds[0], 0, 0);
        return;
    }
    stages[1].job = launch_stage(&stages[1], (int)pfds[0], 0);
    if (stages[1].job < 0) {
        /* 起動済みの段を巻き戻す */
        syscall3(SYS_JOB_KILL, stages[0].job, 0, 0);
        job_notified_mask &= ~(1 << (int)stages[0].job);
        return;
    }
    if (stages[1].bg) {
        for (i = 0; i < 2; i++) {
            puts_("job ");
            put_dec_(stages[i].job);
            puts_(": ");
            puts_(stages[i].path);
            puts_(" started\n");
        }
        return;
    }
    /* 前面: 段の順に待つ。待っている間コンソールの持ち主は
     * その段になるので、先頭段がコンソールから読む形でも
     * 入力が届く。下流はジョブとして進み、パイプが満杯に
     * なれば上流が待ちに入って下流へ番が回る */
    {
        long status[2];
        for (i = 0; i < 2; i++) {
            status[i] = syscall3(SYS_JOB_WAIT, stages[i].job, 0, 0);
            job_notified_mask &= ~(1 << (int)stages[i].job);
        }
        if (verbose_jobs) {
            /* 確認したいときだけ、各段の終了を段の順に出す */
            report_job_done(stages[0].path, status[0]);
            report_job_done(stages[1].path, status[1]);
        } else if (status[0] == -2) {
            puts_(stages[0].name);
            puts_(": program faulted\n");
        } else if (status[0] <= -100) {
            report_signal(stages[0].name, status[0]);
        }
        if (!verbose_jobs && status[1] == -2) {
            puts_(stages[1].name);
            puts_(": program faulted\n");
        } else if (!verbose_jobs && status[1] <= -100) {
            report_signal(stages[1].name, status[1]);
        } else if (!verbose_jobs && status[1] != 0 &&
                   status[1] != -1) {
            puts_(stages[1].name);
            puts_(": exit status ");
            put_dec_(status[1]);
            putc_('\n');
        }
    }
}

/* chmod <+x|-x|8進> <名前>: ファイルのモードを変える
 * (chmod 60 / file_mode 61、doc/syscalls.md のモードの
 * 節)。コンパイラの出力に実行ビットを立てるのが主な
 * 用途。FAT 配下 (/mnt/sd・/etc・/usr) はモードが無いので失敗する */
static void cmd_chmod(char *arg)
{
    char *name = arg;
    long mode;
    int i;

    while (*name != '\0' && *name != ' ') {
        name++;
    }
    if (*name != ' ') {
        puts_("usage: chmod <+x|-x|mode> <name>\n");
        return;
    }
    *name = '\0';
    name++;
    while (*name == ' ') {
        name++;
    }
    if (*name == '\0') {
        puts_("usage: chmod <+x|-x|mode> <name>\n");
        return;
    }
    if (streq(arg, "+x") || streq(arg, "-x")) {
        mode = syscall3(SYS_FILE_MODE, (long)name, 0, 0);
        if (mode < 0) {
            puts_("chmod: no such file\n");
            return;
        }
        mode = arg[0] == '+' ? (mode | 0111) : (mode & ~0111);
    } else {
        /* 8 進のモード (755 等)。0〜7 以外が混ざれば誤り */
        mode = 0;
        for (i = 0; arg[i] != '\0'; i++) {
            if (arg[i] < '0' || arg[i] > '7') {
                puts_("usage: chmod <+x|-x|mode> <name>\n");
                return;
            }
            mode = mode * 8 + (arg[i] - '0');
        }
        if (i == 0 || mode > 0777) {
            puts_("usage: chmod <+x|-x|mode> <name>\n");
            return;
        }
    }
    if (syscall3(SYS_CHMOD, (long)name, mode, 0) < 0) {
        puts_("chmod: cannot change mode\n");
    }
}

/* dmesg: カーネルログを古い順に全部出す。klog_read (30) で
 * オフセットを進めながら読み切る (0 が返ったら最新まで
 * 読んだということ) */
static void cmd_dmesg(void)
{
    char buf[256];
    long off = 0;
    for (;;) {
        long n = syscall3(SYS_KLOG_READ, (long)buf, sizeof(buf), off);
        long i;
        if (n <= 0) {
            break;
        }
        for (i = 0; i < n; i++) {
            putc_(buf[i]);
        }
        off += n;
        if (n < (long)sizeof(buf)) {
            break;
        }
    }
}

/* 出力の行き先 (VT 週末版 W1)。引数なしなら現在の行き先を
 * 表示、lcd / serial / both で切り替える */
static void cmd_vt(char *arg)
{
    long mode;
    if (arg[0] == '\0') {
        mode = syscall3(SYS_CONSOLE_SET_OUT, -1, 0, 0);
    } else if (streq(arg, "lcd")) {
        mode = syscall3(SYS_CONSOLE_SET_OUT, 1, 0, 0);
    } else if (streq(arg, "serial")) {
        mode = syscall3(SYS_CONSOLE_SET_OUT, 0, 0, 0);
    } else if (streq(arg, "both")) {
        mode = syscall3(SYS_CONSOLE_SET_OUT, 2, 0, 0);
    } else {
        puts_("usage: vt [lcd|serial|both]\n");
        return;
    }
    if (mode < 0) {
        puts_("vt: unavailable\n");
    } else if (mode == 0) {
        puts_("vt: serial\n");
    } else if (mode == 1) {
        puts_("vt: lcd\n");
    } else {
        puts_("vt: both\n");
    }
}

static void cmd_ps(void)
{
    char buf[1024];
    long n = syscall3(SYS_TASKS, (long)buf, 0, 0);
    long i;
    if (n < 0) {
        puts_("ps: unavailable\n");
        return;
    }
    for (i = 0; i < n; i++) {
        putc_(buf[i]);
    }
    puts_("(task = kernel tasks, run = user programs)\n");
}

__attribute__((section(".text.start")))
void _start(int argc, char **argv)
{
    char line[LINE_MAX];
    int i;

    /* nish -v で起動したら、最初からジョブ終了表示を出す。
     * 普段の getty 起動は引数なしで、既定は出さない */
    for (i = 1; i < argc; i++) {
        if (streq(argv[i], "-v")) {
            verbose_jobs = 1;
        }
    }

    /* プロンプト入力中の Ctrl-C は行キャンセルとして
     * 捕捉する (SIGINT = 2、捕捉 = 2。doc/signal-design.md)。
     * exec の子とジョブでは捕捉設定が既定へ戻るので、
     * 前面プログラムへの Ctrl-C はそのまま終了になる */
    syscall3(SYS_SIG_DISPOSITION, 2, 2, 0);

    puts_("Nish, the KosabaOS shell. Type 'help'.\n");
    /* 同梱ツールの案内 (motd 的な1行)。IwaC 素材が
     * 入っている構成 (Web デモ / Docker 版) でだけ出す。
     * 静かな起動の方針どおり、常駐の開始行ではなく
     * シェルの挨拶の一部として出す */
    {
        long fd = syscall3(SYS_OPEN, (long)"/usr/bin/iwac", 0, 0);
        long td = syscall3(SYS_OPEN, (long)"/usr/bin/tako", 0, 0);
        if (fd >= 0) {
            syscall3(SYS_CLOSE, fd, 0, 0);
        }
        if (td >= 0) {
            syscall3(SYS_CLOSE, td, 0, 0);
        }
        if (fd >= 0 && td >= 0) {
            puts_("Bundled: iwac (C compiler), wc/cat/head/tail/ls/"
                  "echo/tee/tr/cut/uniq/true/false/od/kill/cp/mv/rm/mkdir/rmdir (OpenBSD ports), "
                  "fgrep/kod/ktime/time/gzip/gunzip/zcat/diff/patch/tar/dc/bc (own), tako + Microsoft BASIC (msbasic). "
                  "Licenses: /usr/share/licenses/\n");
        } else if (fd >= 0) {
            puts_("Bundled: iwac (C compiler), wc/cat/head/tail/ls/"
                  "echo/tee/tr/cut/uniq/true/false/od/kill/cp/mv/rm/mkdir/rmdir (OpenBSD ports), "
                  "fgrep/kod/ktime/time/gzip/gunzip/zcat/diff/patch/tar/dc/bc (own). "
                  "Licenses: /usr/share/licenses/\n");
        } else if (td >= 0) {
            puts_("Bundled: tako + Microsoft BASIC (msbasic). "
                  "Licenses: /usr/share/licenses/\n");
        }
    }
    /* スタートアップ (常駐プログラムの起動) は段4 から
     * 番人 getty の仕事。Nish はシェルに専念する
     * (doc/userland-design.md 決定 7) */
    for (;;) {
        char *arg;

        job_notify();  /* 終わったジョブの知らせ (段3) */
        puts_(PROMPT);
        readline(line);

        /* パイプラインは組み込み判定より先に拾う。
         * `|` を含む行は演算子として読む (クォートが無い
         * ため、`|` を含む引数は書けない) */
        {
            int i;
            int has_bar = 0;
            for (i = 0; line[i] != '\0'; i++) {
                if (line[i] == '|') {
                    has_bar = 1;
                }
            }
            if (has_bar) {
                cmd_pipeline(line);
                continue;
            }
        }

        /* コマンドと引数を最初の空白で分ける */
        arg = line;
        while (*arg != '\0' && *arg != ' ') {
            arg++;
        }
        if (*arg == ' ') {
            *arg = '\0';
            arg++;
            while (*arg == ' ') {
                arg++;
            }
        }

        if (line[0] == '\0') {
            continue;
        } else if (streq(line, "help")) {
            puts_("help            this list\n");
            puts_("nils [dir]      list files (builtin; no disk needed)\n");
            puts_("nicat <name>    show a file (builtin; no disk needed)\n");
            puts_("write <n> <t>   create a file with text\n");
            puts_("nirm <name>     remove a file (builtin; no disk needed)\n");
            puts_("chmod <+x|-x|mode> <name>  change file mode\n");
            puts_("nimkdir <name>  make a directory (builtin; no disk needed)\n");
            puts_("nirmdir <name>  remove an empty directory (builtin; no disk needed)\n");
            puts_("cd <name>       change directory (default: /)\n");
            puts_("pwd             print working directory\n");
            puts_("<name> [..]     run a program (needs execute bit)\n");
            puts_("                searched in cwd, /bin, /usr/bin, /mnt/sd in this order\n");
            puts_("<name> [..] &   run in background\n");
            puts_("<name> [..] > <file>   stdout to a file (>> appends)\n");
            puts_("<name> [..] 2> <file>  stderr to a file\n");
            puts_("<name> [..] < <file>   stdin from a file\n");
            puts_("<a> | <b>       pipeline (2 stages, programs only)\n");
            puts_("run <name> [..] same as above (old form)\n");
            puts_("  (redirection is for programs, not builtins)\n");
            puts_("jobs            list background jobs\n");
            puts_("fg [n]          wait for a background job in front\n");
            puts_("nikill [-INT|-TERM|-KILL] <pid|%job>  signal by pid (default KILL)\n");
            puts_("set [-v|+v]     show job completion (default: off)\n");
            puts_("niecho <text>   print text (builtin; no disk needed)\n");
            puts_("vt [lcd|serial|both]  output destination\n");
            puts_("ps              kernel tasks and pids\n");
            puts_("dmesg           show the kernel log\n");
            puts_("clear           clear the screen\n");
            puts_("exit            leave Nish (to the kernel console)\n");
        } else if (streq(line, "nils")) {
            cmd_nils(arg);
        } else if (streq(line, "nimkdir")) {
            cmd_nimkdir(arg);
        } else if (streq(line, "nirmdir")) {
            cmd_nirmdir(arg);
        } else if (streq(line, "cd")) {
            cmd_cd(arg);
        } else if (streq(line, "pwd")) {
            cmd_pwd();
        } else if (streq(line, "nicat")) {
            cmd_nicat(arg);
        } else if (streq(line, "write")) {
            cmd_write(arg);
        } else if (streq(line, "nirm")) {
            cmd_nirm(arg);
        } else if (streq(line, "chmod")) {
            cmd_chmod(arg);
        } else if (streq(line, "run")) {
            cmd_run(arg, 1);
        } else if (streq(line, "jobs")) {
            cmd_jobs();
        } else if (streq(line, "fg")) {
            cmd_fg(arg);
        } else if (streq(line, "nikill")) {
            cmd_nikill(arg);
        } else if (streq(line, "set")) {
            cmd_set(arg);
        } else if (streq(line, "niecho")) {
            puts_(arg);
            putc_('\n');
        } else if (streq(line, "vt")) {
            cmd_vt(arg);
        } else if (streq(line, "ps")) {
            cmd_ps();
        } else if (streq(line, "dmesg")) {
            cmd_dmesg();
        } else if (streq(line, "clear")) {
            puts_("\033[2J\033[H");
        } else if (streq(line, "exit")) {
            syscall3(SYS_EXIT, 0, 0, 0);
        } else {
            /* 組み込みでなければプログラムとして実行する
             * (sh 風)。line と arg に割ってしまったので、
             * 並び全体へ戻してから cmd_run へ渡す */
            char full[LINE_MAX];
            int n = 0;
            const char *p;
            for (p = line; *p != '\0' && n < LINE_MAX - 1; p++) {
                full[n++] = *p;
            }
            if (*arg != '\0' && n < LINE_MAX - 1) {
                full[n++] = ' ';
                for (p = arg; *p != '\0' && n < LINE_MAX - 1; p++) {
                    full[n++] = *p;
                }
            }
            full[n] = '\0';
            cmd_run(full, 0);
        }
    }
}

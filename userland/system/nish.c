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
 *   nichmod <+x|-x|8進> <名前>  ファイルのモードを変える
 *                   (組み込み。同上。素の chmod は外部版)
 *   nimkdir <名前>  ディレクトリを作る (組み込み。同上)
 *   nirmdir <名前>  空のディレクトリを消す (組み込み。同上)
 *   cd [名前]       ディレクトリを移る (省略時は $HOME、
 *                   未設定なら /。PWD / OLDPWD を更新する)
 *   NAME=value      シェル変数を設定する
 *   export [NAME[=value] ...]
 *                   変数を子へ渡す形にする (引数なしは一覧)
 *   unset NAME ...  変数を消す
 *   $NAME / ${NAME} 変数展開 (未定義は空。展開結果は
 *                   再分割しない。引用符はまだ無い)
 *   NAME=value <名前> [引数..]
 *                   そのコマンドの環境だけを上書きする
 *                   (パイプラインでは段ごと)
 *   nipwd           現在のディレクトリを表示 (組み込み。同上)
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
 *
 * 環境変数段1 (doc/env-design.md): シェル変数と export
 * 済み環境を分けて持ち、前面は exec_argv (26)、背景と
 * パイプライン各段は job_run_argv (27) で export 済み
 * 環境を明示的に渡す。PATH による検索と locale 接続は
 * 段2で、検索順は現行固定のまま (初期環境の PATH と一致)。
 */

#define SYS_PUTC 1
#define SYS_GETC 2
#define SYS_EXIT 3
#define SYS_OPEN 4
#define SYS_READ 5
#define SYS_CLOSE 6
#define SYS_READDIR 7
#define SYS_EXEC 8
#define SYS_EXEC_ARGV 26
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
#define SYS_JOB_RUN_ARGV 27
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

/* --- シェル変数と export 済み環境 (段1、doc/env-design.md) ---
 * Nish はシェル変数と export 済み環境を分けて持つ。各変数は
 * 名前、値、export 済みかどうか、値を持つかどうかを持つ。
 * export 済みで値のあるものだけが子の環境に入る。
 * 代入だけの行はシェル変数を設定し、既に export 済みの
 * 変数への代入は export 状態を保つ。コマンド前置きの代入は
 * その回の子の環境だけを上書きし、Nish 自身は変えない。
 * 起動時の envp (getty の初期環境) は export 済みとして
 * 取り込む。表の上限は変数 64 個、名前 63 バイト、値 511
 * バイトで、取り込めない初期環境の要素は落とす (getty の
 * 初期値は全部収まる)。子の環境の上限 (要素 64、合計 4096
 * バイト、1 要素 1024 バイト) を超える場合は起動前に
 * エラーにして、半分だけ渡さない */
#define VAR_MAX 64
#define VAR_NAME_MAX 64   /* NUL 込み */
#define VAR_VALUE_MAX 512 /* NUL 込み */

struct shell_var {
    char name[VAR_NAME_MAX];
    char value[VAR_VALUE_MAX];
    int used;
    int exported;
    int has_value;  /* export NAME だけの状態では 0 */
};

static struct shell_var vars[VAR_MAX];

static int name_start_(char c)
{
    return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
           c == '_';
}

static int name_char_(char c)
{
    return name_start_(c) || (c >= '0' && c <= '9');
}

/* 名前 (長さ nlen) が [A-Za-z_][A-Za-z0-9_]* か */
static int name_valid_n(const char *name, int nlen)
{
    int i;
    if (nlen <= 0 || nlen >= VAR_NAME_MAX ||
        !name_start_(name[0])) {
        return 0;
    }
    for (i = 1; i < nlen; i++) {
        if (!name_char_(name[i])) {
            return 0;
        }
    }
    return 1;
}

static struct shell_var *var_find_n(const char *name, int nlen)
{
    int i;
    for (i = 0; i < VAR_MAX; i++) {
        if (!vars[i].used) {
            continue;
        }
        if (strlen_(vars[i].name) == nlen) {
            int j;
            for (j = 0; j < nlen; j++) {
                if (vars[i].name[j] != name[j]) {
                    break;
                }
            }
            if (j == nlen) {
                return &vars[i];
            }
        }
    }
    return 0;
}

static struct shell_var *var_find(const char *name)
{
    return var_find_n(name, strlen_(name));
}

/* 値のある変数の値を返す。無ければ 0 */
static const char *var_get(const char *name)
{
    struct shell_var *v = var_find(name);
    if (v == 0 || !v->has_value) {
        return 0;
    }
    return v->value;
}

/* 変数を設定する。export 状態は保つ (新規は未 export)。
 * 名前・値が上限を超えるか表が満杯なら -1 */
static int var_set_n(const char *name, int nlen, const char *value)
{
    struct shell_var *v;
    int i;

    if (!name_valid_n(name, nlen) ||
        strlen_(value) >= VAR_VALUE_MAX) {
        return -1;
    }
    v = var_find_n(name, nlen);
    if (v == 0) {
        for (i = 0; i < VAR_MAX; i++) {
            if (!vars[i].used) {
                v = &vars[i];
                break;
            }
        }
        if (v == 0) {
            return -1;
        }
        for (i = 0; i < nlen; i++) {
            v->name[i] = name[i];
        }
        v->name[nlen] = '\0';
        v->used = 1;
        v->exported = 0;
    }
    strcpy_(v->value, value);
    v->has_value = 1;
    return 0;
}

static int var_set(const char *name, const char *value)
{
    return var_set_n(name, strlen_(name), value);
}

static void var_mark_exported(const char *name)
{
    struct shell_var *v = var_find(name);
    if (v != 0) {
        v->exported = 1;
    }
}

static void var_unset(const char *name)
{
    struct shell_var *v = var_find(name);
    if (v != 0) {
        v->used = 0;
        v->exported = 0;
        v->has_value = 0;
        v->name[0] = '\0';
        v->value[0] = '\0';
    }
}

/* 文字列 (長さ len) が NAME=value の形なら名前の長さを
 * 返し、値の先頭が *value_out に返る。でなければ -1。
 * 展開前の生の語に対して使う (代入の判定は展開より先) */
static int assignment_parse_n(const char *s, int len,
                              const char **value_out)
{
    int i;
    if (len <= 0 || !name_start_(s[0])) {
        return -1;
    }
    for (i = 1; i < len && name_char_(s[i]); i++) {
    }
    if (i >= len || s[i] != '=' || i >= VAR_NAME_MAX) {
        return -1;
    }
    if (value_out != 0) {
        *value_out = s + i + 1;
    }
    return i;
}

/* 起動時の envp を export 済み変数として取り込む。
 * envp = NULL (古いカーネル) は空の環境として扱う */
static void import_env(char **envp)
{
    int i;
    if (envp == 0) {
        return;
    }
    for (i = 0; envp[i] != 0; i++) {
        const char *value;
        int nlen = assignment_parse_n(envp[i], strlen_(envp[i]),
                                      &value);
        if (nlen < 0) {
            continue;  /* 形の違う要素は落とす */
        }
        if (var_set_n(envp[i], nlen, value) == 0) {
            var_find_n(envp[i], nlen)->exported = 1;
        }
    }
}

/* 展開: $NAME と ${NAME} を変数の値に置き換える。未定義と
 * 値の無い変数は空文字列になる。特殊変数 ($?、$$、位置
 * パラメータ) は扱わず、$ の後ろが名前の始まりでも { でも
 * なければ $ をそのまま残す。${...} の形が不正なら -2、
 * 結果が dst に収まらなければ -1。展開結果は再分割しない
 * ので、空白を含む値も 1 要素のまま渡る (exec_argv /
 * job_run_argv で配列のまま渡すため) */
static int expand_into(const char *raw, int rawlen, char *dst,
                       int dstmax, int *outlen)
{
    int i = 0;
    int n = 0;

    while (i < rawlen) {
        const char *value;
        int vlen, j;

        if (raw[i] != '$' || i + 1 >= rawlen ||
            (raw[i + 1] != '{' && !name_start_(raw[i + 1]))) {
            if (n >= dstmax - 1) {
                return -1;
            }
            dst[n++] = raw[i++];
            continue;
        }
        if (raw[i + 1] == '{') {
            int start = i + 2;
            int k = start;
            struct shell_var *v;
            while (k < rawlen && raw[k] != '}') {
                k++;
            }
            if (k >= rawlen ||
                !name_valid_n(raw + start, k - start)) {
                return -2;
            }
            v = var_find_n(raw + start, k - start);
            value = (v != 0 && v->has_value) ? v->value : "";
            i = k + 1;
        } else {
            int start = i + 1;
            int k = start;
            struct shell_var *v;
            while (k < rawlen && name_char_(raw[k])) {
                k++;
            }
            v = var_find_n(raw + start, k - start);
            value = (v != 0 && v->has_value) ? v->value : "";
            i = k;
        }
        vlen = strlen_(value);
        if (n + vlen >= dstmax) {
            return -1;
        }
        for (j = 0; j < vlen; j++) {
            dst[n++] = value[j];
        }
    }
    dst[n] = '\0';
    if (outlen != 0) {
        *outlen = n;
    }
    return 0;
}

static int expand_string(const char *raw, char *dst, int dstmax)
{
    return expand_into(raw, strlen_(raw), dst, dstmax, 0);
}

/* 子へ渡す環境を組み立てる: export 済みで値のある変数に、
 * コマンド前置きの代入 (prefix、NAME=value 文字列の並び) を
 * その回だけ上書き・追加する。結果は静的領域の
 * NULL 終端配列で、*envp_out に返る。カーネルの上限
 * (要素 64、合計 4096 バイト NUL 込み、1 要素 1024 バイト
 * NUL 込み) を超えたら -1 (起動前に弾く) */
static char env_storage[4096];
static char *env_ptrs[65];

static int build_env(const char *const *prefix, int nprefix,
                     char ***envp_out)
{
    struct {
        const char *name;
        int nlen;
        const char *value;
    } pairs[VAR_MAX + 16];
    int npairs = 0;
    int i, total = 0;

    for (i = 0; i < VAR_MAX; i++) {
        if (vars[i].used && vars[i].exported &&
            vars[i].has_value) {
            pairs[npairs].name = vars[i].name;
            pairs[npairs].nlen = strlen_(vars[i].name);
            pairs[npairs].value = vars[i].value;
            npairs++;
        }
    }
    for (i = 0; i < nprefix; i++) {
        const char *value;
        int nlen = assignment_parse_n(prefix[i],
                                      strlen_(prefix[i]), &value);
        int j;
        if (nlen < 0) {
            return -1;
        }
        for (j = 0; j < npairs; j++) {
            int k;
            if (pairs[j].nlen != nlen) {
                continue;
            }
            for (k = 0; k < nlen; k++) {
                if (pairs[j].name[k] != prefix[i][k]) {
                    break;
                }
            }
            if (k == nlen) {
                break;
            }
        }
        if (j < npairs) {
            pairs[j].value = value;  /* その回だけ上書き */
        } else {
            if (npairs >= VAR_MAX + 16) {
                return -1;
            }
            pairs[npairs].name = prefix[i];
            pairs[npairs].nlen = nlen;
            pairs[npairs].value = value;
            npairs++;
        }
    }
    if (npairs > 64) {
        return -1;
    }
    for (i = 0; i < npairs; i++) {
        int vlen = strlen_(pairs[i].value);
        int elen = pairs[i].nlen + 1 + vlen + 1;  /* = と NUL */
        int j;
        if (elen > 1024 || total + elen > 4096) {
            return -1;
        }
        env_ptrs[i] = env_storage + total;
        for (j = 0; j < pairs[i].nlen; j++) {
            env_storage[total++] = pairs[i].name[j];
        }
        env_storage[total++] = '=';
        for (j = 0; j < vlen; j++) {
            env_storage[total++] = pairs[i].value[j];
        }
        env_storage[total++] = '\0';
    }
    env_ptrs[npairs] = 0;
    *envp_out = env_ptrs;
    return 0;
}

/* --- 行編集つきの 1 行入力 ------------------------------------------
 * buf の中身を画面と一致させながら編集する。カーソル位置 pos、
 * 長さ len。矢印キーは ESC [ A/B/C/D の並びで届く。 */

#define HIST_MAX 8
/* 1 行の上限。環境変数段1で 128 から 256 へ上げた。
 * 代入や export の行 (PATH のような長い値) が 128 では
 * 窮屈なためで、履歴 8 件と各行バッファが倍になっても
 * 数 KiB の範囲に収まる。展開後の語は行より大きい
 * 作業領域 (parsed_cmd の storage) で受ける */
#define LINE_MAX 256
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
    static const char *const saver_argv[] = {"saver", 0};
    char **envp;
    long no;

    if (syscall3(SYS_SAVER_QUERY, 0, 0, 0) != 1) {
        return;
    }
    /* セーバーは Nish の子なので、起動時点の export 済み
     * 環境を明示的に渡す (組み立てに失敗したら従来の
     * a2 = NULL 引き継ぎに落とす) */
    if (build_env(0, 0, &envp) == 0) {
        no = syscall3(SYS_JOB_RUN_ARGV, (long)"/sbin/saver",
                      (long)saver_argv, (long)envp);
    } else {
        no = syscall3(SYS_JOB_RUN, (long)"/sbin/saver",
                      (long)"saver", 0);
    }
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

/* cd [dir]: 省略時は HOME を見る (未設定・空なら /)。
 * 成功したら PWD を新しい cwd に、OLDPWD を移る前の cwd に
 * 更新し、どちらも export 済みにする (子の環境にも届く)。
 * cd - の形はまだ無い */
static void cmd_cd(const char *arg)
{
    char target[VAR_VALUE_MAX];
    char old_cwd[128];
    char new_cwd[128];

    if (*arg == '\0') {
        const char *home = var_get("HOME");
        arg = (home != 0 && *home != '\0') ? home : "/";
    }
    /* arg が変数表の中 (HOME) を指す場合に備えて写す */
    if (strlen_(arg) >= (int)sizeof(target)) {
        puts_("cd: no such directory\n");
        return;
    }
    strcpy_(target, arg);
    if (syscall3(SYS_GETCWD, (long)old_cwd, sizeof(old_cwd),
                 0) < 0) {
        old_cwd[0] = '\0';
    }
    if (syscall3(SYS_CHDIR, (long)target, 0, 0) < 0) {
        puts_("cd: no such directory\n");
        return;
    }
    if (syscall3(SYS_GETCWD, (long)new_cwd, sizeof(new_cwd),
                 0) >= 0) {
        if (old_cwd[0] != '\0') {
            var_set("OLDPWD", old_cwd);
            var_mark_exported("OLDPWD");
        }
        var_set("PWD", new_cwd);
        var_mark_exported("PWD");
    }
}

/* export の 1 引数: NAME=value は設定して export、NAME は
 * export 状態にする (無ければ値なしで作り、後からの代入が
 * 子へ届く形にする。値なしの間は子の環境に入らない) */
static void export_one(const char *token)
{
    const char *value;
    int nlen = assignment_parse_n(token, strlen_(token), &value);

    if (nlen >= 0) {
        if (var_set_n(token, nlen, value) != 0) {
            puts_("export: cannot set ");
            puts_(token);
            putc_('\n');
            return;
        }
        var_find_n(token, nlen)->exported = 1;
        return;
    }
    if (!name_valid_n(token, strlen_(token))) {
        puts_("export: invalid name: ");
        puts_(token);
        putc_('\n');
        return;
    }
    if (var_find(token) == 0) {
        int i;
        for (i = 0; i < VAR_MAX; i++) {
            if (!vars[i].used) {
                strcpy_(vars[i].name, token);
                vars[i].value[0] = '\0';
                vars[i].used = 1;
                vars[i].has_value = 0;
                break;
            }
        }
        if (i >= VAR_MAX) {
            puts_("export: too many variables\n");
            return;
        }
    }
    var_mark_exported(token);
}

static void export_list(void)
{
    int i;
    for (i = 0; i < VAR_MAX; i++) {
        if (vars[i].used && vars[i].exported) {
            puts_(vars[i].name);
            if (vars[i].has_value) {
                putc_('=');
                puts_(vars[i].value);
            }
            putc_('\n');
        }
    }
}

/* export [NAME[=value] ...]: 引数なし (と -p) は export
 * 済み一覧を NAME=value の形で出す。変数一覧は set では
 * なくこちらと外部 env に任せる (set はジョブ表示の
 * 切り替えのまま) */
static void cmd_export_tokens(int argc, char **argv)
{
    int i;
    if (argc <= 1 ||
        (argc == 2 && streq(argv[1], "-p"))) {
        export_list();
        return;
    }
    for (i = 1; i < argc; i++) {
        export_one(argv[i]);
    }
}

static void unset_one(const char *token)
{
    if (!name_valid_n(token, strlen_(token))) {
        puts_("unset: invalid name: ");
        puts_(token);
        putc_('\n');
        return;
    }
    var_unset(token);  /* 無い名前は黙って通す */
}

static void cmd_unset_tokens(int argc, char **argv)
{
    int i;
    if (argc <= 1) {
        puts_("usage: unset NAME...\n");
        return;
    }
    for (i = 1; i < argc; i++) {
        unset_one(argv[i]);
    }
}

/* 組み込みの文字列引数から export / unset を受ける形。
 * 語ごとに展開してから処理するので、空白を含む値も
 * 1 語のまま扱える */
static void cmd_export_argstr(char *arg)
{
    char token[1024];
    int any = 0;
    char *p = arg;

    for (;;) {
        char *start;
        int len, r;
        while (*p == ' ') {
            p++;
        }
        if (*p == '\0') {
            break;
        }
        start = p;
        while (*p != '\0' && *p != ' ') {
            p++;
        }
        len = (int)(p - start);
        r = expand_into(start, len, token, sizeof(token), 0);
        if (r != 0) {
            puts_(r == -2 ? "export: bad substitution\n"
                          : "export: expansion too long\n");
            return;
        }
        if (!any && streq(token, "-p") && *p == '\0') {
            export_list();
            return;
        }
        any = 1;
        export_one(token);
    }
    if (!any) {
        export_list();
    }
}

static void cmd_unset_argstr(char *arg)
{
    char token[1024];
    int any = 0;
    char *p = arg;

    for (;;) {
        char *start;
        int len, r;
        while (*p == ' ') {
            p++;
        }
        if (*p == '\0') {
            break;
        }
        start = p;
        while (*p != '\0' && *p != ' ') {
            p++;
        }
        len = (int)(p - start);
        r = expand_into(start, len, token, sizeof(token), 0);
        if (r != 0) {
            puts_(r == -2 ? "unset: bad substitution\n"
                          : "unset: expansion too long\n");
            return;
        }
        any = 1;
        unset_one(token);
    }
    if (!any) {
        puts_("usage: unset NAME...\n");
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
    char path[512];  /* set のときだけ有効。展開後の名前も収まる大きさ */
    int set;
    int mode;
};

/* 解析済みコマンド 1 つ分。展開後の語 (前置き代入と argv)
 * は storage に詰め、argv / prefix はその中を指す。
 * 大きいので静的確保にし、前面・背景用とパイプライン
 * 2 段用に 2 つ持つ (シェルは 1 本道なので使い回せる) */
#define PARSED_STORAGE_MAX 4096
#define PARSED_ARGV_MAX 32
#define PARSED_PREFIX_MAX 16

struct parsed_cmd {
    char storage[PARSED_STORAGE_MAX];
    int used;
    char *argv[PARSED_ARGV_MAX + 1];
    int argc;
    char *prefix[PARSED_PREFIX_MAX];
    int nprefix;
    struct redir redirs[3];
    int bg;
    int first_expanded;  /* コマンド名の語に $ があったか */
};

static struct parsed_cmd parsed_cmds[2];

/* 語 1 つを展開して parsed_cmd へ足す。is_target なら
 * リダイレクト先として redirs[fd].path へ入れる。
 * assign_candidate は展開前の形が NAME=value だったか。
 * 成功 0、失敗 -1 (メッセージ表示済み) */
static int parsed_add_word(struct parsed_cmd *pc, const char *raw,
                           int rawlen, int assign_candidate,
                           int is_target, int fd, int mode,
                           char **words, int *word_assign,
                           int *nwords, const char *who)
{
    int r, outlen;

    if (is_target) {
        r = expand_into(raw, rawlen, pc->redirs[fd].path,
                        (int)sizeof(pc->redirs[fd].path),
                        &outlen);
        if (r != 0) {
            puts_(who);
            puts_(r == -2 ? ": bad substitution\n"
                          : ": expansion too long\n");
            return -1;
        }
        if (outlen == 0) {
            puts_(who);
            puts_(": missing file name after ");
            putc_(mode == REDIR_READ ? '<' : '>');
            putc_('\n');
            return -1;
        }
        pc->redirs[fd].set = 1;
        pc->redirs[fd].mode = mode;
        return 0;
    }
    if (*nwords >= PARSED_ARGV_MAX + PARSED_PREFIX_MAX) {
        puts_(who);
        puts_(": too many arguments\n");
        return -1;
    }
    r = expand_into(raw, rawlen, pc->storage + pc->used,
                    PARSED_STORAGE_MAX - pc->used, &outlen);
    if (r != 0 || outlen > 1023) {
        puts_(who);
        puts_(r == -2 ? ": bad substitution\n"
                      : ": expansion too long\n");
        return -1;
    }
    if (!assign_candidate) {
        /* 最初の非代入の語がコマンド名。生の語に $ があれば
         * 展開で得た名前として記録する (組み込み判定用) */
        int j, prev_command = 0;
        for (j = 0; j < *nwords; j++) {
            if (!word_assign[j]) {
                prev_command = 1;
            }
        }
        if (!prev_command) {
            for (j = 0; j < rawlen; j++) {
                if (raw[j] == '$') {
                    pc->first_expanded = 1;
                }
            }
        }
    }
    words[*nwords] = pc->storage + pc->used;
    word_assign[*nwords] = assign_candidate;
    (*nwords)++;
    pc->used += outlen + 1;
    return 0;
}

/* コマンド並び 1 つ分を解析する: 空白で語に割り、語の中の
 * リダイレクト演算子 (< > >>、fd 数字付き) を取り出し、
 * 各語とリダイレクト先を展開し、先頭の NAME=value の並びを
 * コマンド前置き代入として分ける。演算子の判定は展開前の
 * 生の語で行うので、値に含まれる < > | & が演算子になる
 * ことは無い。展開結果は再分割しない。末尾の & は背景指定。
 * arg は書き換える。構文エラーならメッセージを出して -1 */
static int parse_command(char *arg, struct parsed_cmd *pc,
                         const char *who)
{
    char *words[PARSED_ARGV_MAX + PARSED_PREFIX_MAX];
    int word_assign[PARSED_ARGV_MAX + PARSED_PREFIX_MAX];
    int nwords = 0;
    int len = strlen_(arg);
    char *p = arg;
    int expect_fd = -1;   /* 次の語がリダイレクト先の fd */
    int expect_mode = 0;
    int i;

    pc->used = 0;
    pc->argc = 0;
    pc->nprefix = 0;
    pc->bg = 0;
    pc->first_expanded = 0;
    pc->redirs[0].set = pc->redirs[1].set = pc->redirs[2].set = 0;

    /* 末尾の空白を落としてから、末尾の & を見る (従来どおり) */
    while (len > 0 && arg[len - 1] == ' ') {
        arg[--len] = '\0';
    }
    if (len > 0 && arg[len - 1] == '&') {
        pc->bg = 1;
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
                /* 演算子なし: ただの語 (またはリダイレクト先) */
                if (expect_fd >= 0) {
                    if (parsed_add_word(pc, tok, k, 0, 1,
                                        expect_fd, expect_mode,
                                        words, word_assign,
                                        &nwords, who) != 0) {
                        return -1;
                    }
                    expect_fd = -1;
                } else {
                    int assign = assignment_parse_n(tok, k, 0) >= 0;
                    if (parsed_add_word(pc, tok, k, assign, 0,
                                        0, 0, words, word_assign,
                                        &nwords, who) != 0) {
                        return -1;
                    }
                }
                break;
            }
            /* 演算子の前: リダイレクト先待ちならその名前、
             * 数字 1 文字 (0/1/2) なら対象 fd、それ以外は語 */
            if (expect_fd >= 0) {
                if (k == 0) {
                    puts_(who);
                    puts_(": missing file name after ");
                    putc_(expect_mode == REDIR_READ ? '<' : '>');
                    putc_('\n');
                    return -1;
                }
                if (parsed_add_word(pc, tok, k, 0, 1, expect_fd,
                                    expect_mode, words,
                                    word_assign, &nwords,
                                    who) != 0) {
                    return -1;
                }
                expect_fd = -1;
                fd = (tok[k] == '<') ? 0 : 1;
            } else if (k == 1 && tok[0] >= '0' && tok[0] <= '2') {
                fd = tok[0] - '0';
            } else {
                if (k > 0) {
                    int assign =
                        assignment_parse_n(tok, k, 0) >= 0;
                    if (parsed_add_word(pc, tok, k, assign, 0,
                                        0, 0, words, word_assign,
                                        &nwords, who) != 0) {
                        return -1;
                    }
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
                /* ファイル名は次の演算子か語の終わりまで */
                name = rest;
                namelen = 0;
                while (name[namelen] != '\0' &&
                       name[namelen] != '<' &&
                       name[namelen] != '>') {
                    namelen++;
                }
                if (parsed_add_word(pc, name, namelen, 0, 1, fd,
                                    mode, words, word_assign,
                                    &nwords, who) != 0) {
                    return -1;
                }
                tok = name + namelen;
                continue;  /* 演算子が残っていれば次周で拾う */
            }
            /* ファイル名は次の語 */
            expect_fd = fd;
            expect_mode = mode;
            tok = rest;
        }
    }
    if (expect_fd >= 0) {
        puts_(who);
        puts_(": missing file name after ");
        putc_(expect_mode == REDIR_READ ? '<' : '>');
        putc_('\n');
        return -1;
    }

    /* 先頭の代入の並びを前置きとして分け、残りを argv に */
    i = 0;
    while (i < nwords && word_assign[i]) {
        if (pc->nprefix >= PARSED_PREFIX_MAX) {
            puts_(who);
            puts_(": too many assignments\n");
            return -1;
        }
        pc->prefix[pc->nprefix++] = words[i];
        i++;
    }
    if (nwords - i > PARSED_ARGV_MAX) {
        puts_(who);
        puts_(": too many arguments\n");
        return -1;
    }
    for (; i < nwords; i++) {
        pc->argv[pc->argc++] = words[i];
    }
    pc->argv[pc->argc] = 0;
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
    char combined[1024];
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

    if (strlen_(name) >= LINE_MAX) {
        return 0;  /* 長すぎる名前は候補に収まらない */
    }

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

/* --- 組み込みの argv 形式と前置き代入の扱い -------------------
 * 通常の組み込みは行の先頭の語で判定し、引数は文字列の
 * まま渡す (cd の空白を含むパス等、従来の形)。前置き代入
 * 付き (FOO=x niecho ...) や展開で得た名前 ($C ...) の
 * 場合は、解析済み argv から組み込みを呼ぶ。引数は空白で
 * つないで従来の文字列形式に落とす (export / unset は
 * 語のまま渡す)。リダイレクトと背景指定は組み込みには
 * 付かない (従来どおりプログラム実行だけ) */

static void cmd_chmod(char *arg);
static void cmd_dmesg(void);
static void cmd_vt(char *arg);
static void cmd_ps(void);
static void cmd_help(void);

static int is_builtin(const char *name)
{
    static const char *const names[] = {
        "help", "nils", "nicat", "niecho", "write", "nirm",
        "nichmod", "nimkdir", "nirmdir", "cd", "nipwd", "vt",
        "ps", "dmesg", "clear", "jobs", "fg", "nikill",
        "set", "exit", "export", "unset", 0
    };
    int i;
    for (i = 0; names[i] != 0; i++) {
        if (streq(name, names[i])) {
            return 1;
        }
    }
    return 0;
}

/* argv[1..] を空白でつないだ文字列を静的領域に作る。
 * 収まらなければ 0 */
static char join_buf[4096];

static char *join_args(int argc, char **argv)
{
    int n = 0;
    int i, j;
    for (i = 1; i < argc; i++) {
        if (i > 1) {
            if (n >= (int)sizeof(join_buf) - 1) {
                return 0;
            }
            join_buf[n++] = ' ';
        }
        for (j = 0; argv[i][j] != '\0'; j++) {
            if (n >= (int)sizeof(join_buf) - 1) {
                return 0;
            }
            join_buf[n++] = argv[i][j];
        }
    }
    join_buf[n] = '\0';
    return join_buf;
}

static void run_builtin_argv(int argc, char **argv)
{
    const char *name = argv[0];
    char *arg;

    if (streq(name, "export")) {
        cmd_export_tokens(argc, argv);
        return;
    }
    if (streq(name, "unset")) {
        cmd_unset_tokens(argc, argv);
        return;
    }
    arg = join_args(argc, argv);
    if (arg == 0) {
        puts_(name);
        puts_(": arguments too long\n");
        return;
    }
    if (streq(name, "help")) {
        cmd_help();
    } else if (streq(name, "nils")) {
        cmd_nils(arg);
    } else if (streq(name, "nimkdir")) {
        cmd_nimkdir(arg);
    } else if (streq(name, "nirmdir")) {
        cmd_nirmdir(arg);
    } else if (streq(name, "cd")) {
        cmd_cd(arg);
    } else if (streq(name, "nipwd")) {
        cmd_pwd();
    } else if (streq(name, "nicat")) {
        cmd_nicat(arg);
    } else if (streq(name, "write")) {
        cmd_write(arg);
    } else if (streq(name, "nirm")) {
        cmd_nirm(arg);
    } else if (streq(name, "nichmod")) {
        cmd_chmod(arg);
    } else if (streq(name, "jobs")) {
        cmd_jobs();
    } else if (streq(name, "fg")) {
        cmd_fg(arg);
    } else if (streq(name, "nikill")) {
        cmd_nikill(arg);
    } else if (streq(name, "set")) {
        cmd_set(arg);
    } else if (streq(name, "niecho")) {
        puts_(arg);
        putc_('\n');
    } else if (streq(name, "vt")) {
        cmd_vt(arg);
    } else if (streq(name, "ps")) {
        cmd_ps();
    } else if (streq(name, "dmesg")) {
        cmd_dmesg();
    } else if (streq(name, "clear")) {
        puts_("\033[2J\033[H");
    } else if (streq(name, "exit")) {
        syscall3(SYS_EXIT, 0, 0, 0);
    }
}

/* 代入だけの行: 前置き代入の並びをシェル変数へ順に適用
 * する。export 状態は保つ。失敗したらメッセージを出して
 * そこで止める (先に適用した分は残る) */
static void apply_assignments(struct parsed_cmd *pc)
{
    int i;
    for (i = 0; i < pc->nprefix; i++) {
        const char *value;
        int nlen = assignment_parse_n(pc->prefix[i],
                                      strlen_(pc->prefix[i]),
                                      &value);
        if (nlen < 0 || var_set_n(pc->prefix[i], nlen, value) != 0) {
            puts_("nish: cannot set ");
            puts_(pc->prefix[i]);
            putc_('\n');
            return;
        }
    }
}

/* 前置き代入付き組み込み用の一時適用と復元。その回だけ
 * 変数を差し替え、終わったら元へ戻す (Nish 自身は変え
 * ない)。cd の PWD / OLDPWD 更新だけは復元で消さない */
struct saved_var {
    char name[VAR_NAME_MAX];
    char value[VAR_VALUE_MAX];
    int existed;
    int exported;
    int has_value;
};
static struct saved_var saved_vars[PARSED_PREFIX_MAX];
static int saved_count;

static int prefix_apply_temp(struct parsed_cmd *pc)
{
    int i, j;
    saved_count = 0;
    for (i = 0; i < pc->nprefix; i++) {
        const char *value;
        int nlen = assignment_parse_n(pc->prefix[i],
                                      strlen_(pc->prefix[i]),
                                      &value);
        struct shell_var *v;
        int already = 0;
        if (nlen < 0) {
            return -1;
        }
        for (j = 0; j < saved_count; j++) {
            if (strlen_(saved_vars[j].name) == nlen) {
                int k;
                for (k = 0; k < nlen; k++) {
                    if (saved_vars[j].name[k] != pc->prefix[i][k]) {
                        break;
                    }
                }
                if (k == nlen) {
                    already = 1;
                }
            }
        }
        if (!already) {
            struct saved_var *sv = &saved_vars[saved_count++];
            v = var_find_n(pc->prefix[i], nlen);
            for (j = 0; j < nlen; j++) {
                sv->name[j] = pc->prefix[i][j];
            }
            sv->name[nlen] = '\0';
            sv->existed = v != 0;
            if (v != 0) {
                strcpy_(sv->value, v->value);
                sv->exported = v->exported;
                sv->has_value = v->has_value;
            }
        }
        if (var_set_n(pc->prefix[i], nlen, value) != 0) {
            return -1;
        }
    }
    return 0;
}

static void prefix_restore_temp(int keep_pwd)
{
    int i;
    for (i = 0; i < saved_count; i++) {
        struct saved_var *sv = &saved_vars[i];
        struct shell_var *v;
        if (keep_pwd &&
            (streq(sv->name, "PWD") ||
             streq(sv->name, "OLDPWD"))) {
            continue;
        }
        if (!sv->existed) {
            var_unset(sv->name);
            continue;
        }
        var_set(sv->name, sv->value);
        v = var_find(sv->name);
        if (v != 0) {
            v->exported = sv->exported;
            v->has_value = sv->has_value;
        }
    }
    saved_count = 0;
}

/* プログラム実行の本体 (環境変数段1で argv 配列形式へ)。
 * arg は「[前置き代入...] プログラム名 [引数...]」の並び
 * 全体に、リダイレクトと末尾の & が混ざり得る。
 * parse_command で展開と前置き代入の分離を行い、名前を
 * resolve_command で実行ファイルのパスへ解決して a0 に、
 * argv 配列を a1 に、export 済み環境に前置き代入を
 * 上書きした envp 配列を a2 に渡す (exec_argv 26 /
 * job_run_argv 27)。argv[0] は打ったとおり (展開後) の
 * 名前のままになる。空白を含む値や引数も 1 要素のまま
 * 届く。末尾に & が付いていたら背景起動。
 * 代入だけの行はシェル変数の設定としてここで処理する。
 * 前置き代入付き・展開で得た組み込み名は組み込みとして
 * 実行する (リダイレクト・背景は付かない)。
 * via_run は旧い run 形式で来たかどうか。エラーの出し方
 * を従来の "run: ..." のままにするための区別で、解決の
 * 仕方はどちらの形式でも同じ。PATH による検索は段2で、
 * 検索順は現行固定 (cwd → /bin → /usr/bin → /mnt/sd。
 * 初期環境の PATH=.:/bin:/usr/bin:/mnt/sd と一致する) */
static void cmd_run(char *arg, int via_run)
{
    struct parsed_cmd *pc = &parsed_cmds[0];
    char path[LINE_MAX + 16];
    int saved[3];
    long r;
    const char *who;
    char **envp;

    who = via_run ? "run" : "nish";
    if (parse_command(arg, pc, who) != 0) {
        return;
    }
    if (pc->argc == 0) {
        if (pc->nprefix > 0 && !pc->bg &&
            !pc->redirs[0].set && !pc->redirs[1].set &&
            !pc->redirs[2].set) {
            apply_assignments(pc);  /* 代入だけの行 */
            return;
        }
        if (pc->nprefix > 0) {
            puts_("nish: assignment with redirection or "
                  "background is not supported\n");
            return;
        }
        puts_(who);
        puts_(": cannot start\n");
        return;
    }
    /* run の語が残っていたら落とす (FOO=x run cmd 等) */
    if (streq(pc->argv[0], "run")) {
        int i;
        if (pc->argc == 1) {
            puts_("run: cannot start\n");
            return;
        }
        for (i = 1; i < pc->argc; i++) {
            pc->argv[i - 1] = pc->argv[i];
        }
        pc->argc--;
        pc->argv[pc->argc] = 0;
        via_run = 1;
    }
    who = via_run ? "run" : pc->argv[0];

    /* 前置き代入付き・展開で得た組み込み名 */
    if ((pc->nprefix > 0 || pc->first_expanded) &&
        is_builtin(pc->argv[0])) {
        if (pc->bg || pc->redirs[0].set || pc->redirs[1].set ||
            pc->redirs[2].set) {
            puts_(who);
            puts_(": redirection and background are for "
                  "programs, not builtins\n");
            return;
        }
        if (prefix_apply_temp(pc) != 0) {
            prefix_restore_temp(0);
            puts_("nish: cannot set assignment\n");
            return;
        }
        run_builtin_argv(pc->argc, pc->argv);
        prefix_restore_temp(streq(pc->argv[0], "cd"));
        return;
    }

    /* 解決できなければ実行しない。リダイレクト先の
     * ファイルも作らない (打鍵ミスで空ファイルが増える
     * より、こちらが素直だと思う)。実在するが実行ビット
     * が無い場合は permission denied と区別する */
    {
        int resolved = resolve_command(pc->argv[0], path,
                                       sizeof(path));
        if (resolved <= 0) {
            if (resolved < 0) {
                puts_(who);
                puts_(": permission denied\n");
            } else if (via_run) {
                puts_("run: cannot start\n");
            } else {
                puts_(pc->argv[0]);
                puts_(": command not found\n");
            }
            return;
        }
    }

    /* 環境の組み立てはリダイレクト先を作る前に済ませる */
    if (build_env((const char *const *)pc->prefix, pc->nprefix,
                  &envp) != 0) {
        puts_(who);
        puts_(": environment too large\n");
        return;
    }
    if (redir_apply(pc->redirs, saved, who) != 0) {
        return;  /* エラーは表示済み、実行しない */
    }
    if (pc->bg) {
        r = syscall3(SYS_JOB_RUN_ARGV, (long)path,
                     (long)pc->argv, (long)envp);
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

    r = syscall3(SYS_EXEC_ARGV, (long)path, (long)pc->argv,
                 (long)envp);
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
    char text[LINE_MAX];       /* 段の文字列 (parse_command が書き換える) */
    struct parsed_cmd *pc;     /* 解析済み (argv / 前置き / リダイレクト) */
    const char *name;          /* コマンド名 (pc->argv[0]) */
    char path[LINE_MAX + 16];  /* 解決した実行ファイル */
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
    char **envp;

    /* 段ごとの環境 (export 済み + その段の前置き代入)。
     * 組み立ては cmd_pipeline で事前に確かめてある */
    if (build_env((const char *const *)st->pc->prefix,
                  st->pc->nprefix, &envp) != 0) {
        puts_(st->name);
        puts_(": environment too large\n");
        syscall3(SYS_CLOSE, pipe_fd, 0, 0);
        return -1;
    }
    if (!st->pc->redirs[target_fd].set) {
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
    if (redir_apply(st->pc->redirs, saved, st->name) != 0) {
        restore_std_fd(target_fd, saved_target);
        return -1;
    }
    r = syscall3(SYS_JOB_RUN_ARGV, (long)st->path,
                 (long)st->pc->argv, (long)envp);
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
    /* 段の文字列を写す (parse_command が書き換えるため) */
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
        int resolved;
        char **envp;
        st->pc = &parsed_cmds[i];
        if (parse_command(st->text, st->pc, "pipeline") != 0) {
            return;
        }
        if (st->pc->argc == 0) {
            /* 代入だけの段も空の段として弾く */
            puts_("pipeline: empty stage\n");
            return;
        }
        st->name = st->pc->argv[0];
        /* 環境が上限に収まるか、パイプを作る前に確かめる */
        if (build_env((const char *const *)st->pc->prefix,
                      st->pc->nprefix, &envp) != 0) {
            puts_(st->name);
            puts_(": environment too large\n");
            return;
        }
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
    if (stages[0].pc->bg) {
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
    if (stages[1].pc->bg) {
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

/* nichmod <+x|-x|8進> <名前>: ファイルのモードを変える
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
        puts_("usage: nichmod <+x|-x|mode> <name>\n");
        return;
    }
    *name = '\0';
    name++;
    while (*name == ' ') {
        name++;
    }
    if (*name == '\0') {
        puts_("usage: nichmod <+x|-x|mode> <name>\n");
        return;
    }
    if (streq(arg, "+x") || streq(arg, "-x")) {
        mode = syscall3(SYS_FILE_MODE, (long)name, 0, 0);
        if (mode < 0) {
            puts_("nichmod: no such file\n");
            return;
        }
        mode = arg[0] == '+' ? (mode | 0111) : (mode & ~0111);
    } else {
        /* 8 進のモード (755 等)。0〜7 以外が混ざれば誤り */
        mode = 0;
        for (i = 0; arg[i] != '\0'; i++) {
            if (arg[i] < '0' || arg[i] > '7') {
                puts_("usage: nichmod <+x|-x|mode> <name>\n");
                return;
            }
            mode = mode * 8 + (arg[i] - '0');
        }
        if (i == 0 || mode > 0777) {
            puts_("usage: nichmod <+x|-x|mode> <name>\n");
            return;
        }
    }
    if (syscall3(SYS_CHMOD, (long)name, mode, 0) < 0) {
        puts_("nichmod: cannot change mode\n");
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

static void cmd_help(void)
{
    puts_("help            this list\n");
    puts_("nils [dir]      list files (builtin; no disk needed)\n");
    puts_("nicat <name>    show a file (builtin; no disk needed)\n");
    puts_("write <n> <t>   create a file with text\n");
    puts_("nirm <name>     remove a file (builtin; no disk needed)\n");
    puts_("nichmod <+x|-x|mode> <name>  change file mode (builtin; no disk needed)\n");
    puts_("nimkdir <name>  make a directory (builtin; no disk needed)\n");
    puts_("nirmdir <name>  remove an empty directory (builtin; no disk needed)\n");
    puts_("cd [name]       change directory (default: $HOME, or /)\n");
    puts_("nipwd           print working directory (builtin; no disk needed)\n");
    puts_("NAME=value      set a shell variable\n");
    puts_("export [NAME[=value] ...]  export variables (no args: list)\n");
    puts_("unset NAME ...  remove variables\n");
    puts_("$NAME, ${NAME} expand variables (undefined: empty)\n");
    puts_("NAME=value <cmd>  set a variable for one command only\n");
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
}

/* 行の先頭の語が組み込み名そのものか。先頭の空白は飛ばす。
 * 一致したら語の長さ、でなければ 0。語の開始位置が
 * *start_out に返る */
static int first_token_is_builtin(char *line, char **start_out)
{
    char *p = line;
    int len;
    char saved;
    int r;

    while (*p == ' ') {
        p++;
    }
    *start_out = p;
    len = 0;
    while (p[len] != '\0' && p[len] != ' ') {
        len++;
    }
    if (len == 0) {
        return 0;
    }
    saved = p[len];
    p[len] = '\0';
    r = is_builtin(p) || streq(p, "run");
    p[len] = saved;
    return r ? len : 0;
}

__attribute__((section(".text.start")))
void _start(int argc, char **argv, char **envp)
{
    char line[LINE_MAX];
    int i;

    /* 起動時の環境 (getty の初期環境) を export 済み変数
     * として取り込む。envp = NULL は空の環境として扱う。
     * PWD は実際の cwd に合わせて export 済みで置く */
    import_env(envp);
    {
        char cwd[128];
        if (syscall3(SYS_GETCWD, (long)cwd, sizeof(cwd), 0) >= 0) {
            var_set("PWD", cwd);
            var_mark_exported("PWD");
        }
    }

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
                  "echo/tee/tr/cut/uniq/true/false/od/kill/cp/mv/rm/mkdir/rmdir/chmod/basename/dirname/yes/pwd (OpenBSD ports), "
                  "fgrep/kod/ktime/time/gzip/gunzip/zcat/diff/patch/tar/dc/bc/env/printenv (own), tako + Microsoft BASIC (msbasic). "
                  "Licenses: /usr/share/licenses/\n");
        } else if (fd >= 0) {
            puts_("Bundled: iwac (C compiler), wc/cat/head/tail/ls/"
                  "echo/tee/tr/cut/uniq/true/false/od/kill/cp/mv/rm/mkdir/rmdir/chmod/basename/dirname/yes/pwd (OpenBSD ports), "
                  "fgrep/kod/ktime/time/gzip/gunzip/zcat/diff/patch/tar/dc/bc/env/printenv (own). "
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
        char *cmd;
        char *arg;
        int toklen;
        static char expanded_arg[4096];

        job_notify();  /* 終わったジョブの知らせ (段3) */
        puts_(PROMPT);
        readline(line);

        /* パイプラインは組み込み判定より先に拾う。
         * `|` を含む行は演算子として読む (クォートが無い
         * ため、`|` を含む引数は書けない。展開後の値に
         * 含まれる | は演算子にならない) */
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

        /* 先頭の語が組み込み名そのものなら、引数は文字列の
         * まま (展開だけ行う) 従来の形で処理する。代入や
         * 前置き代入、展開で得る名前、外部コマンドは
         * cmd_run の解析へ回す */
        toklen = first_token_is_builtin(line, &cmd);
        if (toklen == 0) {
            /* 空行か、組み込みでない行 */
            char *p = line;
            while (*p == ' ') {
                p++;
            }
            if (*p != '\0') {
                cmd_run(line, 0);
            }
            continue;
        }
        arg = cmd + toklen;
        if (*arg == ' ') {
            *arg = '\0';
            arg++;
            while (*arg == ' ') {
                arg++;
            }
        }

        if (streq(cmd, "run")) {
            cmd_run(arg, 1);
            continue;
        }
        if (streq(cmd, "export")) {
            cmd_export_argstr(arg);
            continue;
        }
        if (streq(cmd, "unset")) {
            cmd_unset_argstr(arg);
            continue;
        }
        /* 引数を使う組み込みは、引数文字列全体を展開する。
         * 空白を含む値もそのまま届く (cd $DIR 等)。
         * 引数を使わない組み込みは展開しない */
        if (streq(cmd, "nils") || streq(cmd, "nimkdir") ||
            streq(cmd, "nirmdir") || streq(cmd, "cd") ||
            streq(cmd, "nicat") || streq(cmd, "write") ||
            streq(cmd, "nirm") || streq(cmd, "nichmod") ||
            streq(cmd, "fg") || streq(cmd, "nikill") ||
            streq(cmd, "set") || streq(cmd, "niecho") ||
            streq(cmd, "vt")) {
            int r = expand_string(arg, expanded_arg,
                                  sizeof(expanded_arg));
            if (r != 0) {
                puts_(cmd);
                puts_(r == -2 ? ": bad substitution\n"
                              : ": expansion too long\n");
                continue;
            }
            arg = expanded_arg;
        }

        if (streq(cmd, "help")) {
            cmd_help();
        } else if (streq(cmd, "nils")) {
            cmd_nils(arg);
        } else if (streq(cmd, "nimkdir")) {
            cmd_nimkdir(arg);
        } else if (streq(cmd, "nirmdir")) {
            cmd_nirmdir(arg);
        } else if (streq(cmd, "cd")) {
            cmd_cd(arg);
        } else if (streq(cmd, "nipwd")) {
            cmd_pwd();
        } else if (streq(cmd, "nicat")) {
            cmd_nicat(arg);
        } else if (streq(cmd, "write")) {
            cmd_write(arg);
        } else if (streq(cmd, "nirm")) {
            cmd_nirm(arg);
        } else if (streq(cmd, "nichmod")) {
            cmd_chmod(arg);
        } else if (streq(cmd, "jobs")) {
            cmd_jobs();
        } else if (streq(cmd, "fg")) {
            cmd_fg(arg);
        } else if (streq(cmd, "nikill")) {
            cmd_nikill(arg);
        } else if (streq(cmd, "set")) {
            cmd_set(arg);
        } else if (streq(cmd, "niecho")) {
            puts_(arg);
            putc_('\n');
        } else if (streq(cmd, "vt")) {
            cmd_vt(arg);
        } else if (streq(cmd, "ps")) {
            cmd_ps();
        } else if (streq(cmd, "dmesg")) {
            cmd_dmesg();
        } else if (streq(cmd, "clear")) {
            puts_("\033[2J\033[H");
        } else if (streq(cmd, "exit")) {
            syscall3(SYS_EXIT, 0, 0, 0);
        }
    }
}

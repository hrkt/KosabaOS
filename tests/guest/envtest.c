/* envtest.c -- 環境変数 (段0・段1) の検証用ユーザープログラム
 * (doc/env-design.md)
 *
 *   /test/envtest show [引数...]
 *     argc、argv の各要素、envp の各要素を表示する。
 *     空白を含む要素が 1 要素のまま届いたかは、要素ごとの
 *     行と長さで分かる。
 *   /test/envtest get <名前> [<名前>...]
 *     名前ごとに "envget 名前=値" か "envget 名前=<unset>"。
 *   /test/envtest initial
 *     getty 経由の初期環境 (PATH / HOME / SHELL / TERM /
 *     LANG / TMPDIR / PWD) と、置かないもの (COLUMNS / TZ /
 *     USER / LOGNAME) の不在、argv[argc] / envp 末尾の NULL
 *     を確かめる。全部通れば "envtest initial ok"。
 *   /test/envtest spawn
 *     子起動の経路を確かめる: exec / job_run の a2 = NULL
 *     引き継ぎ、明示 envp、空配列、exec_argv / job_run_argv
 *     の空白を含む引数、上限の境界 (要素 64・合計 4096・
 *     1 要素 1024、argv 要素 32)、不正入力 (重複名、= 無し、
 *     名前の規則違反、上限超過、読めないポインタ) での
 *     起動失敗 -1。全部通れば "envtest spawn ok"。
 *   /test/envtest len
 *     argv の要素数と各要素の長さ、envp の要素数と合計
 *     バイト数 (NUL 込み) を表示する。境界の確認用。
 *
 * 入口は _start(argc, argv, envp) の新しい形。古い形の
 * 互換は envold.c (/test/envold) が受け持つ。
 * test.sh シナリオ CE がこのマーカーで判定する。
 */

#define SYS_EXIT 3
#define SYS_WRITE 10
#define SYS_EXEC 8
#define SYS_JOB_RUN 20
#define SYS_JOB_WAIT 22
#define SYS_EXEC_ARGV 26
#define SYS_JOB_RUN_ARGV 27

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

static int slen(const char *s)
{
    int n = 0;
    while (s[n] != '\0') {
        n++;
    }
    return n;
}

static int seq(const char *a, const char *b)
{
    int i = 0;
    while (a[i] != '\0' && a[i] == b[i]) {
        i++;
    }
    return a[i] == b[i];
}

static void put_str(const char *s)
{
    syscall3(SYS_WRITE, 1, (long)s, slen(s));
}

static void put_dec(long v)
{
    char buf[20];
    int n = 0;
    if (v == 0) {
        put_str("0");
        return;
    }
    if (v < 0) {
        put_str("-");
        v = -v;
    }
    while (v > 0) {
        buf[n++] = (char)('0' + (v % 10));
        v /= 10;
    }
    while (n > 0) {
        char c = buf[--n];
        syscall3(SYS_WRITE, 1, (long)&c, 1);
    }
}

static char **g_envp;

static const char *env_get(const char *name)
{
    int i, nlen = slen(name);
    if (g_envp == 0) {
        return 0;
    }
    for (i = 0; g_envp[i] != 0; i++) {
        const char *e = g_envp[i];
        int j;
        for (j = 0; j < nlen; j++) {
            if (e[j] != name[j]) {
                break;
            }
        }
        if (j == nlen && e[nlen] == '=') {
            return e + nlen + 1;
        }
    }
    return 0;
}

static int env_count(void)
{
    int n = 0;
    if (g_envp != 0) {
        while (g_envp[n] != 0) {
            n++;
        }
    }
    return n;
}

static int failures;

static void check(int ok, const char *what)
{
    if (!ok) {
        put_str("envtest FAIL: ");
        put_str(what);
        put_str("\n");
        failures++;
    }
}

static void mode_show(int argc, char **argv)
{
    int i;
    put_str("envtest argc=");
    put_dec(argc);
    put_str("\n");
    for (i = 0; i < argc; i++) {
        put_str("argv[");
        put_dec(i);
        put_str("] len=");
        put_dec(slen(argv[i]));
        put_str(" <");
        put_str(argv[i]);
        put_str(">\n");
    }
    put_str("envtest envc=");
    put_dec(env_count());
    put_str("\n");
    if (g_envp != 0) {
        for (i = 0; g_envp[i] != 0; i++) {
            put_str("env <");
            put_str(g_envp[i]);
            put_str(">\n");
        }
    }
}

static void mode_get(int argc, char **argv)
{
    int i;
    for (i = 2; i < argc; i++) {
        const char *v = env_get(argv[i]);
        put_str("envget ");
        put_str(argv[i]);
        put_str("=");
        put_str(v != 0 ? v : "<unset>");
        put_str("\n");
    }
}

static void mode_len(int argc, char **argv)
{
    int i, total = 0;
    put_str("envtest argc=");
    put_dec(argc);
    put_str(" argvlen=");
    for (i = 0; i < argc; i++) {
        if (i > 0) {
            put_str(",");
        }
        put_dec(slen(argv[i]));
    }
    put_str(" envc=");
    put_dec(env_count());
    if (g_envp != 0) {
        for (i = 0; g_envp[i] != 0; i++) {
            total += slen(g_envp[i]) + 1;
        }
    }
    put_str(" envtotal=");
    put_dec(total);
    put_str("\n");
}

static void check_env_eq(const char *name, const char *want)
{
    const char *v = env_get(name);
    if (v == 0 || !seq(v, want)) {
        put_str("envtest FAIL: initial ");
        put_str(name);
        put_str("=<");
        put_str(v != 0 ? v : "<unset>");
        put_str("> want <");
        put_str(want);
        put_str(">\n");
        failures++;
    }
}

static void mode_initial(int argc, char **argv)
{
    static const char *const absent[] = {
        "COLUMNS", "TZ", "USER", "LOGNAME", 0
    };
    int i;
    check(g_envp != 0, "envp is NULL");
    check(argv[argc] == 0, "argv[argc] is not NULL");
    check_env_eq("PATH", ".:/bin:/usr/bin:/mnt/sd");
    check_env_eq("HOME", "/");
    check_env_eq("SHELL", "/bin/nish");
    check_env_eq("TERM", "vt100");
    check_env_eq("LANG", "C.UTF-8");
    check_env_eq("TMPDIR", "/tmp");
    check_env_eq("PWD", "/");
    for (i = 0; absent[i] != 0; i++) {
        if (env_get(absent[i]) != 0) {
            put_str("envtest FAIL: initial ");
            put_str(absent[i]);
            put_str(" should be absent\n");
            failures++;
        }
    }
    if (failures == 0) {
        put_str("envtest initial ok\n");
    }
}

/* spawn 用の作業領域。大きな局所変数でスタックを踏まない
 * よう静的確保にする */
static char big_elem[6][1200];
static char many_elem[70][80];
static const char *env_arr[72];
static const char *argv_arr[40];
static char many_arg[40][16];

static void fill_elem(char *dst, const char *prefix, int total_chars)
{
    int i = 0;
    while (prefix[i] != '\0') {
        dst[i] = prefix[i];
        i++;
    }
    while (i < total_chars) {
        dst[i++] = 'x';
    }
    dst[i] = '\0';
}

static void expect_status(long got, long want, const char *what)
{
    if (got != want) {
        put_str("envtest FAIL: spawn ");
        put_str(what);
        put_str(" status=");
        put_dec(got);
        put_str(" want=");
        put_dec(want);
        put_str("\n");
        failures++;
    }
}

static long run_get_env(const char *const *envp)
{
    return syscall3(SYS_EXEC, (long)"/test/envtest",
                    (long)"envtest get MARKER OTHER", (long)envp);
}

static void expect_reject_env(const char *const *envp,
                              const char *what)
{
    long r = run_get_env(envp);
    if (r != -1) {
        put_str("envtest FAIL: spawn reject ");
        put_str(what);
        put_str(" status=");
        put_dec(r);
        put_str("\n");
        failures++;
    } else {
        put_str("envtest reject ");
        put_str(what);
        put_str(" ok\n");
    }
}

static void expect_reject_argv(const char *const *argv,
                               const char *what)
{
    static const char *const empty_env[] = {0};
    long r = syscall3(SYS_EXEC_ARGV, (long)"/test/envtest",
                      (long)argv, (long)empty_env);
    if (r != -1) {
        put_str("envtest FAIL: spawn reject ");
        put_str(what);
        put_str(" status=");
        put_dec(r);
        put_str("\n");
        failures++;
    } else {
        put_str("envtest reject ");
        put_str(what);
        put_str(" ok\n");
    }
}

static void mode_spawn(void)
{
    static const char *const explicit_env[] = {
        "MARKER=explicit", "OTHER=other", 0
    };
    static const char *const empty_env[] = {0};
    static const char *const argvform_env[] = {
        "MARKER=argvform", 0
    };
    static const char *const get_argv[] = {
        "envtest", "get", "MARKER", "OTHER", 0
    };
    static const char *const space_argv[] = {
        "envtest", "show", "hello world", "", 0
    };
    static const char *const job_env[] = {"MARKER=jobargv", 0};
    long r;
    int i;

    /* a2 = NULL: 起動時環境の引き継ぎ (MARKER は呼び出し側
     * が export / 前置きで付けた値が見えるはず) */
    r = run_get_env(0);
    expect_status(r, 0, "exec inherit");
    /* 明示 envp と空配列 */
    r = run_get_env(explicit_env);
    expect_status(r, 0, "exec explicit");
    r = run_get_env(empty_env);
    expect_status(r, 0, "exec empty");
    /* exec_argv: argv 配列 + 明示 envp */
    r = syscall3(SYS_EXEC_ARGV, (long)"/test/envtest",
                 (long)get_argv, (long)argvform_env);
    expect_status(r, 0, "exec_argv");
    /* 空白を含む引数と空文字列の引数が 1 要素のまま届く */
    r = syscall3(SYS_EXEC_ARGV, (long)"/test/envtest",
                 (long)space_argv, (long)empty_env);
    expect_status(r, 0, "exec_argv space");
    /* a1 = NULL / 空配列は argv[0] = パスに落とす */
    r = syscall3(SYS_EXEC_ARGV, (long)"/test/envtest", 0,
                 (long)empty_env);
    expect_status(r, 0, "exec_argv null argv");
    {
        static const char *const no_argv[] = {0};
        r = syscall3(SYS_EXEC_ARGV, (long)"/test/envtest",
                     (long)no_argv, (long)empty_env);
        expect_status(r, 0, "exec_argv empty argv");
    }
    /* job_run の引き継ぎと job_run_argv の明示渡し */
    r = syscall3(SYS_JOB_RUN, (long)"/test/envtest",
                 (long)"envtest get MARKER", 0);
    if (r <= 0) {
        expect_status(r, 1, "job_run inherit start");
    } else {
        expect_status(syscall3(SYS_JOB_WAIT, r, 0, 0), 0,
                      "job_run inherit");
    }
    r = syscall3(SYS_JOB_RUN_ARGV, (long)"/test/envtest",
                 (long)get_argv, (long)job_env);
    if (r <= 0) {
        expect_status(r, 1, "job_run_argv start");
    } else {
        expect_status(syscall3(SYS_JOB_WAIT, r, 0, 0), 0,
                      "job_run_argv");
    }
    (void)i;
}

static void mode_spawn_bounds(void)
{
    static const char *const empty_env[] = {0};
    long r;
    int i;

    /* 環境の境界: 要素 64・合計 4096 バイトちょうど
     * (各要素 63 文字 + NUL = 64 バイト x 64) */
    for (i = 0; i < 64; i++) {
        char *e = many_elem[i];
        e[0] = 'V';
        e[1] = (char)('0' + i / 10);
        e[2] = (char)('0' + i % 10);
        e[3] = '=';
        e[4] = '\0';
        fill_elem(e, e, 63);
        env_arr[i] = e;
    }
    env_arr[64] = 0;
    r = syscall3(SYS_EXEC, (long)"/test/envtest",
                 (long)"envtest len", (long)env_arr);
    expect_status(r, 0, "env 64/4096");

    /* 環境 1 要素 1024 バイトちょうど (1023 文字 + NUL) */
    fill_elem(big_elem[0], "MARKER=", 1023);
    env_arr[0] = big_elem[0];
    env_arr[1] = 0;
    r = syscall3(SYS_EXEC, (long)"/test/envtest",
                 (long)"envtest len", (long)env_arr);
    expect_status(r, 0, "env elem 1024");

    /* argv の境界: 要素 32 ちょうど */
    argv_arr[0] = "envtest";
    argv_arr[1] = "len";
    for (i = 0; i < 30; i++) {
        char *a = many_arg[i];
        a[0] = 'a';
        a[1] = (char)('0' + i / 10);
        a[2] = (char)('0' + i % 10);
        a[3] = '\0';
        argv_arr[2 + i] = a;
    }
    argv_arr[32] = 0;
    r = syscall3(SYS_EXEC_ARGV, (long)"/test/envtest",
                 (long)argv_arr, (long)empty_env);
    expect_status(r, 0, "argv 32");

    /* argv 合計 4096 バイトちょうど、1 要素 1024 込み:
     * "envtest"(8) + "len"(4) + 1024 x 3 + 12 = 4096 */
    fill_elem(big_elem[0], "", 1023);
    fill_elem(big_elem[1], "", 1023);
    fill_elem(big_elem[2], "", 1023);
    fill_elem(big_elem[3], "", 11);
    argv_arr[0] = "envtest";
    argv_arr[1] = "len";
    argv_arr[2] = big_elem[0];
    argv_arr[3] = big_elem[1];
    argv_arr[4] = big_elem[2];
    argv_arr[5] = big_elem[3];
    argv_arr[6] = 0;
    r = syscall3(SYS_EXEC_ARGV, (long)"/test/envtest",
                 (long)argv_arr, (long)empty_env);
    expect_status(r, 0, "argv total 4096");
}

static void mode_spawn_rejects(void)
{
    int i;

    /* 重複名 */
    env_arr[0] = "MARKER=bad";
    env_arr[1] = "MARKER=bad2";
    env_arr[2] = 0;
    expect_reject_env(env_arr, "env duplicate");
    /* = の無い要素 */
    env_arr[0] = "MARKER=bad";
    env_arr[1] = "NOEQUALS";
    env_arr[2] = 0;
    expect_reject_env(env_arr, "env no equals");
    /* 名前の規則違反 */
    env_arr[0] = "1X=v";
    env_arr[1] = 0;
    expect_reject_env(env_arr, "env bad name digit");
    env_arr[0] = "=v";
    expect_reject_env(env_arr, "env bad name empty");
    env_arr[0] = "A-B=v";
    expect_reject_env(env_arr, "env bad name hyphen");
    /* 要素 65 */
    for (i = 0; i < 65; i++) {
        char *e = many_elem[i];
        e[0] = 'V';
        e[1] = (char)('0' + i / 10);
        e[2] = (char)('0' + i % 10);
        e[3] = '=';
        e[4] = 'v';
        e[5] = '\0';
        env_arr[i] = e;
    }
    env_arr[65] = 0;
    expect_reject_env(env_arr, "env count 65");
    /* 合計 4096 超過 (各要素は上限内) */
    for (i = 0; i < 5; i++) {
        char prefix[4];
        prefix[0] = 'B';
        prefix[1] = (char)('0' + i);
        prefix[2] = '=';
        prefix[3] = '\0';
        fill_elem(big_elem[i], prefix, 900);
        env_arr[i] = big_elem[i];
    }
    env_arr[5] = 0;
    expect_reject_env(env_arr, "env total over");
    /* 1 要素 1024 超過 */
    fill_elem(big_elem[0], "MARKER=", 1100);
    env_arr[0] = big_elem[0];
    env_arr[1] = 0;
    expect_reject_env(env_arr, "env elem over");
    /* 読めないポインタ (要素と配列そのもの) */
    env_arr[0] = "MARKER=bad";
    env_arr[1] = (const char *)0x1234;
    env_arr[2] = 0;
    expect_reject_env(env_arr, "env bad ptr");
    expect_reject_env((const char *const *)0x1234,
                      "env bad array ptr");

    /* argv 要素 33 */
    argv_arr[0] = "envtest";
    argv_arr[1] = "show";
    for (i = 0; i < 31; i++) {
        argv_arr[2 + i] = "x";
    }
    argv_arr[33] = 0;
    expect_reject_argv(argv_arr, "argv count 33");
    /* argv 合計超過 */
    argv_arr[0] = "envtest";
    argv_arr[1] = "show";
    for (i = 0; i < 5; i++) {
        fill_elem(big_elem[i], "", 900);
        argv_arr[2 + i] = big_elem[i];
    }
    argv_arr[7] = 0;
    expect_reject_argv(argv_arr, "argv total over");
    /* argv 1 要素超過 */
    fill_elem(big_elem[0], "", 1100);
    argv_arr[2] = big_elem[0];
    argv_arr[3] = 0;
    expect_reject_argv(argv_arr, "argv elem over");
    /* argv 読めないポインタ */
    argv_arr[2] = (const char *)0x1234;
    argv_arr[3] = 0;
    expect_reject_argv(argv_arr, "argv bad ptr");
    expect_reject_argv((const char *const *)0x1234,
                       "argv bad array ptr");
    /* job_run_argv の不正 envp も -1 */
    env_arr[0] = "MARKER=bad";
    env_arr[1] = "MARKER=bad2";
    env_arr[2] = 0;
    argv_arr[0] = "envtest";
    argv_arr[1] = "get";
    argv_arr[2] = "MARKER";
    argv_arr[3] = 0;
    {
        long r = syscall3(SYS_JOB_RUN_ARGV, (long)"/test/envtest",
                          (long)argv_arr, (long)env_arr);
        if (r != -1) {
            put_str("envtest FAIL: spawn reject job env dup\n");
            failures++;
        } else {
            put_str("envtest reject job env duplicate ok\n");
        }
    }
}

__attribute__((section(".text.start")))
void _start(int argc, char **argv, char **envp)
{
    g_envp = envp;
    failures = 0;
    if (argc >= 2 && seq(argv[1], "show")) {
        mode_show(argc, argv);
    } else if (argc >= 2 && seq(argv[1], "get")) {
        mode_get(argc, argv);
    } else if (argc >= 2 && seq(argv[1], "len")) {
        mode_len(argc, argv);
    } else if (argc >= 2 && seq(argv[1], "initial")) {
        mode_initial(argc, argv);
    } else if (argc >= 2 && seq(argv[1], "spawn")) {
        mode_spawn();
        mode_spawn_bounds();
        mode_spawn_rejects();
        if (failures == 0) {
            put_str("envtest spawn ok\n");
        }
    } else {
        mode_show(argc, argv);
    }
    syscall3(SYS_EXIT, failures == 0 ? 0 : 1, 0, 0);
    for (;;) {
    }
}

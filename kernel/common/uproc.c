/* uproc.c -- ユーザープロセス・exec 多段・ジョブ・PID 層
 * (将来のプロセス表の土台。カーネルタスクの proc.c とは役割を分ける) */

#include <stdint.h>
#include "uproc.h"
#include "trap.h"
#include "arch_trap.h"
#include "uaccess.h"
#include "syscall.h"
#include "path.h"
#include "fd.h"
#include "console.h"
#include "signal.h"
#include "vm.h"
#include "elf.h"
#include "fs.h"
#include "vfs.h"
#include "proc.h"
#include "klog.h"
#include "gfx.h"

/* --- exec の積み重ね (ステップ 6 → exec 多段化) -----------------------
 * 親が exec を呼んだら、親の trapframe・sepc・sp・cwd を
 * exec_stack へ退避し、子のページ台帳をページ表へ反映して子を
 * 起動する。物理メモリは段ごとにページ単位で割り当てるので
 * (vm.c の台帳)、親のメモリはプールに残ったまま凍結される。
 * 子が exit / 保護違反で終わったら、子のページをプールへ返し、
 * 退避した親の状態を現在の trapframe に書き戻して、親は exec
 * から戻った形で再開する。exec_depth が「今動いている
 * プログラムの段」で、0 がカーネルから直接起動された根の
 * プログラム。深さの上限は sanity の EXEC_MAX_DEPTH で、
 * それより先はプールの残量が実質の上限になる。 */

static struct {
    struct arch_user_ctx ctx;
    char cwd[PATH_MAX];  /* 親の cwd (子が chdir しても戻せるように) */
} exec_stack[EXEC_MAX_DEPTH];

static int exec_depth = 0;  /* 今動いているプログラムの段 */

/* 子のプログラムから親へ戻る共通処理: 子のページを返し、
 * 1 段降りて親の状態 (レジスタ・写像・cwd・fd テーブル) を
 * 復元する。result は親の exec の戻り値になる */
/* 走者の CPU 精算 (実体は走者の退避場所の後ろ) */
static void exec_charge_push(const char *path);
static void exec_charge_pop(void);

/* シグナル終了の後始末 (実体はジョブとオーディオの節)。
 * 段・ジョブが終わる経路は全部ここを通す */
static void env_record_clear(int level);  /* 実体は環境の節 */

static void resume_parent(struct arch_trap_frame *frame, uint64_t result)
{
    gfx_fb_release_level(exec_depth);  /* 表示の持ち主なら返す (WM 段2) */
    sig_level_cleanup(exec_depth, 0);
    exec_charge_pop();  /* 子の CPU を精算してから段を戻す */
    /* 子が閉じ忘れた SD 書き込みはここで締め、パイプの
     * 参照も解放する (子の fd テーブルはこの後しばらく
     * 残るが、目録の書き戻しはプログラムの終了時点で
     * 済ませるのが約束。パイプの EOF も終了時点で相手へ
     * 届く必要がある) */
    clear_fds(fd_tables[exec_depth]);
    vm_pages_release(exec_depth);  /* 子のページをプールへ返す */
    env_record_clear(exec_depth);  /* 子の envp 台帳も消す */
    exec_depth--;
    arch_user_ctx_set_ret(&exec_stack[exec_depth].ctx, result);
    arch_user_ctx_restore(frame, &exec_stack[exec_depth].ctx);
    vm_apply_pages(exec_depth);  /* 親の台帳をページ表へ戻す */
    proc_set_cwd(exec_stack[exec_depth].cwd);
    fd_table = fd_tables[exec_depth];  /* 親の fd テーブルに戻す */
}

/* exec の引数 (a1 で渡される空白区切りの文字列) の上限 */
#define EXEC_ARGS_MAX 512
#define EXEC_ARGC_MAX 16

/* --- 環境変数と argv 配列 (段0・段1、doc/env-design.md) -------
 * 入口 ABI は a0 = argc、a1 = argv、a2 = envp。起動 syscall
 * exec (8) / job_run (20) の a2 と、新設 exec_argv (26) /
 * job_run_argv (27) の a2 は envp 配列 (呼び出し元のメモリに
 * ある NULL 終端の char * 配列) で、意味は 3 通り:
 *   a2 = NULL     呼び出し元の起動時環境を引き継ぐ
 *   a2 = 空配列   空の環境で起動する
 *   a2 = 配列     その環境で起動する (明示渡しが正)
 * 引き継ぎのために各実行単位の envp の所在 (VA・要素数・
 * 合計バイト数) だけを台帳に記録し、文字列そのものの写しは
 * カーネルに持たない。NULL のときは台帳から読み直して子へ
 * 写す。setenv 等でプログラム側の表を変えた分は含まれない
 * (libc / Nish が現在の環境を明示的に渡す)。
 * 検証は厳しくし、重複名・不正な要素・上限超過・読めない
 * ポインタは黙って切り捨てず起動を -1 で失敗させる。
 * 上限は doc/syscalls.md が正本: 環境は要素 64、合計 4096
 * バイト (NUL 込み)、1 要素 1024 バイト (NUL 込み)、名前は
 * [A-Za-z_][A-Za-z0-9_]*。argv 配列は要素 32、合計 4096
 * バイト (NUL 込み)、1 要素 1024 バイト (NUL 込み)。
 * 初期スタック 16KiB に対して argv + envp の文字列と両配列で
 * 最大約 8.8KiB で、残りがプログラムの初期スタックになる
 * (不足分は従来どおり fault で伸びる)。
 * 読み取り先の作業領域は静的確保にする。起動 syscall の
 * 処理中に別の起動が割り込むことは無く (子が走る前に子の
 * スタックへ写し終える)、入れ子の exec では親の分は既に
 * 子のスタックと台帳へ移っているので、使い回してよい。
 * 大きな局所変数でカーネルスタックを踏まないためでもある */
#define ENV_MAX_COUNT 64
#define ENV_MAX_TOTAL 4096
#define ENV_MAX_ELEM 1024
#define ARGV_ARRAY_MAX_COUNT 32
#define ARGV_ARRAY_MAX_TOTAL 4096
#define ARGV_ARRAY_MAX_ELEM 1024

static char env_scratch[ENV_MAX_TOTAL];
static const char *env_scratch_tokens[ENV_MAX_COUNT];
static int env_scratch_count;
static int env_scratch_total;
static char argv_scratch[ARGV_ARRAY_MAX_TOTAL];
static const char *argv_scratch_tokens[ARGV_ARRAY_MAX_COUNT];

/* 実行単位ごとの envp 所在の台帳 (段番号で引く。前面は
 * exec の段、ジョブはジョブの段) */
static struct {
    uint64_t va;   /* envp 配列の仮想アドレス (0 = 記録なし) */
    int count;     /* 要素数 */
    int total;     /* 文字列の合計バイト数 (NUL 込み) */
} env_records[VM_LEVELS];

static void env_record_set(int level, uint64_t va)
{
    env_records[level].va = va;
    env_records[level].count = env_scratch_count;
    env_records[level].total = env_scratch_total;
}

static void env_record_clear(int level)
{
    env_records[level].va = 0;
    env_records[level].count = 0;
    env_records[level].total = 0;
}

/* 根のプログラムの envp 所在を記録する。kernel.c の
 * start_user_named が user_launch の直前に呼ぶ */
void trap_fg_root_env(uint64_t envp_va, int count, int total)
{
    env_records[0].va = envp_va;
    env_records[0].count = count;
    env_records[0].total = total;
}

/* copy_user_ptr / copy_user_string_strict は uaccess.h へ分離済み */

static int env_name_start(char c)
{
    return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
           c == '_';
}

static int env_name_char(char c)
{
    return env_name_start(c) || (c >= '0' && c <= '9');
}

/* NAME=value の名前部分の長さを返す。形が不正なら -1 */
static int env_name_len(const char *s)
{
    int i;
    if (!env_name_start(s[0])) {
        return -1;
    }
    for (i = 1; env_name_char(s[i]); i++) {
    }
    if (s[i] != '=') {
        return -1;
    }
    return i;
}

/* envp 配列 (va) を検証しながら env_scratch へ読み込む。
 * expected >= 0 なら要素数は台帳の記録どおり expected 個
 * (NULL 引き継ぎで、自分のスタック上の配列を読み直す形)、
 * expected < 0 なら NULL 終端まで数える (明示渡し)。
 * 成功 0、不正・上限超過・読めないポインタは -1 */
static int parse_env_array(uint64_t va, int expected)
{
    int count = 0;
    int total = 0;

    for (;;) {
        uint64_t ptr;
        int len, nlen, limit, i;

        if (expected >= 0 && count >= expected) {
            break;
        }
        if (uaccess_copy_ptr(va + (uint64_t)count * 8, &ptr) != 0) {
            return -1;
        }
        if (ptr == 0) {
            if (expected >= 0) {
                return -1;  /* 台帳の要素数より先に NULL */
            }
            break;
        }
        if (count >= ENV_MAX_COUNT) {
            return -1;
        }
        limit = ENV_MAX_TOTAL - total;
        if (limit > ENV_MAX_ELEM) {
            limit = ENV_MAX_ELEM;
        }
        if (limit <= 0 ||
            uaccess_copy_string_strict(ptr, env_scratch + total,
                                    limit, &len) != 0) {
            return -1;
        }
        nlen = env_name_len(env_scratch + total);
        if (nlen < 0) {
            return -1;
        }
        /* 重複名は後勝ちで畳まず失敗させる (半分だけ渡る
         * 形が一番分かりにくいため。Nish / libc 側では
         * 常に重複なしに保つ) */
        for (i = 0; i < count; i++) {
            const char *prev = env_scratch_tokens[i];
            int plen = env_name_len(prev);
            int j;
            if (plen != nlen) {
                continue;
            }
            for (j = 0; j < nlen; j++) {
                if (prev[j] != env_scratch[total + j]) {
                    break;
                }
            }
            if (j == nlen) {
                return -1;
            }
        }
        env_scratch_tokens[count] = env_scratch + total;
        count++;
        total += len;
    }
    env_scratch_count = count;
    env_scratch_total = total;
    return 0;
}

/* 起動 syscall の a2 (envp) を解釈して env_scratch へ。
 * 呼び出し元は前面プログラムだけ (exec / job_run とも
 * cur_runner == 0 のときだけ通る) なので、引き継ぎ元は
 * 前面の今の段 exec_depth の台帳である */
static int parse_env_arg(uint64_t a2)
{
    if (a2 != 0) {
        return parse_env_array(a2, -1);
    }
    if (env_records[exec_depth].va == 0) {
        env_scratch_count = 0;  /* 記録が無ければ空の環境 */
        env_scratch_total = 0;
        return 0;
    }
    return parse_env_array(env_records[exec_depth].va,
                           env_records[exec_depth].count);
}

/* argv 配列 (exec_argv / job_run_argv の a1) を検証しながら
 * argv_scratch へ読み込む。a1 = NULL と空配列は、従来の
 * 文字列形式で引数が無い場合と同じく argv[0] = プログラム名
 * に落とす。空文字列の要素はそのまま 1 要素として渡す
 * (Nish の展開結果を再分割しないため)。成功 0、失敗 -1 */
static int parse_argv_array(uint64_t va, const char *name,
                            const char **tokens, int *argc_out)
{
    int count = 0;
    int total = 0;

    if (va == 0) {
        tokens[0] = name;
        *argc_out = 1;
        return 0;
    }
    for (;;) {
        uint64_t ptr;
        int len, limit;

        if (uaccess_copy_ptr(va + (uint64_t)count * 8, &ptr) != 0) {
            return -1;
        }
        if (ptr == 0) {
            break;
        }
        if (count >= ARGV_ARRAY_MAX_COUNT) {
            return -1;
        }
        limit = ARGV_ARRAY_MAX_TOTAL - total;
        if (limit > ARGV_ARRAY_MAX_ELEM) {
            limit = ARGV_ARRAY_MAX_ELEM;
        }
        if (limit <= 0 ||
            uaccess_copy_string_strict(ptr, argv_scratch + total,
                                    limit, &len) != 0) {
            return -1;
        }
        argv_scratch_tokens[count] = argv_scratch + total;
        tokens[count] = argv_scratch_tokens[count];
        count++;
        total += len;
    }
    if (count == 0) {
        tokens[0] = name;
        count = 1;
    }
    *argc_out = count;
    return 0;
}

/* 従来の空白区切り引数文字列 (exec / job_run の a1) を割る。
 * 上限 (511 バイト、16 要素) と切り捨ての振る舞いは従来
 * どおりで、互換のため変えない。厳密な検証が要る経路は
 * argv 配列形式 (26 / 27) を使う */
static void parse_args_string(uint64_t a1, const char *name,
                              char *argsbuf, const char **tokens,
                              int *argc_out)
{
    int argc = 0;
    char *p;

    argsbuf[0] = '\0';
    if (a1 != 0 &&
        uaccess_copy_string(a1, argsbuf, EXEC_ARGS_MAX) != 0) {
        argsbuf[0] = '\0';
    }
    p = argsbuf;
    while (*p != '\0' && argc < EXEC_ARGC_MAX) {
        while (*p == ' ' || *p == '\t') {
            p++;
        }
        if (*p == '\0') {
            break;
        }
        tokens[argc++] = p;
        while (*p != '\0' && *p != ' ' && *p != '\t') {
            p++;
        }
        if (*p != '\0') {
            *p = '\0';
            p++;
        }
    }
    if (argc == 0) {
        tokens[0] = name;  /* 引数が無ければ argv[0] = 名前 */
        argc = 1;
    }
    *argc_out = argc;
}

/* 起動 syscall の引数 (argv と envp) をまとめて検証し、
 * カーネル側の作業領域へ読み込む。argv_form = 1 なら
 * a1 は argv 配列、0 なら空白区切り文字列。envp は
 * env_scratch へ入る。成功 0、失敗 -1 (起動しない) */
static int prepare_launch_args(struct arch_trap_frame *frame, int argv_form,
                               const char *name, char *argsbuf,
                               const char **tokens, int *argc_out)
{
    if (argv_form) {
        if (parse_argv_array(arch_tf_arg(frame, 1), name, tokens,
                             argc_out) != 0) {
            return -1;
        }
    } else {
        parse_args_string(arch_tf_arg(frame, 1), name, argsbuf, tokens,
                          argc_out);
    }
    return parse_env_arg(arch_tf_arg(frame, 2));
}


/* elf_load_src へ渡す読み口。相手によらず vnode の
 * 操作表の read を呼ぶ (VFS 骨格) */
static uint64_t vnode_read_adapter(void *file, uint64_t pos,
                                   unsigned char *dst, uint64_t n)
{
    struct vfs_vnode *vn = (struct vfs_vnode *)file;
    if (vn->mnt->ops->read == 0) {
        return 0;
    }
    return vn->mnt->ops->read(vn, pos, dst, n);
}

/* ファイルがどこかの段かジョブで開かれているか (exec と
 * unlink の点検用)。writable_only = 1 なら書き込み用だけ。
 * 実体はジョブの節に置く (ジョブの fd テーブルも見るため) */

/* 戻り値: 1 = sepc は処理済みなので進めない、0 = 通常どおり進める */
/* exec (8) と exec_argv (26) の共通本体。argv_form = 1 なら
 * a1 は argv 配列、0 なら従来の空白区切り文字列。どちらも
 * a2 は envp 配列 (NULL = 起動時環境の引き継ぎ) */
int uproc_do_exec(struct arch_trap_frame *frame, int argv_form)
{
    char name[PATH_MAX];
    char abs[PATH_MAX];
    char argsbuf[EXEC_ARGS_MAX];
    const char *tokens[ARGV_ARRAY_MAX_COUNT];
    int argc = 0;
    struct vfs_vnode vn;
    struct user_pages *up;
    uint64_t entry;
    int i;

    if (uaccess_copy_string(arch_tf_arg(frame, 0), name, sizeof(name)) != 0) {
        arch_tf_set_ret(frame, (uint64_t)-1);
        return 0;
    }
    if (exec_depth >= EXEC_MAX_DEPTH) {
        /* sanity 上限。これ以上は積み重ねない (仕様として
         * syscalls.md に明記)。戻り値の -1 だけでは理由が
         * 分からないので、ログに理由を残す (klog) */
        kputs("exec: denied, depth limit: ");
        kputs(name);
        kputc('\n');
        arch_tf_set_ret(frame, (uint64_t)-1);
        return 0;
    }
    if (resolve_path(name, abs) != 0) {
        arch_tf_set_ret(frame, (uint64_t)-1);
        return 0;
    }
    /* 引数 (a1) と環境 (a2) を親のメモリから検証して読む。
     * 不正な envp / argv 配列は、ファイルを引く前に -1 で
     * 弾く (半分だけ渡して起動しない) */
    if (prepare_launch_args(frame, argv_form, name, argsbuf,
                            tokens, &argc) != 0) {
        kputs("exec: bad argv/env: ");
        kputs(name);
        kputc('\n');
        arch_tf_set_ret(frame, (uint64_t)-1);
        return 0;
    }
    /* 相手によらず vnode で引く。実行ビットはモードの実物
     * (FAT は別名 .ELF から合成、kfs は inode の値)。
     * 書き込み用に開かれているファイルは、書き戻しが
     * close まで済んでいないので実行しない (決め事4) */
    if (vfs_lookup_abs(abs, &vn) != 0 || vn.type != VFS_TYPE_REG) {
        arch_tf_set_ret(frame, (uint64_t)-1);
        return 0;
    }
    if (!(vn.mode & FS_MODE_X)) {
        kputs("exec: not executable: ");
        kputs(name);
        kputc('\n');
        arch_tf_set_ret(frame, (uint64_t)-1);
        return 0;
    }
    if (file_is_open(&vn, 1)) {
        kputs("exec: file open for writing: ");
        kputs(name);
        kputc('\n');
        arch_tf_set_ret(frame, (uint64_t)-1);
        return 0;
    }
    /* 子の段の台帳へ ELF を読み、スタックの初期分 (16KB) を
     * 用意する。どちらか失敗したら、取ったページを返して
     * 起動失敗 (-1) にする */
    up = vm_pages(exec_depth + 1);
    vm_pages_release(exec_depth + 1);  /* 前の残りがあれば返す */
    entry = elf_load_src(&vn, vnode_read_adapter, up);
    if (entry == 0 || vm_stack_prepare(up, 16384) != 0) {
        /* 失敗の具体的な理由 (プール枯渇、ELF の形など) は
         * elf.c / vm.c 側がログに残す。ここでは対象だけ残す */
        kputs("exec: cannot load: ");
        kputs(name);
        kputc('\n');
        vm_pages_release(exec_depth + 1);
        arch_tf_set_ret(frame, (uint64_t)-1);
        return 0;
    }

    /* 親の状態を退避スタックへ積む (復帰時は exec の次命令から再開) */
    arch_user_ctx_save_syscall_next(&exec_stack[exec_depth].ctx, frame);
    /* cwd は子へ引き継ぐ (そのまま)。親の分は退避しておき、
     * 子が chdir しても resume_parent で戻す */
    {
        const char *cwd = proc_cwd();
        int i2 = 0;
        while (cwd[i2] != '\0' && i2 < PATH_MAX - 1) {
            exec_stack[exec_depth].cwd[i2] = cwd[i2];
            i2++;
        }
        exec_stack[exec_depth].cwd[i2] = '\0';
    }
    exec_charge_push(name);  /* 親の CPU を精算し、子の名前と
                              * CPU を新しい段に用意する */
    sig_inherit(exec_depth + 1, exec_depth);
    exec_depth++;
    /* 子は fd 0/1/2 を親から引き継ぎ、3 以降は空で始める。
     * 親のテーブルは親の段に残るので、子の終了後に親の fd が
     * そのまま使える (標準 fd の引き継ぎは stderr 設計 段1) */
    fd_table = fd_tables[exec_depth];
    clear_fds(fd_table);
    fd_inherit_std(fd_table, fd_tables[exec_depth - 1]);
    vm_apply_pages(exec_depth);  /* 子の台帳をページ表へ反映 */

    /* 引数と環境は子のスタック末尾に置く (台帳経由の書き込み
     * なのでページ表の切り替え前後どちらでもよい)。置けな
     * ければ積んだものを巻き戻して起動失敗にする */
    {
        uint64_t argv_va, envp_va;
        uint64_t sp = user_stack_setup_argv_env(
            up, argc, tokens, env_scratch_count,
            env_scratch_tokens, &argv_va, &envp_va);
        if (sp == 0) {
            /* 実質プール枯渇のときだけ到達する経路 */
            kputs("exec: cannot place argv/env: ");
            kputs(name);
            kputc('\n');
            resume_parent(frame, (uint64_t)-1);
            return 1;  /* sepc は resume_parent が親側に設定済み */
        }
        /* レジスタは汚れたまま渡さないようゼロにしておく。
         * 入口の約束どおり argc / argv / envp を渡し、
         * FPU も使える状態で始める。envp の所在は台帳へ記録し、
         * 子が a2 = NULL で孫を起動したときの引き継ぎ元にする */
        arch_tf_setup_entry(frame, entry, sp, (uint64_t)argc,
                            argv_va, envp_va);
        env_record_set(exec_depth, envp_va);
    }
    /* 前面の窓のタイトルを実行したプログラム名へ
     * (画面表示 段B。do_exec は前面からしか呼ばれない。
     * 戻っても戻さない割り切り) */
    gfx_fg_title(name);
    return 1;
}

/* --- ジョブ (スケジューラ段3、doc/jobs-design.md) -------------------
 * exec の「親が凍結する」モデルを広げ、ユーザープログラムを
 * バックグラウンドのジョブとして常駐・並行実行させる仕組み。
 *
 * 「走者 (runner)」が単位: 前面の走者 1 つ (根のプログラムと
 * exec の段の流れ。番号 0) と、ジョブの走者 最大 JOB_MAX 本
 * (番号 1〜JOB_MAX = ジョブ番号)。同時に CPU を使うのは
 * 1 つだけで、切り替えはトラップの区切りでだけ起きる:
 *   - タイマ割り込み (ユーザーモードから): ラウンドロビン
 *   - getc: 持ち主の待ちでジョブへ / bg ジョブは停止
 *   - ジョブの exit / フォルト: 次の走者へ (待つ前面がいれば
 *     ステータスを渡して起こす)
 *   - job_wait: 前面が待ちに入り、対象に番が回る
 * 各ジョブはページ台帳・fd テーブル・cwd を専用に持ち、
 * 切り替えでは相手のものを差し替える (resume_parent の
 * 一般化)。前面の走者にも、ジョブへ番を渡している間の
 * 文脈の退避場所 (fg_save) を 1 組持つ。
 * exec_depth は前面の走者の中だけの話で、ジョブが走って
 * いる間は値が残っているだけで参照されない (syscall の
 * 振り分けは cur_runner で行う)。 */

#define JOB_FREE 0
#define JOB_RUNNING 1  /* 実行可能 (走っている最中も含む) */
#define JOB_STOPPED 2  /* 入力待ちで停止 (bg の getc) */
#define JOB_DONE 3     /* 終わった (回収待ち、status が有効) */
#define JOB_SLEEPING 4 /* sleep_ms で寝ている (sleep_until まで) */
#define JOB_PIPE_WAIT 5 /* パイプの読み書き待ち (pipe_wait の実体) */
#define JOB_LOCK_WAIT 6 /* flock のロック待ち (lock_wait の実体番号) */

struct job_slot {
    struct arch_user_ctx ctx; /* 退避したレジスタ・PC・ユーザー sp */
    uint64_t status;      /* JOB_DONE のときの終了ステータス */
    int pid;              /* プロセス ID (上限で一周し、空きを再利用) */
    int ppid;             /* 起動した前面プログラムの PID */
    int state;
    char name[32];        /* jobs 表示用 (起動時に渡された名前) */
    char cwd[PATH_MAX];
    uint64_t cpu;         /* 使った CPU 時間の積算 (time CSR の刻み) */
    uint64_t sleep_until; /* JOB_SLEEPING の起床時刻 (time CSR) */
    int pipe_wait;        /* JOB_PIPE_WAIT のパイプ実体番号 (-1 = なし) */
    int pipe_wait_write;  /* 1 = 書き待ち、0 = 読み待ち */
    int lock_wait;        /* JOB_LOCK_WAIT のファイル実体番号 (-1 = なし) */
};

static struct job_slot jobs[JOB_MAX];

/* 前面の走者の退避場所。valid は「退避中」を表し、その間は
 * ジョブのどれかが走っている。blocked は job_wait で
 * 待っている状態で、wait_job のジョブが終わるまで前面は
 * 実行可能にならない */
static struct {
    struct arch_user_ctx ctx;
    char cwd[PATH_MAX];
    int valid;
    int blocked;
    int wait_job;  /* 待ち対象のジョブ番号 (0 = なし) */
    int sleeping;  /* sleep_ms で寝ている */
    uint64_t sleep_until; /* 前面の起床時刻 (time CSR) */
    int pipe_wait;        /* パイプ待ちの実体番号 (-1 = なし) */
    int pipe_wait_write;  /* 1 = 書き待ち、0 = 読み待ち */
    int lock_wait;        /* ロック待ちのファイル実体番号 (-1 = なし) */
} fg_save = { .pipe_wait = -1, .lock_wait = -1 };

static int cur_runner = 0;     /* 今走っている走者 (0 = 前面) */

/* 今走っているプログラムの段 (vm.h の台帳番号)。
 * 前面は exec の深さ、ジョブはジョブの段。表示の
 * 持ち主 (fb_claim 70) の区別に使う。走者番号だけでは
 * 前面の親 (シェル) と子 (wm) を取り違えるため */
static int cur_level(void)
{
    return cur_runner == 0 ? exec_depth
                           : JOB_LEVEL_BASE + cur_runner - 1;
}

/* --- 走者の CPU 時間と名前 (top の材料) ------------------------------
 * 走者が切り替わる地点 (restore_runner、exec の段の出入り)
 * で、前回の精算からの分を今の走者へ足す。前面は exec の
 * 段ごとに名前と CPU を持つ (段 0 = 根のプログラム)。
 * 前面が getc の待ちに入っている間と、止まっている
 * ジョブの分は数えない (待機は CPU 使用ではない) */
/* 前面の段ごとの表示名。根 (段 0) は起動したプログラムの
 * 名前を trap_fg_root_name で受け取る (旧実装は "nish"
 * 決め打ちで、段4 で getty が根になってから実態とずれた) */
static char fg_name[EXEC_MAX_DEPTH + 1][32];
static uint64_t fg_cpu[EXEC_MAX_DEPTH + 1];

/* --- PID (doc/fork-design.md 段0の先行分) --------------------------
 * 実行単位 (前面の exec の各段とジョブ) ごとに PID を
 * 割り当てる。最初に起動する根のプログラム (通常は
 * getty) が PID 1 になる。番号は順に増え、上限
 * KOSABA_PID_MAX に達したら 1 へ戻って空いている
 * 番号を探す (使用中の PID は飛ばすので、常駐や
 * 前面の祖先と衝突しない。終わった番号は一周後に
 * 再利用される)。上限の既定値は BSD 系 (OpenBSD /
 * FreeBSD の sys/sys/proc.h の PID_MAX) と同じ 99999
 * で、ビルド時の環境変数 KOSABA_PID_MAX で変えられる
 * (build.sh が -DKOSABA_PID_MAX=... で渡す)。起動時
 * パラメータの仕組みは現行カーネルに無いので、当面は
 * ビルド時パラメータだけである。親 PID (ppid) は
 * exec の親・job_run の起動元の PID で、根は 0。
 * fork 自体は次段で、ここでは番号と対象指定だけを
 * 先に入れる */
#ifndef KOSABA_PID_MAX
#define KOSABA_PID_MAX 99999
#endif
/* 同時に存在しうる実行単位は前面の全段
 * (EXEC_MAX_DEPTH + 1) とジョブ (JOB_MAX) の合計まで
 * なので、上限がそれ以下だと空きが無くなりうる。
 * 余裕を見て 32 未満はビルド時に弾く */
#if KOSABA_PID_MAX < 32
#error "KOSABA_PID_MAX must be at least 32"
#endif
static int fg_pid[EXEC_MAX_DEPTH + 1];
static int fg_ppid[EXEC_MAX_DEPTH + 1];
static int next_pid = 1;

/* その PID が今使われているか (前面の全段と、回収待ちを
 * 含むジョブ。終わって消えた段・枠の pid は 0 に
 * 戻してあるので当たらない) */
static int pid_in_use(int pid)
{
    int i;
    for (i = 0; i <= EXEC_MAX_DEPTH; i++) {
        if (fg_pid[i] == pid) {
            return 1;
        }
    }
    for (i = 0; i < JOB_MAX; i++) {
        if (jobs[i].state != JOB_FREE && jobs[i].pid == pid) {
            return 1;
        }
    }
    return 0;
}

static int pid_alloc(void)
{
    int pid = next_pid;
    while (pid_in_use(pid)) {
        pid = pid >= KOSABA_PID_MAX ? 1 : pid + 1;
    }
    next_pid = pid >= KOSABA_PID_MAX ? 1 : pid + 1;
    return pid;
}

/* 今走っている実行単位の PID / 親 PID */
int uproc_cur_pid(void)
{
    return cur_runner == 0 ? fg_pid[exec_depth]
                           : jobs[cur_runner - 1].pid;
}

int uproc_cur_ppid(void)
{
    return cur_runner == 0 ? fg_ppid[exec_depth]
                           : jobs[cur_runner - 1].ppid;
}
static uint64_t runner_charge_last;
static int runner_charge_started;

static void copy_str(char *dst, const char *src, int max);

static void charge_runner(void)
{
    uint64_t now = arch_time_raw();
    if (!runner_charge_started) {
        runner_charge_started = 1;
        runner_charge_last = now;
        return;
    }
    if (cur_runner == 0) {
        if (!fg_getc_wait && !fg_save.blocked && !fg_save.sleeping &&
            fg_save.pipe_wait < 0 &&
            fg_save.lock_wait < 0) {
            fg_cpu[exec_depth] += now - runner_charge_last;
        }
    } else {
        struct job_slot *j = &jobs[cur_runner - 1];
        if (j->state == JOB_RUNNING) {
            j->cpu += now - runner_charge_last;
        }
    }
    runner_charge_last = now;
}

/* パスの最後の要素だけを取り出す (表示用の名前) */
static const char *base_name(const char *path)
{
    const char *b = path;
    const char *p;
    for (p = path; *p != '\0'; p++) {
        if (*p == '/') {
            b = p + 1;
        }
    }
    return b;
}

/* 根のプログラム (カーネルが直接起動する前面) の表示名を
 * 記録する。kernel.c の start_user_named が user_launch の
 * 直前に呼ぶ (ps の run 0 行が実態の名前で出るように) */
void trap_fg_root_name(const char *name)
{
    copy_str(fg_name[0], base_name(name), sizeof(fg_name[0]));
    fg_pid[0] = pid_alloc();  /* 最初の根 (getty) が PID 1 */
    fg_ppid[0] = 0;
    fg_cpu[0] = 0;
}

/* バッファへの追記ヘルパ (SYS_TASKS の走者行用) */
static int buf_put_ch(char *buf, int n, int max, char c)
{
    if (n < max) {
        buf[n++] = c;
    }
    return n;
}

static int buf_puts(char *buf, int n, int max, const char *s)
{
    while (*s != '\0') {
        n = buf_put_ch(buf, n, max, *s++);
    }
    return n;
}

static int buf_put_dec(char *buf, int n, int max, uint64_t v)
{
    char rev[20];
    int m = 0;
    if (v == 0) {
        rev[m++] = '0';
    }
    while (v > 0) {
        rev[m++] = (char)('0' + (v % 10));
        v /= 10;
    }
    while (m > 0) {
        n = buf_put_ch(buf, n, max, rev[--m]);
    }
    return n;
}

/* 走者の行をタスク一覧の後ろへ足す (SYS_TASKS から)。
 * 形は "pid N: 名前 状態 cpu=ミリ秒 ppid=M" で、前面は
 * exec の全段 (根から最深まで。最深以外は親として
 * 凍結中なので waiting)、ジョブは末尾に job=K を付ける */
int uproc_tasks_append_runners(char *buf, int n, int max)
{
    int r, d;
    for (d = 0; d <= exec_depth; d++) {
        n = buf_puts(buf, n, max, "pid ");
        n = buf_put_dec(buf, n, max, (uint64_t)fg_pid[d]);
        n = buf_puts(buf, n, max, ": ");
        n = buf_puts(buf, n, max, fg_name[d]);
        n = buf_put_ch(buf, n, max, ' ');
        n = buf_puts(buf, n, max,
                     d < exec_depth ? "waiting" :
                     fg_save.blocked ? "waiting" :
                     fg_save.sleeping ? "sleeping" :
                     fg_save.pipe_wait >= 0 ? "pipe" :
                     fg_save.lock_wait >= 0 ? "lock" :
                     fg_getc_wait ? "input" : "running");
        n = buf_puts(buf, n, max, " cpu=");
        n = buf_put_dec(buf, n, max,
                        fg_cpu[d] / (arch_time_freq() / 1000));
        n = buf_puts(buf, n, max, " ppid=");
        n = buf_put_dec(buf, n, max, (uint64_t)fg_ppid[d]);
        n = buf_put_ch(buf, n, max, '\n');
    }
    for (r = 1; r <= JOB_MAX; r++) {
        struct job_slot *j = &jobs[r - 1];
        if (j->state == JOB_FREE) {
            continue;
        }
        n = buf_puts(buf, n, max, "pid ");
        n = buf_put_dec(buf, n, max, (uint64_t)j->pid);
        n = buf_puts(buf, n, max, ": ");
        n = buf_puts(buf, n, max, j->name);
        n = buf_put_ch(buf, n, max, ' ');
        n = buf_puts(buf, n, max,
                     j->state == JOB_RUNNING ? "running" :
                     j->state == JOB_STOPPED ? "stopped" :
                     j->state == JOB_SLEEPING ? "sleeping" :
                     j->state == JOB_PIPE_WAIT ? "pipe" :
                     j->state == JOB_LOCK_WAIT ? "lock" : "done");
        n = buf_puts(buf, n, max, " cpu=");
        n = buf_put_dec(buf, n, max, j->cpu / (arch_time_freq() / 1000));
        n = buf_puts(buf, n, max, " ppid=");
        n = buf_put_dec(buf, n, max, (uint64_t)j->ppid);
        n = buf_puts(buf, n, max, " job=");
        n = buf_put_dec(buf, n, max, (uint64_t)r);
        n = buf_put_ch(buf, n, max, '\n');
    }
    return n;
}

/* exec の段の出入り (do_exec / resume_parent から)。
 * push: 親の分を精算し、新しい段の名前と CPU を用意する。
 * pop: 子の分を精算する (名前と CPU は段に残るが、次に
 * その段へ入るとき push で用意し直す) */
static void exec_charge_push(const char *path)
{
    charge_runner();
    copy_str(fg_name[exec_depth + 1], base_name(path),
             sizeof(fg_name[0]));
    fg_cpu[exec_depth + 1] = 0;
    fg_pid[exec_depth + 1] = pid_alloc();
    fg_ppid[exec_depth + 1] = fg_pid[exec_depth];
}

static void exec_charge_pop(void)
{
    charge_runner();
    fg_pid[exec_depth] = 0;  /* 終わった子の PID は消す */
    fg_ppid[exec_depth] = 0;
}

/* 文字列を固定長バッファへ写す (末尾は必ず NUL) */
static void copy_str(char *dst, const char *src, int max)
{
    int i = 0;
    while (src[i] != '\0' && i < max - 1) {
        dst[i] = src[i];
        i++;
    }
    dst[i] = '\0';
}

/* 今の走者の文脈 (レジスタ・PC・ユーザー sp・cwd) を
 * その走者の退避場所へ保存する。mode:
 *   0 = 割り込みで中断した現在位置そのまま (ラウンドロビン用)
 *   1 = syscall 再実行位置 (ブロック待ち用)
 *   2 = 割り込み・syscall 待ちのどちらでも続行できる位置 (先取り用) */
static void save_runner_mode(struct arch_trap_frame *frame, int mode)
{
    struct arch_user_ctx *dst;
    if (cur_runner == 0) {
        dst = &fg_save.ctx;
        copy_str(fg_save.cwd, proc_cwd(), PATH_MAX);
        fg_save.valid = 1;
    } else {
        struct job_slot *j = &jobs[cur_runner - 1];
        dst = &j->ctx;
        copy_str(j->cwd, proc_cwd(), PATH_MAX);
    }
    if (mode == 0) {
        arch_user_ctx_save(dst, frame);
    } else if (mode == 1) {
        arch_user_ctx_save_syscall_retry(dst, frame);
    } else {
        arch_user_ctx_save_preempt(dst, frame);
    }
}

static void save_runner_interrupt(struct arch_trap_frame *frame)
{
    save_runner_mode(frame, 0);
}

static void save_runner_syscall_retry(struct arch_trap_frame *frame)
{
    save_runner_mode(frame, 1);
}

static void save_runner_preempt(struct arch_trap_frame *frame)
{
    save_runner_mode(frame, 2);
}

/* 走者 runner の退避済み文脈を今のトラップの frame へ戻し、
 * ページ台帳・fd テーブル・cwd をその走者のものに切り替える。
 * この後のトラップ復帰で、その走者の続きが走る */
static void restore_runner(struct arch_trap_frame *frame, int runner)
{
    charge_runner();  /* 切り替わる前に今の走者へ精算する */
    if (runner == 0) {
        arch_user_ctx_restore(frame, &fg_save.ctx);
        proc_set_cwd(fg_save.cwd);
        fg_save.valid = 0;
        fd_table = fd_tables[exec_depth];  /* 前面の今の段の表 */
        vm_apply_pages(exec_depth);
    } else {
        struct job_slot *j = &jobs[runner - 1];
        int level = JOB_LEVEL_BASE + (runner - 1);
        if (j->state == JOB_SLEEPING) {
            j->state = JOB_RUNNING;  /* 寝ていたジョブの再開 */
        }
        arch_user_ctx_restore(frame, &j->ctx);
        proc_set_cwd(j->cwd);
        fd_table = fd_tables[level];
        vm_apply_pages(level);
    }
    cur_runner = runner;
}

/* 走者が「実行可能」か。前面は job_wait で待っている間だけ
 * 実行可能でない。ジョブは RUNNING のときだけ */
static int runner_runnable(int r)
{
    if (r == 0) {
        if (fg_save.blocked || fg_save.pipe_wait >= 0 ||
            fg_save.lock_wait >= 0) {
            return 0;
        }
        /* 寝ている前面は、起床時刻を過ぎたら実行可能に戻る */
        return !fg_save.sleeping || arch_time_raw() >= fg_save.sleep_until;
    }
    if (jobs[r - 1].state == JOB_SLEEPING) {
        return arch_time_raw() >= jobs[r - 1].sleep_until;
    }
    return jobs[r - 1].state == JOB_RUNNING;
}

/* ラウンドロビン: 今の走者の次から順に実行可能な走者を探す。
 * 誰もいなければ今の走者を返す */
static int pick_next_runner(void)
{
    int k, r;
    for (k = 1; k <= JOB_MAX; k++) {
        r = (cur_runner + k) % (JOB_MAX + 1);
        if (runner_runnable(r)) {
            return r;
        }
    }
    return cur_runner;
}

/* パイプ待ちの走者を起こす (pipe_ref_dec と読み書きの
 * 完了から呼ぶ)。該当する待ち全員を起こしてよい。最初に
 * 走った者が条件を消費し、他は syscall のやり直しで
 * 待ち直す。公平さの保証は当面しない */
void pipe_wake(int idx, int for_write)
{
    int i;
    if (fg_save.pipe_wait == idx &&
        fg_save.pipe_wait_write == for_write) {
        fg_save.pipe_wait = -1;
    }
    for (i = 0; i < JOB_MAX; i++) {
        struct job_slot *j = &jobs[i];
        if (j->state == JOB_PIPE_WAIT && j->pipe_wait == idx &&
            j->pipe_wait_write == for_write) {
            j->pipe_wait = -1;
            j->state = JOB_RUNNING;
        }
    }
}

/* ロック解放で待ち手を起こす (lock_release_ofd と
 * 降格変換から呼ぶ)。該当する待ち全員を起こして
 * よい。最初に走った者が取り、他は syscall の
 * やり直しで待ち直す (パイプ待ちと同じ割り切りで、
 * 公平さは約束しない) */
void lock_wake_entity(int ent_index)
{
    int i;
    if (fg_save.lock_wait == ent_index) {
        fg_save.lock_wait = -1;
    }
    for (i = 0; i < JOB_MAX; i++) {
        struct job_slot *j = &jobs[i];
        if (j->state == JOB_LOCK_WAIT &&
            j->lock_wait == ent_index) {
            j->lock_wait = -1;
            j->state = JOB_RUNNING;
        }
    }
}

/* 生きているジョブ (FREE でないスロット) があるか */
static int jobs_any_active(void)
{
    int i;
    for (i = 0; i < JOB_MAX; i++) {
        if (jobs[i].state != JOB_FREE) {
            return 1;
        }
    }
    return 0;
}

/* 指定した走者を除いて、生きているジョブがあるか。
 * セーバーの環境判定用: 帯の窓の持ち主 (時計) は常駐
 * ジョブなので、数に入れるとセーバーが永遠に起きない */
/* セーバーの判定用: 常駐の基盤ジョブを除いて、通常の
 * ジョブが 1 つでも居るか。基盤ジョブは getty が Nish
 * より先に起こすもの (帯の窓の持ち主 = 時計と、LCD 側の
 * 端末エミュレータ vtcon) で、居ること自体は「人が
 * 使っている」合図にならない。基盤が増えたらここに足す */
static int jobs_any_active_except_residents(void)
{
    int i;
    int strip = gfx_strip_runner();
    for (i = 0; i < JOB_MAX; i++) {
        if (jobs[i].state == JOB_FREE) {
            continue;
        }
        if (strip >= 1 && i == strip - 1) {
            continue;
        }
        if (str_eq(jobs[i].name, "/sbin/vtcon")) {
            continue;
        }
        return 1;
    }
    return 0;
}

/* スクリーンセーバー (saver.c) への走者状態の公開
 * (doc/screensaver-design.md の段2 の定義)。前面が
 * シェルの入力待ちとは「持ち主が前面で、前面の段が
 * 根 (exec_depth == 0) で、その根が getc の待ちの中に
 * いる」こと。子プログラムの入力待ちは数に入らない */
int trap_saver_env(void)
{
    int env = 0;
    if (jobs_any_active_except_residents()) {
        env |= TRAP_SAVER_JOBS_PRESENT;
    }
    if (console_owner == 0 && cur_runner == 0 && exec_depth == 0 &&
        fg_getc_wait) {
        env |= TRAP_SAVER_FG_SHELL_WAIT;
    }
    return env;
}

/* タイマ割り込みからのラウンドロビン (trap_handler が
 * ユーザーモードからの割り込みで呼ぶ)。ジョブが 1 つも
 * 無ければ従来の挙動と完全に同じ (何もしない) */
static void job_round_robin(struct arch_trap_frame *frame)
{
    int next;
    if (!jobs_any_active()) {
        return;
    }
    next = pick_next_runner();
    if (next != cur_runner) {
        save_runner_interrupt(frame);
        restore_runner(frame, next);
    }
}

/* 符号つき 10 進をログ専用で残す (終了ステータスは
 * -2 もありうる)。ジョブの終了は普段の画面には出さず、
 * dmesg で追える形にする。前面やパイプラインの結果表示は
 * Nish が持ち、-v のときだけ各段の終了も出す */
static void lkput_sdec(uint64_t v)
{
    int64_t sv = (int64_t)v;
    if (sv < 0) {
        lkputc('-');
        lkput_dec((uint64_t)(-sv));
    } else {
        lkput_dec(v);
    }
}

/* ジョブを終わらせる共通処理 (exit / フォルト / シグナル)。
 * ページを返し、fd を締めて、ログに 1 行残す。job_wait で
 * 待っている前面がいれば、ステータスを渡して前面を起こし、
 * スロットは回収済み (FREE) にする。いなければ done として
 * 残す。戻り値: 1 = frame に次の走者の文脈が入っている
 * (呼び出し側はそのままトラップから戻る)、0 = frame は
 * 呼び出し側のまま (他ジョブの後始末だけした) */
static int terminate_job(struct arch_trap_frame *frame, int jobno,
                         uint64_t status)
{
    struct job_slot *j = &jobs[jobno - 1];
    int level = JOB_LEVEL_BASE + (jobno - 1);

    sig_level_cleanup(level, jobno);
    gfx_fb_release_level(level);  /* 表示の持ち主なら返す (WM 段2) */
    gfx_window_done(jobno);  /* ジョブの窓を終了の見た目に (段B) */

    clear_fds(fd_tables[level]);  /* SD 書き込みの締めも含む */
    vm_pages_release(level);
    env_record_clear(level);
    lkputs("job: done ");
    lkputs(j->name);
    lkputs(" status=");
    lkput_sdec(status);
    lkputc('\n');
    j->pipe_wait = -1;
    j->lock_wait = -1;
    j->sleep_until = 0;

    if (fg_save.blocked && fg_save.wait_job == jobno) {
        j->state = JOB_FREE;
        arch_user_ctx_finish_syscall(&fg_save.ctx, status);
        fg_save.blocked = 0;
        fg_save.wait_job = 0;
        console_owner = 0;
        gfx_window_close(jobno);  /* 回収まで済んだので窓も消す */
        gfx_set_focus(0);         /* フォーカスは前面へ戻る */
        if (cur_runner != 0) {
            if (cur_runner != jobno) {
                save_runner_preempt(frame);
            }
            restore_runner(frame, 0);
            return 1;
        }
        return 0;
    }
    j->state = JOB_DONE;
    j->status = status;
    if (console_owner == jobno) {
        console_owner = 0;
    }
    if (cur_runner == jobno) {
        int next = pick_next_runner();
        if (next == jobno) {
            /* 起こせる相手が本当にいない場合の保険
             * (通常は待つ前面か対象ジョブが必ず実行可能) */
            next = 0;
        }
        restore_runner(frame, next);
        return 1;
    }
    return 0;
}

/* 今走っているジョブを終わらせる (exit / フォルト共通) */
static void job_finish(struct arch_trap_frame *frame, uint64_t status)
{
    terminate_job(frame, cur_runner, status);
}

/* 全ジョブを終わらせる (根のプログラムの終了 / フォルト時)。
 * ジョブはシェルのセッションと運命を共にする */
static void jobs_kill_all(void)
{
    int i;
    for (i = 0; i < JOB_MAX; i++) {
        if (jobs[i].state != JOB_FREE) {
            int level = JOB_LEVEL_BASE + i;
            sig_level_cleanup(level, i + 1);
            gfx_fb_release_level(level);  /* 表示の持ち主なら返す */
            clear_fds(fd_tables[level]);
            vm_pages_release(level);
            env_record_clear(level);
            jobs[i].state = JOB_FREE;
            gfx_window_close(i + 1);  /* ジョブの窓も消す (段B) */
        }
    }
    fg_save.valid = 0;
    fg_save.blocked = 0;
    fg_save.wait_job = 0;
    fg_save.sleeping = 0;
    fg_save.sleep_until = 0;
    fg_save.pipe_wait = -1;
    fg_save.lock_wait = -1;
    cur_runner = 0;
    console_reset_session();
    gfx_set_focus(0);
    /* 走者の CPU と名前もセッションごとに戻す */
    for (i = 0; i <= EXEC_MAX_DEPTH; i++) {
        fg_cpu[i] = 0;
        fg_name[i][0] = '\0';
        fg_pid[i] = 0;
        fg_ppid[i] = 0;
    }
    for (i = 0; i < JOB_MAX; i++) {
        jobs[i].pid = 0;
        jobs[i].ppid = 0;
    }
    runner_charge_started = 0;
}

/* job_run (20) と job_run_argv (27): プログラムをジョブ
 * として起動する。do_exec と同じ約束 (argv_form で a1 の
 * 形が変わり、a2 は envp) で、違うのは親を凍らせるのでは
 * なく、文脈を用意して RUNNING にするだけなこと。
 * 実際の開始は次の切り替えのタイミング */
void uproc_do_job_run(struct arch_trap_frame *frame, int argv_form)
{
    char name[PATH_MAX];
    char abs[PATH_MAX];
    char argsbuf[EXEC_ARGS_MAX];
    const char *tokens[ARGV_ARRAY_MAX_COUNT];
    int argc = 0;
    struct vfs_vnode vn;
    int i, slot = -1;

    if (uaccess_copy_string(arch_tf_arg(frame, 0), name, sizeof(name)) != 0 ||
        resolve_path(name, abs) != 0) {
        arch_tf_set_ret(frame, (uint64_t)-1);
        return;
    }
    /* 引数 (a1) と環境 (a2) の検証は do_exec と同じ */
    if (prepare_launch_args(frame, argv_form, name, argsbuf,
                            tokens, &argc) != 0) {
        kputs("job: bad argv/env: ");
        kputs(name);
        kputc('\n');
        arch_tf_set_ret(frame, (uint64_t)-1);
        return;
    }
    if (vfs_lookup_abs(abs, &vn) != 0 || vn.type != VFS_TYPE_REG ||
        !(vn.mode & FS_MODE_X) || file_is_open(&vn, 1)) {
        arch_tf_set_ret(frame, (uint64_t)-1);
        return;
    }
    for (i = 0; i < JOB_MAX; i++) {
        if (jobs[i].state == JOB_FREE) {
            slot = i;
            break;
        }
    }
    if (slot < 0) {
        kputs("job: table full: ");
        kputs(name);
        kputc('\n');
        arch_tf_set_ret(frame, (uint64_t)-1);
        return;
    }
    {
        int level = JOB_LEVEL_BASE + slot;
        struct user_pages *up = vm_pages(level);
        struct job_slot *j = &jobs[slot];
        uint64_t entry, argv_va, envp_va, sp;

        vm_pages_release(level);  /* 前の残りがあれば返す */
        entry = elf_load_src(&vn, vnode_read_adapter, up);
        if (entry == 0 || vm_stack_prepare(up, 16384) != 0) {
            kputs("job: cannot load: ");
            kputs(name);
            kputc('\n');
            vm_pages_release(level);
            arch_tf_set_ret(frame, (uint64_t)-1);
            return;
        }
        sp = user_stack_setup_argv_env(up, argc, tokens,
                                       env_scratch_count,
                                       env_scratch_tokens,
                                       &argv_va, &envp_va);
        if (sp == 0) {
            vm_pages_release(level);
            arch_tf_set_ret(frame, (uint64_t)-1);
            return;
        }
        clear_fds(fd_tables[level]);  /* ジョブの表を初期化し、 */
        fd_inherit_std(fd_tables[level], fd_table);
        /* 標準 fd (0/1/2) は前面の今の段から引き継ぐ */
        arch_user_ctx_init_entry(&j->ctx, entry, sp, (uint64_t)argc,
                                 argv_va, envp_va);
        env_record_set(level, envp_va);  /* envp 所在の台帳 */
        j->status = 0;
        j->pid = pid_alloc();
        j->ppid = fg_pid[exec_depth];  /* 起動元は前面の最深の段 */
        copy_str(j->name, name, sizeof(j->name));
        copy_str(j->cwd, proc_cwd(), PATH_MAX);  /* cwd は引き継ぐ */
        j->cpu = 0;
        j->sleep_until = 0;
        j->pipe_wait = -1;
        j->pipe_wait_write = 0;
        j->lock_wait = -1;
        sig_inherit(level, cur_level());
        j->state = JOB_RUNNING;
        gfx_window_open(slot + 1, j->name);  /* ジョブの窓 (段B) */
        arch_tf_set_ret(frame, (uint64_t)(slot + 1));
    }
}

/* job_list (21) の 1 行を作る部品 (proc_list と同じ流儀)。
 * 形は "job N: pid=P <名前> running / done status=S" */
static int job_line(char *buf, int max, int n, int idx)
{
    const struct job_slot *j = &jobs[idx];

    n = buf_puts(buf, n, max, "job ");
    n = buf_put_dec(buf, n, max, (uint64_t)(idx + 1));
    n = buf_puts(buf, n, max, ": pid=");
    n = buf_put_dec(buf, n, max, (uint64_t)j->pid);
    n = buf_put_ch(buf, n, max, ' ');
    n = buf_puts(buf, n, max, j->name);
    n = buf_put_ch(buf, n, max, ' ');
    n = buf_puts(buf, n, max,
                 j->state == JOB_RUNNING ? "running"
                 : j->state == JOB_STOPPED ? "stopped"
                 : j->state == JOB_SLEEPING ? "sleeping"
                 : j->state == JOB_PIPE_WAIT ? "pipe"
                 : j->state == JOB_LOCK_WAIT ? "lock"
                                             : "done status=");
    if (j->state == JOB_DONE) {
        int64_t sv = (int64_t)j->status;
        if (sv < 0) {
            n = buf_put_ch(buf, n, max, '-');
            n = buf_put_dec(buf, n, max, (uint64_t)(-sv));
        } else {
            n = buf_put_dec(buf, n, max, (uint64_t)sv);
        }
    }
    n = buf_put_ch(buf, n, max, '\n');
    return n;
}

void uproc_do_job_list(struct arch_trap_frame *frame)
{
    char kbuf[256];
    int n = 0;
    int i;
    for (i = 0; i < JOB_MAX; i++) {
        if (jobs[i].state != JOB_FREE) {
            n = job_line(kbuf, (int)sizeof(kbuf), n, i);
        }
    }
    if (uaccess_copy_to_user(arch_tf_arg(frame, 0),
                     (const unsigned char *)kbuf, (uint64_t)n) != 0) {
        arch_tf_set_ret(frame, (uint64_t)-1);
    } else {
        arch_tf_set_ret(frame, (uint64_t)n);
    }
}

/* job_wait (22): 対象が終わっていれば即座にステータスを
 * 返して回収する。実行中なら、そのジョブをコンソールの
 * 持ち主にして、前面は待ちに入る (戻り値 1 = frame に
 * 対象ジョブの文脈を入れて切り替え済み)。完了は
 * job_finish が待ち前面の保存済み frame へ書き込む */
int uproc_do_job_wait(struct arch_trap_frame *frame)
{
    uint64_t num = arch_tf_arg(frame, 0);
    struct job_slot *j;

    if (num < 1 || num > JOB_MAX) {
        arch_tf_set_ret(frame, (uint64_t)-1);
        return 0;
    }
    j = &jobs[num - 1];
    if (j->state == JOB_FREE) {
        arch_tf_set_ret(frame, (uint64_t)-1);
        return 0;
    }
    if (j->state == JOB_DONE) {
        arch_tf_set_ret(frame, j->status);
        j->state = JOB_FREE;  /* 回収 */
        gfx_window_close((int)num);  /* 窓も消す (段B) */
        return 0;
    }
    console_owner = (int)num;
    if (j->state == JOB_STOPPED) {
        j->state = JOB_RUNNING;  /* 持ち主になるので再開 */
    }
    if (j->state == JOB_PIPE_WAIT) {
        /* 持ち主として再開し、パイプ syscall をやり直させる。
         * 条件がまだ整っていなければ、そちらで待ち直して
         * 相手の段へ番が回る */
        j->pipe_wait = -1;
        j->state = JOB_RUNNING;
    }
    if (j->state == JOB_LOCK_WAIT) {
        /* ロック待ちも同じくやり直させる (前面が job_wait で
         * 待つ形になったことで、死活検出の判定も変わる) */
        j->lock_wait = -1;
        j->state = JOB_RUNNING;
    }
    save_runner_syscall_retry(frame);  /* ecall の位置で退避 */
    fg_save.blocked = 1;
    fg_save.wait_job = (int)num;
    restore_runner(frame, (int)num);
    gfx_set_focus((int)num);  /* 持ち主の窓にフォーカス (段B) */
    return 1;
}

/* signal.c から呼ぶ走者・プロセス表フック (uproc.c 分離時にそちらへ移動) */
int uproc_level_of_runner(int runner)
{
    return runner == 0 ? exec_depth
                       : JOB_LEVEL_BASE + runner - 1;
}

void uproc_wake_job_for_signal(int runner)
{
    struct job_slot *j = &jobs[runner - 1];
    if (j->state == JOB_STOPPED ||
        j->state == JOB_SLEEPING ||
        j->state == JOB_PIPE_WAIT ||
        j->state == JOB_LOCK_WAIT) {
        j->pipe_wait = -1;
        j->lock_wait = -1;
        j->state = JOB_RUNNING;
    }
}

int uproc_kill_runner_default(struct arch_trap_frame *frame,
                              int runner, uint64_t status)
{
    if (runner != 0) {
        return terminate_job(frame, runner, status);
    }
    if (exec_depth == 0) {
        sig_level_cleanup(0, 0);
        gfx_fb_release_level(0);
        jobs_kill_all();
        clear_fds(fd_table);
        arch_user_exit_jump();
        return 1;
    }
    if (cur_runner != 0) {
        save_runner_preempt(frame);
        restore_runner(frame, 0);
    }
    fg_save.sleeping = 0;
    fg_save.sleep_until = 0;
    fg_save.pipe_wait = -1;
    fg_save.lock_wait = -1;
    console_cancel_fg_wait();
    resume_parent(frame, status);
    return 1;
}

int uproc_job_is_free(int jobno)
{
    return jobs[jobno - 1].state == JOB_FREE;
}

int uproc_job_is_done(int jobno)
{
    return jobs[jobno - 1].state == JOB_DONE;
}

void uproc_reap_done_job(int jobno)
{
    struct job_slot *j = &jobs[jobno - 1];
    int level = JOB_LEVEL_BASE + (jobno - 1);
    j->state = JOB_FREE;
    j->pid = 0;
    j->ppid = 0;
    sig_level_cleanup(level, jobno);
    gfx_fb_release_level(level);
    gfx_window_close(jobno);
}

void uproc_force_kill_job_from_fg(int jobno)
{
    struct job_slot *j = &jobs[jobno - 1];
    int level = JOB_LEVEL_BASE + (jobno - 1);
    sig_level_cleanup(level, jobno);
    gfx_fb_release_level(level);
    clear_fds(fd_tables[level]);
    vm_pages_release(level);
    j->state = JOB_FREE;
    j->pid = 0;
    j->ppid = 0;
    j->pipe_wait = -1;
    j->lock_wait = -1;
    j->sleep_until = 0;
    if (console_owner == jobno) {
        console_owner = 0;
    }
    gfx_window_close(jobno);
    gfx_set_focus(0);
    lkputs("job: killed ");
    lkputs(j->name);
    lkputc('\n');
}

int uproc_find_pid(int pid, int *is_ancestor_out)
{
    int i, d;
    for (i = 0; i < JOB_MAX; i++) {
        if (jobs[i].state != JOB_FREE && jobs[i].pid == pid) {
            *is_ancestor_out = 0;
            return i + 1;
        }
    }
    for (d = 0; d <= exec_depth; d++) {
        if (fg_pid[d] == pid) {
            *is_ancestor_out = (d < exec_depth) ? 1 : 0;
            return 0;
        }
    }
    return -1;
}


/* fd.c から呼ぶ走者状態フック (uproc.c 分離時にそちらへ移動) */
int uproc_cur_level(void)
{
    return cur_level();
}

int uproc_is_level_stuck(int level)
{
    if (cur_runner == 0) {
        return level <= exec_depth;
    }
    return level == cur_level() ||
           (fg_save.blocked &&
            fg_save.wait_job == cur_runner &&
            level <= exec_depth);
}

int uproc_pipe_wait_block(struct arch_trap_frame *frame, int idx, int is_write)
{
    int next;
    charge_runner();  /* 待ちに入る前に走っていた分を精算 */
    if (cur_runner == 0) {
        fg_save.pipe_wait = idx;
        fg_save.pipe_wait_write = is_write;
    } else {
        struct job_slot *j = &jobs[cur_runner - 1];
        j->pipe_wait = idx;
        j->pipe_wait_write = is_write;
        j->state = JOB_PIPE_WAIT;
    }
    next = pick_next_runner();
    if (next == cur_runner) {
        /* 起こせる相手が居ない: 待ち印を戻して呼び出し側の
         * ポーリングへ落とす */
        if (cur_runner == 0) {
            fg_save.pipe_wait = -1;
        } else {
            struct job_slot *j = &jobs[cur_runner - 1];
            j->pipe_wait = -1;
            j->state = JOB_RUNNING;
        }
        return 0;
    }
    save_runner_syscall_retry(frame);  /* ecall の位置で退避 */
    restore_runner(frame, next);
    return 1;
}


/* ロック待ちに入る (pipe_wait_block と同じ約束:
 * 1 = 走者を切り替えた、0 = 誰も走れないので
 * 呼び出し側のポーリングへ) */
int uproc_lock_wait_block(struct arch_trap_frame *frame, int ent_index)
{
    int next;
    charge_runner();  /* 待ちに入る前に走っていた分を精算 */
    if (cur_runner == 0) {
        fg_save.lock_wait = ent_index;
    } else {
        struct job_slot *j = &jobs[cur_runner - 1];
        j->lock_wait = ent_index;
        j->state = JOB_LOCK_WAIT;
    }
    next = pick_next_runner();
    if (next == cur_runner) {
        if (cur_runner == 0) {
            fg_save.lock_wait = -1;
        } else {
            struct job_slot *j = &jobs[cur_runner - 1];
            j->lock_wait = -1;
            j->state = JOB_RUNNING;
        }
        return 0;
    }
    save_runner_syscall_retry(frame);  /* ecall の位置で退避 */
    restore_runner(frame, next);
    return 1;
}


/* console.c から呼ぶ走者状態フック (uproc.c 分離時にそちらへ移動) */
int uproc_cur_runner(void)
{
    return cur_runner;
}

void uproc_charge_runner(void)
{
    charge_runner();
}

void uproc_stop_current_for_console(struct arch_trap_frame *frame, int owner)
{
    int next;
    save_runner_syscall_retry(frame);
    jobs[cur_runner - 1].state = JOB_STOPPED;
    if (runner_runnable(owner)) {
        next = owner;
    } else {
        next = pick_next_runner();
    }
    restore_runner(frame, next);
}

int uproc_yield_to_job(struct arch_trap_frame *frame)
{
    int k, n, target = 0;
    for (k = 0; k < JOB_MAX; k++) {
        n = (cur_runner + k) % JOB_MAX + 1;
        if (n != cur_runner && runner_runnable(n)) {
            target = n;
            break;
        }
    }
    if (target != 0) {
        save_runner_syscall_retry(frame);
        restore_runner(frame, target);
        return 1;
    }
    return 0;
}



int uproc_yield_to_any(struct arch_trap_frame *frame)
{
    int k, n, target = -1;
    for (k = 0; k < JOB_MAX; k++) {
        n = (cur_runner + k) % JOB_MAX + 1;
        if (n != cur_runner && runner_runnable(n)) {
            target = n;
            break;
        }
    }
    if (target < 0 && cur_runner != 0 && runner_runnable(0)) {
        target = 0;
    }
    if (target >= 0) {
        save_runner_syscall_retry(frame);
        restore_runner(frame, target);
        return 1;
    }
    return 0;
}

int uproc_sys_exit(struct arch_trap_frame *frame)
{
    if (cur_runner != 0) {
        job_finish(frame, arch_tf_arg(frame, 0));
        return 1;
    }
    if (exec_depth > 0) {
        uint64_t status = arch_tf_arg(frame, 0);
        resume_parent(frame, status);
        return 1;
    }
    sig_level_cleanup(0, 0);
    gfx_fb_release_level(0);
    jobs_kill_all();
    clear_fds(fd_table);
    arch_user_exit_jump();
    return 1;
}

int uproc_sys_sleep_ms(struct arch_trap_frame *frame)
{
    uint64_t ms = arch_tf_arg(frame, 0);
    if (sig_take_pending_cur()) {
        if (cur_runner == 0) {
            fg_save.sleeping = 0;
            fg_save.sleep_until = 0;
        } else {
            jobs[cur_runner - 1].sleep_until = 0;
            jobs[cur_runner - 1].state = JOB_RUNNING;
        }
        arch_tf_set_ret(frame, (uint64_t)SIG_EINTR);
        return 0;
    }
    if (ms == 0) {
        arch_tf_set_ret(frame, 0);
        return 0;
    }
    if (cur_runner == 0) {
        if (!fg_save.sleeping) {
            charge_runner();
            fg_save.sleep_until = arch_time_raw() +
                ms * (arch_time_freq() / 1000);
            fg_save.sleeping = 1;
        }
        for (;;) {
            int k, n, target = 0;
            if (arch_time_raw() >= fg_save.sleep_until) {
                charge_runner();
                fg_save.sleeping = 0;
                fg_save.sleep_until = 0;
                arch_tf_set_ret(frame, 0);
                return 0;
            }
            for (k = 0; k < JOB_MAX; k++) {
                n = k + 1;
                if (runner_runnable(n)) {
                    target = n;
                    break;
                }
            }
            if (target != 0) {
                save_runner_syscall_retry(frame);
                restore_runner(frame, target);
                return 1;
            }
            if (signal_poll_input(frame)) {
                return 1;
            }
            if (sig_take_pending_cur()) {
                fg_save.sleeping = 0;
                fg_save.sleep_until = 0;
                arch_tf_set_ret(frame, (uint64_t)SIG_EINTR);
                return 0;
            }
            trap_poll_priority();
            sched_poll();
        }
    }
    {
        struct job_slot *j = &jobs[cur_runner - 1];
        int next;
        if (j->sleep_until == 0) {
            charge_runner();
            j->sleep_until = arch_time_raw() +
                ms * (arch_time_freq() / 1000);
        }
        if (arch_time_raw() >= j->sleep_until) {
            j->sleep_until = 0;
            arch_tf_set_ret(frame, 0);
            return 0;
        }
        if (console_owner != cur_runner &&
            runner_runnable(console_owner)) {
            next = console_owner;
        } else {
            next = pick_next_runner();
        }
        if (next != cur_runner) {
            save_runner_syscall_retry(frame);
            j->state = JOB_SLEEPING;
            restore_runner(frame, next);
            return 1;
        }
        j->state = JOB_SLEEPING;
        for (;;) {
            int next2;
            if (arch_time_raw() >= j->sleep_until) {
                break;
            }
            if (console_owner != cur_runner &&
                runner_runnable(console_owner)) {
                next2 = console_owner;
            } else {
                next2 = pick_next_runner();
            }
            if (next2 != cur_runner) {
                save_runner_syscall_retry(frame);
                restore_runner(frame, next2);
                return 1;
            }
            if (signal_poll_input(frame)) {
                return 1;
            }
            if (sig_has_pending_cur()) {
                break;
            }
            trap_poll_priority();
            sched_poll();
        }
        j->state = JOB_RUNNING;
        j->sleep_until = 0;
        arch_tf_set_ret(frame, sig_take_pending_cur()
            ? (uint64_t)SIG_EINTR : 0);
        return 0;
    }
}

void uproc_on_timer_tick(struct arch_trap_frame *frame)
{
    if (!signal_poll_input(frame)) {
        job_round_robin(frame);
    }
}

void uproc_on_user_fault(struct arch_trap_frame *frame, int is_from_user_mode)
{
    if (is_from_user_mode && cur_runner != 0) {
        job_finish(frame, (uint64_t)-2);
        return;
    }
    if (exec_depth > 0) {
        resume_parent(frame, (uint64_t)-2);
        return;
    }
    sig_level_cleanup(0, 0);
    gfx_fb_release_level(0);
    jobs_kill_all();
    clear_fds(fd_table);
    arch_user_exit_jump();
}

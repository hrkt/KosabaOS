/* fs.c -- 最小の RAM ファイルシステム (ステップ 6、再設計 段1)
 *
 * ディスクはまだ無いので、ファイルは全部メモリの中に置く。
 * データの持ち方はブロックチェーン方式 (doc/fs-design.md の
 * 案A、いわゆる FAT 風):
 *   arena (大きなバイト配列) を 4KB のブロックの並びと見て、
 *   ファイルはブロックの鎖で表す。block_next[] が各ブロックの
 *   「次」を持ち、空きと鎖の終わりは特別な値で表す。
 * これで、作る前に上限いっぱい予約する旧方式と違って、
 * ファイルは書いた分だけ育ち、容量は全ファイルで分け合える。
 *
 * 読み書きは fs_read_at / fs_write_data 経由に統一し、
 * データの生ポインタは外に出さない (ELF ローダも同じ)。
 * コピーはカーネル共通の memcpy / memset 経由 (mem.c)。
 * 整列の約束 (K210 で境界にそろわない読み書きをしない)
 * は mem.c 側が守る。起動時に埋め込み ELF 群を arena へ
 * 写す仕事が大きく、バイト単位だとエミュレータ上の
 * 起動時間の内訳になるため、ワード単位で写す。
 */

#include <stdint.h>
#include "fs.h"
#include "mem.h"
#include "uart.h"
#include "board.h"  /* arena の大きさはボード依存 */

/* ファイル表の枠。埋め込みプログラムとディレクトリで
 * 起動直後から無条件分だけで 52 枠、素材があるときだけ
 * 入る条件付き分 (recv / fnv / karei / smfplay / nami /
 * ikesu 等) を全部入れると 61 枠まで埋まる。64 枠の
 * 時代は利用者の一時ファイルに残りが数枠しかなく、
 * tar の確認 (シナリオ BZ) や 17 ファイル作成
 * (シナリオ M) が枠不足で落ちていた。rootfs 段2・段3
 * (/test と /bin の大半の移行) で埋め込みは減る見込み
 * だが、それまでは枠を 128 に広げて凌ぐ。1 枠は
 * struct fs_file で約 152 バイト、64 枠分で約 9.7KB の
 * BSS 増で、K210 でも問題にならない大きさである */
#define FS_MAX_FILES 128
#define FS_ARENA_SIZE BOARD_FS_ARENA_SIZE

#define FS_BLOCK_SIZE 4096ULL
#define FS_BLOCK_COUNT (FS_ARENA_SIZE / FS_BLOCK_SIZE)
#define BLOCK_FREE 0xFFFFFFFFu  /* block_next の値: 空き */
#define BLOCK_END  0xFFFFFFFEu  /* block_next の値: 鎖の終わり */

static struct fs_file files[FS_MAX_FILES];
static unsigned char arena[FS_ARENA_SIZE];
static uint32_t block_next[FS_BLOCK_COUNT];
static uint64_t blocks_used = 0;

/* embed.S が用意する埋め込み ELF たち */
extern unsigned char user_prog_start[];
extern unsigned char user_prog_end[];
extern unsigned char nish_prog_start[];
extern unsigned char nish_prog_end[];
extern unsigned char chain_prog_start[];
extern unsigned char chain_prog_end[];
extern unsigned char eat_prog_start[];
extern unsigned char eat_prog_end[];
extern unsigned char uptime_prog_start[];
extern unsigned char uptime_prog_end[];
extern unsigned char perf_prog_start[];
extern unsigned char perf_prog_end[];
extern unsigned char ima_prog_start[];
extern unsigned char ima_prog_end[];
extern unsigned char clock_prog_start[];
extern unsigned char clock_prog_end[];
extern unsigned char saver_prog_start[];
extern unsigned char saver_prog_end[];
extern unsigned char getty_prog_start[];
extern unsigned char getty_prog_end[];
extern unsigned char vtcon_prog_start[];
extern unsigned char vtcon_prog_end[];
extern unsigned char oledcon_prog_start[];
extern unsigned char oledcon_prog_end[];
extern unsigned char ed_prog_start[];
extern unsigned char ed_prog_end[];
extern unsigned char ptr_prog_start[];
extern unsigned char ptr_prog_end[];
extern unsigned char wm_prog_start[];
extern unsigned char wm_prog_end[];
extern unsigned char paint_prog_start[];
extern unsigned char paint_prog_end[];
extern unsigned char seek_prog_start[];
extern unsigned char seek_prog_end[];
extern unsigned char fdtest_prog_start[];
extern unsigned char fdtest_prog_end[];
extern unsigned char redirtest_prog_start[];
extern unsigned char redirtest_prog_end[];
extern unsigned char stattest_prog_start[];
extern unsigned char stattest_prog_end[];
extern unsigned char pipetest_prog_start[];
extern unsigned char pipetest_prog_end[];
extern unsigned char iovtest_prog_start[];
extern unsigned char iovtest_prog_end[];
extern unsigned char sigtest_prog_start[];
extern unsigned char sigtest_prog_end[];
extern unsigned char envtest_prog_start[];
extern unsigned char envtest_prog_end[];
extern unsigned char envold_prog_start[];
extern unsigned char envold_prog_end[];
extern unsigned char devtest_prog_start[];
extern unsigned char devtest_prog_end[];
extern unsigned char mmaptest_prog_start[];
extern unsigned char mmaptest_prog_end[];
extern unsigned char uux_prog_start[];
extern unsigned char uux_prog_end[];
extern unsigned char uname_prog_start[];
extern unsigned char uname_prog_end[];
extern unsigned char locktest_prog_start[];
extern unsigned char locktest_prog_end[];
extern unsigned char fattest_prog_start[];
extern unsigned char fattest_prog_end[];
extern unsigned char oled_prog_start[];
extern unsigned char oled_prog_end[];
extern unsigned char vol_prog_start[];
extern unsigned char vol_prog_end[];
extern unsigned char misalign_prog_start[];
extern unsigned char misalign_prog_end[];
extern unsigned char badinsn_prog_start[];
extern unsigned char badinsn_prog_end[];
extern unsigned char atest_prog_start[];
extern unsigned char atest_prog_end[];
extern unsigned char fptest_prog_start[];
extern unsigned char fptest_prog_end[];
extern unsigned char tone_prog_start[];
extern unsigned char tone_prog_end[];
extern unsigned char slow_prog_start[];
extern unsigned char slow_prog_end[];
extern unsigned char crash_prog_start[];
extern unsigned char crash_prog_end[];
extern unsigned char nap_prog_start[];
extern unsigned char nap_prog_end[];
extern unsigned char keywait_prog_start[];
extern unsigned char keywait_prog_end[];
extern unsigned char top_prog_start[];
extern unsigned char top_prog_end[];
extern unsigned char sl_prog_start[];
extern unsigned char sl_prog_end[];
extern unsigned char xmas_prog_start[];
extern unsigned char xmas_prog_end[];
extern unsigned char copy_prog_start[];
extern unsigned char copy_prog_end[];
extern unsigned char gdemo_prog_start[];
extern unsigned char gdemo_prog_end[];
extern unsigned char gjob_prog_start[];
extern unsigned char gjob_prog_end[];
#ifdef RECV_EMBED
/* recv の素材 (IwaC 製、build.sh が写してきたときだけ) */
extern unsigned char recv_prog_start[];
extern unsigned char recv_prog_end[];
#endif
#ifdef FNV_EMBED
/* fnv の素材 (IwaC 製、build.sh が写してきたときだけ) */
extern unsigned char fnv_prog_start[];
extern unsigned char fnv_prog_end[];
#endif
#ifdef KAREI_EMBED
/* karei の素材 (IwaC 製、build.sh が写してきたときだけ) */
extern unsigned char karei_prog_start[];
extern unsigned char karei_prog_end[];
#endif
#ifdef SMFPLAY_EMBED
/* smfplay の素材 (IwaC 製、build.sh が写してきたときだけ) */
extern unsigned char smfplay_prog_start[];
extern unsigned char smfplay_prog_end[];
#endif
#ifdef NAMI_EMBED
/* nami の素材 (IwaC 製、build.sh が写してきたときだけ) */
extern unsigned char nami_prog_start[];
extern unsigned char nami_prog_end[];
extern unsigned char wavgen_prog_start[];
extern unsigned char wavgen_prog_end[];
#endif
#ifdef IKESU_EMBED
/* Ikesu 合流テストの素材 (build.sh が写してきたときだけ) */
extern unsigned char ikesu_prog_start[];
extern unsigned char ikesu_prog_end[];
extern unsigned char player_wasm_start[];
extern unsigned char player_wasm_end[];
extern unsigned char test_mp3_start[];
extern unsigned char test_mp3_end[];
#endif

static int name_eq(const char *a, const char *b)
{
    int i = 0;
    while (a[i] != '\0' && b[i] != '\0') {
        if (a[i] != b[i]) {
            return 0;
        }
        i++;
    }
    return a[i] == b[i];
}

/* --- ブロックの確保と解放 ------------------------------------------ */

static uint32_t block_alloc(void)
{
    uint64_t i;
    for (i = 0; i < FS_BLOCK_COUNT; i++) {
        if (block_next[i] == BLOCK_FREE) {
            block_next[i] = BLOCK_END;
            blocks_used++;
            return (uint32_t)i;
        }
    }
    return FS_NO_BLOCK;  /* arena いっぱい */
}

static void chain_free(uint32_t first)
{
    while (first != FS_NO_BLOCK) {
        uint32_t next = block_next[first];
        block_next[first] = BLOCK_FREE;
        blocks_used--;
        first = (next == BLOCK_END) ? FS_NO_BLOCK : next;
    }
}

static unsigned char *block_ptr(uint32_t b)
{
    return arena + (uint64_t)b * FS_BLOCK_SIZE;
}

/* ファイルの pos バイト目が入っているブロックを鎖でたどる。
 * そのブロック番号と、ブロック内オフセットを返す
 * (ブロックが無ければ FS_NO_BLOCK) */
static uint32_t chain_seek(struct fs_file *f, uint64_t pos,
                           uint64_t *offset_in_block)
{
    uint64_t index = pos / FS_BLOCK_SIZE;
    uint32_t b = f->first_block;
    while (index > 0 && b != FS_NO_BLOCK && b != BLOCK_END) {
        b = block_next[b];
        index--;
    }
    if (index > 0 || b == BLOCK_END) {
        return FS_NO_BLOCK;
    }
    *offset_in_block = pos % FS_BLOCK_SIZE;
    return b;
}

/* --- 読み書き ------------------------------------------------------- */

uint64_t fs_read_at(struct fs_file *f, uint64_t pos,
                    unsigned char *dst, uint64_t n)
{
    uint64_t done = 0;

    if (pos >= f->size) {
        return 0;
    }
    if (n > f->size - pos) {
        n = f->size - pos;  /* 終端までで止める */
    }
    while (done < n) {
        uint64_t off, room;
        uint32_t b = chain_seek(f, pos + done, &off);
        if (b == FS_NO_BLOCK) {
            break;  /* 鎖が途切れている (通常は来ない) */
        }
        room = FS_BLOCK_SIZE - off;
        if (room > n - done) {
            room = n - done;
        }
        memcpy(dst + done, block_ptr(b) + off, room);
        done += room;
    }
    return done;
}

/* pos の位置へ n バイト書く中核。pos <= f->size (frontier
 * への書き込み) が前提。src が 0 のときは 0 で埋める
 * (seek で空けた間の穴埋め用)。鎖を育てながら書き、
 * f->size は書いた範囲の末尾まで伸びる (上書きでは
 * 変わらない)。書けたバイト数を返す */
static uint64_t write_span(struct fs_file *f, uint64_t pos,
                           const unsigned char *src, uint64_t n)
{
    uint64_t done = 0;

    while (done < n) {
        uint64_t p = pos + done;
        uint64_t off, room;
        uint32_t b = chain_seek(f, p, &off);

        if (b == FS_NO_BLOCK) {
            /* frontier の次が無い = 鎖を 1 ブロック伸ばす */
            uint32_t nb = block_alloc();
            if (nb == FS_NO_BLOCK) {
                break;  /* arena いっぱい。書けた分だけ返す */
            }
            /* 新しいブロックは 0 で消しておく。サイズの内側に
             * なる部分 (穴や末尾の端数) が未初期化のまま
             * 読まれるのを防ぐため */
            memset(block_ptr(nb), 0, FS_BLOCK_SIZE);
            if (f->first_block == FS_NO_BLOCK) {
                f->first_block = nb;
            } else {
                /* 最後のブロックの次につなぐ */
                uint32_t last = f->first_block;
                while (block_next[last] != BLOCK_END) {
                    last = block_next[last];
                }
                block_next[last] = nb;
            }
            b = nb;
            off = 0;
        }
        room = FS_BLOCK_SIZE - off;
        if (room > n - done) {
            room = n - done;
        }
        if (src) {
            memcpy(block_ptr(b) + off, src + done, room);
        } else {
            memset(block_ptr(b) + off, 0, room);
        }
        done += room;
        if (pos + done > f->size) {
            f->size = pos + done;
        }
    }
    return done;
}

/* 位置を指定して書く (FS 再設計 段3)。既存データの上なら
 * 上書き、末尾なら伸びる。終端より後ろへの書き込みは、
 * 間を 0 で埋めてから書く */
uint64_t fs_write_at(struct fs_file *f, uint64_t pos,
                     const unsigned char *src, uint64_t n)
{
    if (pos > f->size) {
        /* 間の長さは先に確定させる。write_span が f->size を
         * 伸ばすので、呼び出し後に pos - f->size を計算すると
         * 0 になってしまう */
        uint64_t gap = pos - f->size;

        if (write_span(f, f->size, 0, gap) != gap) {
            return 0;  /* 間を埋め切れなかった (容量いっぱい) */
        }
    }
    return write_span(f, pos, src, n);
}

uint64_t fs_write_data(struct fs_file *f, const unsigned char *src,
                       uint64_t n)
{
    return fs_write_at(f, f->size, src, n);
}

int fs_truncate(struct fs_file *f, uint64_t length)
{
    uint64_t keep_blocks, i;
    uint32_t b, prev;

    if (length == f->size) {
        return 0;
    }
    if (length > f->size) {
        /* 伸長: 間を 0 で埋める。埋め切れなければ
         * 大きさを戻して容量不足とする (確保だけ
         * 進んだブロックは鎖に残るが、大きさの外
         * なので読めない。次の書き込みで使う) */
        uint64_t old = f->size;
        if (write_span(f, old, 0, length - old) != length - old) {
            f->size = old;
            return -2;
        }
        return 0;
    }
    /* 縮小: 残る最後のブロックの末尾を 0 で埋めて
     * から、それより後ろの鎖を返す */
    keep_blocks = (length + FS_BLOCK_SIZE - 1) / FS_BLOCK_SIZE;
    if (keep_blocks > 0) {
        uint64_t off;
        b = chain_seek(f, length - 1, &off);
        if (b != FS_NO_BLOCK && off + 1 < FS_BLOCK_SIZE) {
            memset(block_ptr(b) + off + 1, 0,
                   FS_BLOCK_SIZE - off - 1);
        }
    }
    if (keep_blocks == 0) {
        chain_free(f->first_block);
        f->first_block = FS_NO_BLOCK;
    } else {
        b = f->first_block;
        prev = FS_NO_BLOCK;
        for (i = 0; i < keep_blocks && b != FS_NO_BLOCK &&
                    b != BLOCK_END; i++) {
            prev = b;
            b = block_next[b];
        }
        if (prev != FS_NO_BLOCK && b != BLOCK_END &&
            b != FS_NO_BLOCK) {
            chain_free(b);
            block_next[prev] = BLOCK_END;
        }
    }
    f->size = length;
    return 0;
}

/* --- ファイル表 ----------------------------------------------------- */

static struct fs_file *new_entry(const char *name)
{
    struct fs_file *f = 0;
    int i, n = 0;

    /* 空いている項を探す (削除で空いた項も再利用する) */
    for (i = 0; i < FS_MAX_FILES; i++) {
        if (!files[i].used) {
            f = &files[i];
            break;
        }
    }
    if (f == 0) {
        return 0;  /* 表いっぱい */
    }
    while (name[n] != '\0' && n < FS_NAME_MAX - 1) {
        f->name[n] = name[n];
        n++;
    }
    f->name[n] = '\0';
    f->first_block = FS_NO_BLOCK;
    f->size = 0;
    f->mode = FS_MODE_FILE;  /* 既定は実行ビットなし。
                              * プログラムとして登録する側と
                              * mkdir が上書きする */
    f->used = 1;
    f->is_dir = 0;
    return f;
}

/* 正規化済み名前の親ディレクトリ部分を out に書く。
 * "work/memo.txt" → "work"、"memo.txt" → "" (ルート) */
static void parent_of(const char *name, char *out)
{
    const char *slash = 0;
    const char *p;
    int n = 0;

    for (p = name; *p != '\0'; p++) {
        if (*p == '/') {
            slash = p;
        }
    }
    if (slash == 0) {
        out[0] = '\0';
        return;
    }
    while (name + n < slash) {
        out[n] = name[n];
        n++;
    }
    out[n] = '\0';
}

int fs_is_dir(const char *name)
{
    struct fs_file *f;

    if (name[0] == '\0') {
        return 1;  /* ルートは常にディレクトリ */
    }
    f = fs_find(name);
    return f != 0 && f->is_dir;
}

int fs_unlink(const char *name)
{
    struct fs_file *f = fs_find(name);

    if (f == 0 || f->is_dir) {
        return -1;  /* ディレクトリは rmdir で消す */
    }
    chain_free(f->first_block);  /* ブロックは全部 arena へ返す */
    f->first_block = FS_NO_BLOCK;
    f->size = 0;
    f->name[0] = '\0';
    f->used = 0;
    return 0;
}

int fs_mkdir(const char *name)
{
    char parent[FS_NAME_MAX];
    struct fs_file *f;

    if (name[0] == '\0' || fs_find(name) != 0) {
        return -1;  /* ルート自身、または既にある名前 */
    }
    parent_of(name, parent);
    if (!fs_is_dir(parent)) {
        return -1;  /* 親が無い (または親がファイル) */
    }
    f = new_entry(name);
    if (f == 0) {
        return -1;
    }
    f->is_dir = 1;
    f->mode = FS_MODE_DIR;
    return 0;
}

int fs_rmdir(const char *name)
{
    struct fs_file *f = fs_find(name);
    char parent[FS_NAME_MAX];
    int i;

    if (f == 0 || !f->is_dir) {
        return -1;
    }
    /* 子が 1 つでもあれば消せない (空のときだけ) */
    for (i = 0; i < FS_MAX_FILES; i++) {
        if (!files[i].used || &files[i] == f) {
            continue;
        }
        parent_of(files[i].name, parent);
        if (name_eq(parent, name)) {
            return -1;
        }
    }
    f->name[0] = '\0';
    f->used = 0;
    f->is_dir = 0;
    return 0;
}

/* ファイル表の項番号。stat (64 / 65) の inode 相当の材料で、
 * 項が生きている間は安定する (削除して作り直すと再利用
 * され得るのは Unix の inode と同じ割り切り) */
int fs_index(struct fs_file *f)
{
    int i;
    for (i = 0; i < FS_MAX_FILES; i++) {
        if (&files[i] == f) {
            return i;
        }
    }
    return -1;
}

/* dir の子を表の順に数え、index 番目の要素名 (名前の最後の
 * 要素だけ) を base に返す。readdir (trap.c) から使う */
int fs_child(const char *dir, int index, char *base, int base_max,
             int *is_dir_out)
{
    char parent[FS_NAME_MAX];
    int i, n = 0;

    if (index < 0) {
        return 0;
    }
    for (i = 0; i < FS_MAX_FILES; i++) {
        const char *b;
        int j;
        if (!files[i].used) {
            continue;
        }
        parent_of(files[i].name, parent);
        if (!name_eq(parent, dir)) {
            continue;
        }
        if (n != index) {
            n++;
            continue;
        }
        /* 最後の '/' の後ろが要素名 */
        b = files[i].name;
        for (j = 0; files[i].name[j] != '\0'; j++) {
            if (files[i].name[j] == '/') {
                b = files[i].name + j + 1;
            }
        }
        for (j = 0; b[j] != '\0' && j < base_max - 1; j++) {
            base[j] = b[j];
        }
        base[j] = '\0';
        *is_dir_out = files[i].is_dir;
        return 1;
    }
    return 0;
}

/* dir の index 番目の子のモード。fs_child と同じ数え方で
 * たどる (readdir が実行ビットを返すため。子が無ければ 0) */
uint32_t fs_child_mode(const char *dir, int index)
{
    char parent[FS_NAME_MAX];
    int i, n = 0;

    if (index < 0) {
        return 0;
    }
    for (i = 0; i < FS_MAX_FILES; i++) {
        if (!files[i].used) {
            continue;
        }
        parent_of(files[i].name, parent);
        if (!name_eq(parent, dir)) {
            continue;
        }
        if (n == index) {
            return files[i].mode;
        }
        n++;
    }
    return 0;
}

struct fs_file *fs_create(const char *name, int append)
{
    struct fs_file *f = fs_find(name);
    char parent[FS_NAME_MAX];

    if (f != 0) {
        if (f->is_dir) {
            return 0;  /* ディレクトリは作り直せない */
        }
        if (append) {
            /* 追記用: 中身はそのまま返す。書く位置は
             * 呼び出し側が lseek で末尾へ寄せる */
            return f;
        }
        /* 同名があれば空にする (ブロックは全部返す)。
         * モードは保つ (Unix の流儀。実行ビットを立てた
         * ファイルを作り直しても、chmod し直さずに済む) */
        chain_free(f->first_block);
        f->first_block = FS_NO_BLOCK;
        f->size = 0;
        return f;
    }
    /* 親ディレクトリが実在する場合だけ作る (段4) */
    parent_of(name, parent);
    if (!fs_is_dir(parent)) {
        return 0;
    }
    return new_entry(name);  /* 予約はしない。書くたびに育つ */
}

int fs_add(const char *name, const unsigned char *src, uint64_t size,
           uint32_t mode)
{
    struct fs_file *f;
    uint64_t need = (size + FS_BLOCK_SIZE - 1) / FS_BLOCK_SIZE;

    if (FS_BLOCK_COUNT - blocks_used < need) {
        return -1;  /* 入り切らない (組み込みでは起きない想定) */
    }
    f = new_entry(name);
    if (f == 0) {
        return -1;
    }
    f->mode = mode;
    if (fs_write_data(f, src, size) != size) {
        return -1;
    }
    return 0;
}

struct fs_file *fs_find(const char *name)
{
    int i;
    for (i = 0; i < FS_MAX_FILES; i++) {
        if (files[i].used && name_eq(files[i].name, name)) {
            return &files[i];
        }
    }
    return 0;
}

static void put_u64(uint64_t x)
{
    char buf[20];
    int n = 0;

    if (x == 0) {
        uart_putc('0');
        return;
    }
    while (x > 0) {
        buf[n++] = (char)('0' + (x % 10));
        x /= 10;
    }
    while (n > 0) {
        uart_putc(buf[--n]);
    }
}

void fs_list(void)
{
    int i;
    uart_puts("[fs] files:\n");
    for (i = 0; i < FS_MAX_FILES; i++) {
        if (!files[i].used) {
            continue;
        }
        uart_puts("  ");
        uart_puts(files[i].name);
        if (!files[i].is_dir && (files[i].mode & FS_MODE_X)) {
            uart_putc('*');  /* 実行できるもの (ls と同じ印) */
        }
        uart_puts("  ");
        put_u64(files[i].size);
        uart_puts(" bytes\n");
    }
}

void fs_init(void)
{
    static const char hello[] =
        "Hello from the KosabaOS RAM filesystem.\n"
        "This file lives only in memory (for now).\n";
    uint64_t elf_size =
        (uint64_t)(user_prog_end - user_prog_start);
    uint64_t i;

    /* ブロック表を全部「空き」に (BSS のゼロは BLOCK 番号 0 と
     * 紛らわしいので、ここで明示的に用意する) */
    for (i = 0; i < FS_BLOCK_COUNT; i++) {
        block_next[i] = BLOCK_FREE;
    }

    /* 埋め込みプログラムの配置 (2026-12-15): ルートに
     * 全部並べると ls が 40 行を超えて見通しが悪いので、
     * Unix の流儀で分ける。/bin は普段使うコマンドと
     * アプリ (Nish の検索経路は cwd → /bin → /usr/bin → /mnt/sd)、
     * /sbin は起動・常駐系 (カーネルと getty が名前で
     * 起こす)、/test はテスト・確認用とその素材。
     * ルートに残るのは hello.txt とディレクトリだけになる。
     * mnt (メディアのマウント点の置き場) と tmp (一時
     * ファイル、揮発) は名前空間の幹として実ディレクトリで
     * 置く (doc/namespace-design.md)。dev / etc / usr と
     * mnt/sd は固定マウントの合成で、実体はここに無い。
     * 登録順がそのまま ls の並びになる */
    fs_add("hello.txt", (const unsigned char *)hello,
           sizeof(hello) - 1, FS_MODE_FILE);
    fs_mkdir("bin");
    fs_mkdir("sbin");
    fs_mkdir("test");
    fs_mkdir("mnt");
    fs_mkdir("tmp");
    /* /tmp は誰でも書ける置き場の表示として 0777 (検査は
     * しない。利用者は 1 人) */
    {
        struct fs_file *t = fs_find("tmp");
        if (t != 0) {
            t->mode = 0777;
        }
    }
    fs_add("sbin/uprog", user_prog_start, elf_size, FS_MODE_EXEC);
    fs_add("bin/nish", nish_prog_start,
           (uint64_t)(nish_prog_end - nish_prog_start), FS_MODE_EXEC);
    fs_add("test/chain", chain_prog_start,
           (uint64_t)(chain_prog_end - chain_prog_start), FS_MODE_EXEC);
    fs_add("test/eat", eat_prog_start,
           (uint64_t)(eat_prog_end - eat_prog_start), FS_MODE_EXEC);
    fs_add("bin/uptime", uptime_prog_start,
           (uint64_t)(uptime_prog_end - uptime_prog_start), FS_MODE_EXEC);
    fs_add("bin/perf", perf_prog_start,
           (uint64_t)(perf_prog_end - perf_prog_start), FS_MODE_EXEC);
    fs_add("bin/ima", ima_prog_start,
           (uint64_t)(ima_prog_end - ima_prog_start), FS_MODE_EXEC);
    fs_add("sbin/clock", clock_prog_start,
           (uint64_t)(clock_prog_end - clock_prog_start), FS_MODE_EXEC);
    fs_add("sbin/saver", saver_prog_start,
           (uint64_t)(saver_prog_end - saver_prog_start), FS_MODE_EXEC);
    fs_add("sbin/getty", getty_prog_start,
           (uint64_t)(getty_prog_end - getty_prog_start), FS_MODE_EXEC);
    fs_add("sbin/vtcon", vtcon_prog_start,
           (uint64_t)(vtcon_prog_end - vtcon_prog_start), FS_MODE_EXEC);
    fs_add("sbin/oledcon", oledcon_prog_start,
           (uint64_t)(oledcon_prog_end - oledcon_prog_start), FS_MODE_EXEC);
    fs_add("bin/ed", ed_prog_start,
           (uint64_t)(ed_prog_end - ed_prog_start), FS_MODE_EXEC);
    fs_add("bin/ptr", ptr_prog_start,
           (uint64_t)(ptr_prog_end - ptr_prog_start), FS_MODE_EXEC);
    fs_add("bin/wm", wm_prog_start,
           (uint64_t)(wm_prog_end - wm_prog_start), FS_MODE_EXEC);
    fs_add("bin/paint", paint_prog_start,
           (uint64_t)(paint_prog_end - paint_prog_start), FS_MODE_EXEC);
    fs_add("test/seek", seek_prog_start,
           (uint64_t)(seek_prog_end - seek_prog_start), FS_MODE_EXEC);
    fs_add("test/fdtest", fdtest_prog_start,
           (uint64_t)(fdtest_prog_end - fdtest_prog_start), FS_MODE_EXEC);
    fs_add("test/redirtest", redirtest_prog_start,
           (uint64_t)(redirtest_prog_end - redirtest_prog_start), FS_MODE_EXEC);
    fs_add("test/stattest", stattest_prog_start,
           (uint64_t)(stattest_prog_end - stattest_prog_start), FS_MODE_EXEC);
    fs_add("test/pipetest", pipetest_prog_start,
           (uint64_t)(pipetest_prog_end - pipetest_prog_start), FS_MODE_EXEC);
    fs_add("test/iovtest", iovtest_prog_start,
           (uint64_t)(iovtest_prog_end - iovtest_prog_start), FS_MODE_EXEC);
    fs_add("test/sigtest", sigtest_prog_start,
           (uint64_t)(sigtest_prog_end - sigtest_prog_start), FS_MODE_EXEC);
    fs_add("test/envtest", envtest_prog_start,
           (uint64_t)(envtest_prog_end - envtest_prog_start), FS_MODE_EXEC);
    fs_add("test/envold", envold_prog_start,
           (uint64_t)(envold_prog_end - envold_prog_start), FS_MODE_EXEC);
    fs_add("test/devtest", devtest_prog_start,
           (uint64_t)(devtest_prog_end - devtest_prog_start), FS_MODE_EXEC);
    fs_add("test/mmaptest", mmaptest_prog_start,
           (uint64_t)(mmaptest_prog_end - mmaptest_prog_start), FS_MODE_EXEC);
    fs_add("bin/uux", uux_prog_start,
           (uint64_t)(uux_prog_end - uux_prog_start), FS_MODE_EXEC);
    fs_add("bin/uname", uname_prog_start,
           (uint64_t)(uname_prog_end - uname_prog_start), FS_MODE_EXEC);
    fs_add("test/locktest", locktest_prog_start,
           (uint64_t)(locktest_prog_end - locktest_prog_start), FS_MODE_EXEC);
    fs_add("test/fattest", fattest_prog_start,
           (uint64_t)(fattest_prog_end - fattest_prog_start), FS_MODE_EXEC);
    fs_add("bin/oled", oled_prog_start,
           (uint64_t)(oled_prog_end - oled_prog_start), FS_MODE_EXEC);
    fs_add("bin/vol", vol_prog_start,
           (uint64_t)(vol_prog_end - vol_prog_start), FS_MODE_EXEC);
    fs_add("test/misalign", misalign_prog_start,
           (uint64_t)(misalign_prog_end - misalign_prog_start), FS_MODE_EXEC);
    fs_add("test/badinsn", badinsn_prog_start,
           (uint64_t)(badinsn_prog_end - badinsn_prog_start), FS_MODE_EXEC);
    fs_add("test/atest", atest_prog_start,
           (uint64_t)(atest_prog_end - atest_prog_start), FS_MODE_EXEC);
    fs_add("test/fptest", fptest_prog_start,
           (uint64_t)(fptest_prog_end - fptest_prog_start), FS_MODE_EXEC);
    fs_add("test/tone", tone_prog_start,
           (uint64_t)(tone_prog_end - tone_prog_start), FS_MODE_EXEC);
    fs_add("test/slow", slow_prog_start,
           (uint64_t)(slow_prog_end - slow_prog_start), FS_MODE_EXEC);
    fs_add("test/crash", crash_prog_start,
           (uint64_t)(crash_prog_end - crash_prog_start), FS_MODE_EXEC);
    fs_add("test/nap", nap_prog_start,
           (uint64_t)(nap_prog_end - nap_prog_start), FS_MODE_EXEC);
    fs_add("test/keywait", keywait_prog_start,
           (uint64_t)(keywait_prog_end - keywait_prog_start), FS_MODE_EXEC);
    fs_add("bin/top", top_prog_start,
           (uint64_t)(top_prog_end - top_prog_start), FS_MODE_EXEC);
    fs_add("bin/sl", sl_prog_start,
           (uint64_t)(sl_prog_end - sl_prog_start), FS_MODE_EXEC);
    /* Caps Lock のまま ls と打った人向けに、同じ ELF を
     * 大文字 LS でも登録する (RAM FS の枠を 1 つ使う) */
    fs_add("bin/LS", sl_prog_start,
           (uint64_t)(sl_prog_end - sl_prog_start), FS_MODE_EXEC);
    fs_add("bin/xmas", xmas_prog_start,
           (uint64_t)(xmas_prog_end - xmas_prog_start), FS_MODE_EXEC);
    fs_add("bin/copy", copy_prog_start,
           (uint64_t)(copy_prog_end - copy_prog_start), FS_MODE_EXEC);
    fs_add("test/gdemo", gdemo_prog_start,
           (uint64_t)(gdemo_prog_end - gdemo_prog_start), FS_MODE_EXEC);
    fs_add("test/gjob", gjob_prog_start,
           (uint64_t)(gjob_prog_end - gjob_prog_start), FS_MODE_EXEC);
#ifdef RECV_EMBED
    fs_add("bin/recv", recv_prog_start,
           (uint64_t)(recv_prog_end - recv_prog_start), FS_MODE_EXEC);
#endif
#ifdef FNV_EMBED
    fs_add("bin/fnv", fnv_prog_start,
           (uint64_t)(fnv_prog_end - fnv_prog_start), FS_MODE_EXEC);
#endif
#ifdef KAREI_EMBED
    /* karei はコマンド名そのもの (実行ビットで表す流儀。
     * 他の埋め込みプログラムも拡張子なしにそろえた) */
    fs_add("bin/karei", karei_prog_start,
           (uint64_t)(karei_prog_end - karei_prog_start), FS_MODE_EXEC);
#endif
#ifdef SMFPLAY_EMBED
    /* smfplay もコマンド名そのもので登録 */
    fs_add("bin/smfplay", smfplay_prog_start,
           (uint64_t)(smfplay_prog_end - smfplay_prog_start), FS_MODE_EXEC);
#endif
#ifdef NAMI_EMBED
    /* nami はコマンド名そのもの (doc/nami-design.md) */
    fs_add("bin/nami", nami_prog_start,
           (uint64_t)(nami_prog_end - nami_prog_start), FS_MODE_EXEC);
    fs_add("test/wavgen", wavgen_prog_start,
           (uint64_t)(wavgen_prog_end - wavgen_prog_start), FS_MODE_EXEC);
#endif
#ifdef IKESU_EMBED
    fs_add("bin/ikesu", ikesu_prog_start,
           (uint64_t)(ikesu_prog_end - ikesu_prog_start), FS_MODE_EXEC);
    fs_add("test/player.wasm", player_wasm_start,
           (uint64_t)(player_wasm_end - player_wasm_start), FS_MODE_FILE);
    fs_add("test/test.mp3", test_mp3_start,
           (uint64_t)(test_mp3_end - test_mp3_start), FS_MODE_FILE);
#endif
}

int fs_count(void)
{
    int i, n = 0;
    for (i = 0; i < FS_MAX_FILES; i++) {
        if (files[i].used) {
            n++;
        }
    }
    return n;
}

uint64_t fs_used(void)
{
    return blocks_used * FS_BLOCK_SIZE;
}

/* index 番目の「生きている」ファイルを返す (readdir 用)。
 * fs_count と対で使う: 0 〜 fs_count()-1 が全部のファイルに
 * 対応する (削除で空いた項は飛ばして数える) */
struct fs_file *fs_at(int index)
{
    int i;
    if (index < 0) {
        return 0;
    }
    for (i = 0; i < FS_MAX_FILES; i++) {
        if (!files[i].used) {
            continue;
        }
        if (index == 0) {
            return &files[i];
        }
        index--;
    }
    return 0;
}

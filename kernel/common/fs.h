#ifndef KOSABAOS_FS_H
#define KOSABAOS_FS_H

#include <stdint.h>

/* パス全体の上限 (バイト、NUL 含まず)。要素ごとの上限は
 * 31 文字で、そちらはパス解決 (trap.c) で見る */
#define FS_NAME_MAX 128

/* RAM ファイルシステムのファイル (fs.c)。
 * データの実体は arena の中のブロックの鎖で持つ
 * (doc/fs-design.md の案A)。読み書きは fs_read_at /
 * fs_write_data 経由で行い、データの生ポインタは外に出さない。
 * 名前は、先頭の '/' を除いた正規化済み絶対パスで持つ
 * (段4: "hello.txt"、"work/memo.txt" の形。ルート直下は
 * そのままファイル名)。ディレクトリも表の項の 1 つで、
 * 親子は名前で結ばれる */
/* モードの既定値 (Unix 風の 9 ビット)。検査するのは
 * 実行ビットだけ (doc/syscalls.md のモードの節) */
#define FS_MODE_FILE 0644  /* データファイル・新規作成 */
#define FS_MODE_EXEC 0755  /* 埋め込みプログラム */
#define FS_MODE_DIR  0755  /* ディレクトリ */
#define FS_MODE_X    0111  /* 実行ビット (どれか立てば実行可) */

struct fs_file {
    char name[FS_NAME_MAX];
    uint32_t first_block;  /* 鎖の最初のブロック (空なら FS_NO_BLOCK) */
    uint64_t size;
    uint32_t mode;  /* Unix 風モード。コマンドかどうかは
                     * 名前の拡張子ではなく実行ビットで表す
                     * (2026-12-14、.elf 改名と対) */
    int used;    /* 表の項が生きているか (段2 の削除対応で導入) */
    int is_dir;  /* ディレクトリか (段4) */
};

#define FS_NO_BLOCK 0xFFFFFFFFu

void fs_init(void);                          /* 初期ファイルを用意する */
struct fs_file *fs_find(const char *name);   /* 名前で探す (無ければ 0) */
int fs_add(const char *name, const unsigned char *src, uint64_t size,
           uint32_t mode);  /* 初期ファイル登録 (モード付き) */
void fs_list(void);                          /* 一覧をコンソールに出す */
int fs_count(void);                          /* ファイルの数 */
uint64_t fs_used(void);                      /* arena の使用バイト数 */
struct fs_file *fs_at(int index);            /* 番号で引く (readdir 用) */
int fs_index(struct fs_file *f);             /* 表の項番号 (stat の inode 相当用、無ければ -1) */
/* 作成。append = 0 は同名を空にし、1 は同名の中身を
 * 保ったまま返す (追記用、Nish の >> 用)。無ければ
 * どちらも空のファイルを作る。ディレクトリは 0 */
struct fs_file *fs_create(const char *name, int append);
int fs_unlink(const char *name);             /* 削除 (無ければ -1) */
int fs_mkdir(const char *name);  /* ディレクトリを作る (失敗 -1) */
int fs_rmdir(const char *name);  /* 空のディレクトリを消す (失敗 -1) */
/* 名前がディレクトリか ("" はルートで、常にディレクトリ) */
int fs_is_dir(const char *name);
/* dir (正規化済み名前、"" = ルート) の index 番目の子を返す。
 * base に子要素の名前だけを書き、is_dir_out に種別を入れる。
 * 子があれば 1、もう無ければ 0 */
int fs_child(const char *dir, int index, char *base, int base_max,
             int *is_dir_out);
/* dir の index 番目の子のモード (子が無ければ 0)。
 * readdir が実行ビットの有無を返すために使う */
uint32_t fs_child_mode(const char *dir, int index);
uint64_t fs_read_at(struct fs_file *f, uint64_t pos,
                    unsigned char *dst, uint64_t n);  /* 位置を指定して読む */
uint64_t fs_write_data(struct fs_file *f, const unsigned char *src,
                       uint64_t n);          /* 末尾へ書く (育てながら) */
uint64_t fs_write_at(struct fs_file *f, uint64_t pos,
                     const unsigned char *src,
                     uint64_t n);  /* 位置を指定して書く (段3) */
/* 長さを伸縮する (ftruncate 89、POSIX ftruncate 基準)。
 * 伸長は間を 0 で埋め、縮小は鎖を切り詰めて残る
 * ブロックの末尾を 0 で埋める (再伸長で古い中身が
 * 見えないため)。成功 0、容量不足 -2 (大きさは変えない) */
int fs_truncate(struct fs_file *f, uint64_t length);

#endif

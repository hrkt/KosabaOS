#ifndef KOSABAOS_KFS_H
#define KOSABAOS_KFS_H

#include <stdint.h>
#include "vfs.h"

/* kfs: KosabaOS 独自ファイルシステム (doc/kosaba-fs-design.md)。
 * 段0は読み専用ドライバで、FAT 上の KOSABA.IMG の中身を
 * /usr に付ける。形式の定数はホスト側生成道具
 * (make_kfs.py) と二重に持つ。両者の一致は、生成した
 * イメージをカーネルで読むテスト (test.sh BO / BQ) が担保する。
 *
 * 形式バージョンの約束:
 *   - スーパーブロックに major / minor を持つ (現在 1.0)
 *   - major が違うイメージは付けない (形式の骨格が変わる
 *     変更は major を上げる)
 *   - minor は後方互換な追加で上げる。ドライバは自分の
 *     知らない minor の 1.x も、未知の incompat フラグが
 *     無ければ読める
 *   - 機能フラグは compat (知らなくても読み書き可) /
 *     ro_compat (知らなければ読み専用で付ける) /
 *     incompat (知らなければ付けない) の 3 種 */

#define KFS_BLOCK_SIZE 4096
#define KFS_INODE_SIZE 128
#define KFS_NAME_MAX 255
/* このドライバが書ける・読める形式バージョン (ソース内の正本。
 * 生成道具 make_kfs.py の KFS_VERSION と一致させる) */
#define KFS_VERSION_MAJOR 1
#define KFS_VERSION_MINOR 0

/* カーネル版との組み合わせで挙動を振る (doc/kosaba-fs-design.md
 * の互換表)。カーネル版は build.sh が VERSION から
 * KOSABA_KERNEL_MAJOR / MINOR / PATCH で渡す */
#ifndef KOSABA_KERNEL_MAJOR
#define KOSABA_KERNEL_MAJOR 0
#endif
#ifndef KOSABA_KERNEL_MINOR
#define KOSABA_KERNEL_MINOR 0
#endif
#ifndef KOSABA_KERNEL_PATCH
#define KOSABA_KERNEL_PATCH 0
#endif

/* ディレクトリ項の種類 (形式上の値) */
#define KFS_DT_REG 1
#define KFS_DT_DIR 2
#define KFS_DT_LINK 3

/* /usr の付け先を決める。KOSABA.IMG があり検査を通れば
 * kfs ボリュームを mnt へ付けて 1、イメージが無ければ 0
 * (呼び出し側が従来の FAT KOSABA/ へ落とす)、イメージは
 * あるが壊れている・版が合わない場合は -1 (付けない) */
int kfs_try_mount_usr(struct vfs_mount *mnt);

extern const struct vfs_ops kfs_ops;

#endif

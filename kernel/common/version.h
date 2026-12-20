/* version.h -- カーネルのバージョン文字列
 *
 * 実機や Wasm デモで「いま動いているカーネルはどの版か」を
 * 知るための文字列。人の呼び名になる番号 (例: 0.2.0) は
 * リポジトリ直下の VERSION ファイルが正本で、正確な出所は
 * git の短いハッシュ (作業ツリーが汚れていれば -dirty 付き)
 * で示す。ビルド番号は git rev-list --count HEAD (コミット
 * 総数) で、コミットごとに自動で上がる。build.sh が
 * -DKOSABAOS_VERSION=...、-DKOSABA_BUILD_NUMBER=...、
 * -DKERNEL_VERSION=... で渡し、表示は
 * 「0.2.0+build.<N> (<ハッシュ>)」の形になる。VERSION が
 * 読めない・git が無い環境や、build.sh を通さないビルドでは
 * 番号もビルド番号もハッシュも "unknown" になる
 * (ビルドは壊れない)。
 *
 * 生成ヘッダにしないのは、ハッシュが変わるたびにファイルの
 * 差分として現れたり、再ビルドの判定を乱したりしないため。
 * 文字列はブートログ (kernel.c) と kernel_version syscall
 * (35、trap.c) の両方が KERNEL_VERSION_STRING から読むので、
 * 表示は常に一致する。
 */

#ifndef KOSABAOS_VERSION_H
#define KOSABAOS_VERSION_H

#ifndef KOSABAOS_VERSION
#define KOSABAOS_VERSION "unknown"
#endif

#ifndef KERNEL_VERSION
#define KERNEL_VERSION "unknown"
#endif

#ifndef KOSABA_BUILD_NUMBER
#define KOSABA_BUILD_NUMBER "unknown"
#endif

/* 番号とハッシュを並べた表示文字列。文字列リテラルの
 * 連結で組み立てるので、置き場は静的領域に 1 つだけ */
#define KERNEL_VERSION_STRING \
    KOSABAOS_VERSION "+build." KOSABA_BUILD_NUMBER " (" KERNEL_VERSION ")"

#endif

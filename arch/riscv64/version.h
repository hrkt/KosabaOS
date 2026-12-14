/* version.h -- カーネルのバージョン文字列
 *
 * 実機や Wasm デモで「いま動いているカーネルはどの版か」を
 * 知るための文字列。build.sh がビルド時に git の短い
 * ハッシュ (作業ツリーが汚れていれば -dirty 付き) を
 * -DKERNEL_VERSION=... で渡す。git が無い環境や、build.sh
 * を通さないビルドでは "unknown" になる (ビルドは壊れない)。
 *
 * 生成ヘッダにしないのは、ハッシュが変わるたびにファイルの
 * 差分として現れたり、再ビルドの判定を乱したりしないため。
 * 文字列はブートログ (kernel.c) と kernel_version syscall
 * (35、trap.c) の両方がこのマクロから読むので、表示は
 * 常に一致する。
 */

#ifndef KOSABAOS_VERSION_H
#define KOSABAOS_VERSION_H

#ifndef KERNEL_VERSION
#define KERNEL_VERSION "unknown"
#endif

#endif

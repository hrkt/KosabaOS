#ifndef KOSABAOS_BOARD_H
#define KOSABAOS_BOARD_H

/* board.h (virt) -- QEMU virt ボードの特性を共通コードへ伝える。
 *
 * ボード層の約束: ボードごとに違うもの (入口の特権モード、UART の
 * 種類と住所、配置アドレス) は boards/<名前>/ の中に閉じ込め、
 * 共通コード (kernel.c など) はこの board.h の宣言だけを見る。
 * 新しいボードは boards/ にフォルダを足して BOARD=<名前> で選ぶ。
 */

/* 起動メッセージに出すボード名と特権モードの印 */
#define BOARD_NAME "virt"
#define BOARD_HELLO_SUFFIX "(S-mode)"

/* S モード前提の仕組み (SBI タイマ、Sv39 ページング、ユーザーモード
 * 実行) が使えるか。virt では OpenSBI が S モードで渡してくるので 1。
 * 使えないボードでは 0 にして、kmain がその初期化と起動を飛ばす。 */
#define BOARD_FEATURE_SMODE_PATH 1

/* M モードのトラップは使わない (virt では SBI + S モードの trap)。 */
#define BOARD_FEATURE_MMODE_TRAP 0

/* LCD は無い (ステータス表示はシリアルだけ)。 */
#define BOARD_FEATURE_LCD 0

/* オーディオの実デバイスは無い (syscall 40〜42 は
 * trap.c のダミー実装が受ける)。 */
#define BOARD_FEATURE_AUDIO 0

/* ページフォルトは現行仕様どおり独立番号 (12/13/15) で届く */
#define BOARD_DRAFT_FAULT_CODES 0

/* vm.c の追加マップ用フックは無い (LCD 用 MMIO のような
 * ボード都合の割り当てが無いため)。 */
#define BOARD_FEATURE_VM_HOOK 0

/* ホストブリッジ (doc/host-bridge-design.md) のプローブを
 * するか。virt の未割り当て帯 0x10009000 に置く約束で、
 * 本物の QEMU では不在 (プローブ読みが access fault)、
 * Wasm デモのエミュレータでは在る。判定は bridge.c。 */
#define BOARD_FEATURE_HOST_BRIDGE 1

/* 仮想ディスプレイ (doc/wasm-display-design.md) のプローブを
 * するか。virt の未割り当て帯 0x1000b000 に置く約束で、
 * 本物の QEMU では不在 (プローブ読みが access fault)、
 * Wasm デモのエミュレータでは在る。判定は display.c。
 * BOARD_FEATURE_LCD とは独立 (virt に LCD は無いが
 * 表示デバイスは有り得る、という区別)。 */
#define BOARD_FEATURE_HOST_DISPLAY 1

/* 仮想オーディオ (doc/wasm-audio-design.md) のプローブを
 * するか。virt の未割り当て帯 0x1000a000 に置く約束で、
 * 本物の QEMU では不在 (プローブ読みが access fault で
 * 従来のダミー挙動に落ちる)、Wasm デモのエミュレータ
 * では在る。判定は host_audio.c。BOARD_FEATURE_AUDIO
 * とは独立 (virt に実デバイスは無いが、ホスト側の
 * 再生デバイスは有り得る、という区別)。 */
#define BOARD_FEATURE_HOST_AUDIO 1

/* vm.c の TLB フラッシュ: 現行仕様の sfence.vma */
#define BOARD_SFENCE_VMA() __asm__ volatile("sfence.vma zero, zero")

/* trap.c のタイマ: QEMU virt の CLINT は 10MHz */
#define BOARD_TIMER_HZ 10000000ULL

/* ユーザープログラムの領域の大きさ (vm.h が参照する)。
 * 物理メモリは固定配置ではなく、下のプールからページ単位で
 * 実需割り当てする (exec 多段化)。virt の RAM は 0x80000000
 * から 128MB あるので余裕がある。
 * カーネル (0x80200000〜) には 16MB 空けてある: FS の arena を
 * 8MB に広げたので、カーネルの BSS が大きくなるため。
 * データ領域は 4MB: IwaC のセルフホスト (コンパイル済み iwac の
 * 静的データ約 2.9MB) を載せるため (2026-11-03 に案A として決定)。
 * スタックの仮想アドレス末尾も合わせて 0x40800000 に移る。 */
#define BOARD_CODE_SIZE      (2ULL * 1024 * 1024)
#define BOARD_DATA_SIZE      (4ULL * 1024 * 1024)
#define BOARD_STACK_SIZE     (2ULL * 1024 * 1024)
/* スタック領域の仮想アドレス末尾 (データ領域の直後) */
#define BOARD_STACK_TOP_VA   0x40800000UL

/* 匿名 mmap 専用領域 (doc/heap-design.md 段1)。スタックの上に
 * 置く。VA の枠は 16MB で、物理ページは mmap のたびに
 * プールから連続確保する (枠いっぱいまで使うとは限らない) */
#define BOARD_MMAP_VA        0x40800000UL
#define BOARD_MMAP_SIZE      (16ULL * 1024 * 1024)

/* vm.c の下段ページテーブルプールの枚数 (1 枚で VA 2MB 分)。
 * コード 1 + データ 2 + スタック 1 + mmap 8 = 12 枚が要るので、
 * 余裕を見て 16 枚 */
#define BOARD_PT_POOL_TABLES 16

/* ページアロケータ (page.c) のプール範囲。RAM の末尾側を広く
 * 取る。ユーザープログラムのページは全部ここから出る
 * (旧来の固定の親子セットは廃止した) */
#define BOARD_PAGE_POOL_BASE 0x82200000UL
#define BOARD_PAGE_POOL_END  0x88000000UL

/* RAM FS の大きさ (fs.c が参照する)。virt は IwaC のセルフホスト
 * (約 3MB の ELF を読み書きする) に合わせて広く取る。
 * ファイルはブロックチェーン式で書いた分だけ育つので、
 * 作成時の予約は無い (doc/fs-design.md の段1で変更) */
#define BOARD_FS_ARENA_SIZE    (8ULL * 1024 * 1024)

#endif

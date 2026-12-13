/* bridge.h -- ホストブリッジのデバイス口 (doc/host-bridge-design.md)
 *
 * Wasm デモのエミュレータ (riscv-rust) 側に置いた専用
 * デバイスと、バイト列を交換するための最小ドライバ。
 * syscall 59 (host_bridge) の実体は trap.c にあり、ここは
 * レジスタの読み書きだけを受け持つ。
 *
 * レジスタ配置 (ベース 0x10009000、バイト単位アクセス):
 *   +0x00 ID0..ID3  読み専用。マジック "KHB1"
 *   +0x04 STATUS    読み専用。bit0 = 応答バイトあり、
 *                   bit1 = リクエスト送信可、
 *                   bit2 = 応答完了 (ホストが全部入れた)
 *   +0x05 DATA      書き = リクエスト FIFO へ 1 バイト、
 *                   読み = 応答 FIFO から 1 バイト取り出す
 *   +0x06 CONTROL   書き専用。bit0 = FIFO と完了印を消す
 *                   (交換の開始前に書く)
 *
 * 実機と本物の QEMU virt にはこのデバイスが無い。
 * BOARD_FEATURE_HOST_BRIDGE が 1 のボード (virt) だけが
 * 起動時にプローブし、無ければ不在として記録する。
 * 0 のボード (k210) はアドレスに一切触らない。
 */

#ifndef KOSABAOS_BRIDGE_H
#define KOSABAOS_BRIDGE_H

#include <stdint.h>

/* 起動時のプローブ。trap_init と vm_init の後、スケジューラ
 * 開始前に呼ぶこと (プローブ読みの access fault を
 * trap_handler が捕まえる前提のため)。結果をブートログへ
 * 1 行残す */
void bridge_probe(void);

/* デバイスが居るか (プローブ結果) */
int bridge_present(void);

/* 交換の開始: FIFO と完了印を消す */
void bridge_reset(void);

/* リクエストを 1 バイト送る (FIFO が満杯でも落とさない
 * 前提。リクエスト上限 1024 バイトに対して FIFO は
 * それより大きい) */
void bridge_send_byte(unsigned char c);

/* 応答バイトが届いているか */
int bridge_resp_ready(void);

/* 応答を 1 バイト取り出す (bridge_resp_ready が真のとき) */
unsigned char bridge_recv_byte(void);

/* ホストが応答を全部入れ終わったか */
int bridge_resp_done(void);

/* プローブ中の access fault かを trap_handler が聞く口。
 * そうなら 1 を返し、呼び出し側が sepc を次の命令へ進める */
int bridge_probe_fault(uint64_t code, uint64_t stval);

#endif

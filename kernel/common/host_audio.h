#ifndef KOSABAOS_HOST_AUDIO_H
#define KOSABAOS_HOST_AUDIO_H

#include <stdint.h>

/* host_audio.h -- 仮想オーディオデバイスの口 (Wasm デモ連携)
 *
 * Wasm デモのエミュレータ (riscv-rust fork) に足した PCM
 * FIFO デバイス 0x1000a000 への口。ホストブリッジ
 * (bridge.h)・仮想ディスプレイ (display.h) と同じ形で、
 * 起動時にプローブして有無を判定し、不在 (本物の QEMU
 * virt) では従来のダミー挙動 (無音で成功、FNV 帳簿) に
 * 落ちる。設計は doc/wasm-audio-design.md。
 *
 * レジスタはバイトアクセス (エミュレータの MMIO が
 * バイト単位のため、bridge / display と同じ約束):
 *   +0x00 ID0..ID3  読み専用マジック "KAU1"
 *   +0x04 STATUS    bit0 FIFO に空き / bit1 再生中 /
 *                   bit2 FIFO 非空
 *   +0x05 CONTROL   bit0 FIFO クリア / bit1 開始 /
 *                   bit2 停止 (FIFO は残す) /
 *                   bit3 フラッシュ (FIFO クリア +
 *                   ホスト側の再生キュー破棄要求)
 *   +0x06 RATE0..2  サンプルレート Hz (24bit LE)
 *   +0x09 CHANNELS  1 または 2
 *   +0x0c DATA0..3  書き専用、PCM バイト push。
 *                   ワード書きで 4 バイト (2 サンプル)
 *                   を順に積める
 *   +0x10 FREE0..2  FIFO 空きバイト数 (24bit LE)
 *   +0x14 PLAYED0..3 ホストが実際に再生したフレーム数
 *                   (32bit LE、読み専用。ホストが Web
 *                   Audio の進行に合わせて書き戻す。
 *                   音声時計 syscall 53 の材料)
 *   +0x18 GEN0..3   ストリーム世代 (32bit LE、読み専用。
 *                   開始のたびに増え、ホストが新しい
 *                   ストリームに気づいて再生済み数の
 *                   数え直しをするための合図)
 *
 * PCM は符号付き 16bit LE インターリーブのまま運び、
 * Float32 変換と再生はホスト側 (Web Audio) が担う。
 * FIFO が満ちたらカーネル側 audio_write が待ち、それが
 * ゲストを実時間へペーシングする (syscall 41 の契約
 * どおり)。 */

/* 起動時に一度だけ呼ぶ。不在判定は bridge と同じく
 * プローブ読みのフォルト捕捉 (host_audio_probe_fault) */
void host_audio_probe(void);
int host_audio_probe_fault(uint64_t code, uint64_t stval);
int host_audio_present(void);

/* ストリーム開始: FIFO を空にし、レートとチャンネル数を
 * 書いて開始する。対応できないレートは -1 */
int host_audio_open(uint64_t rate, uint64_t channels);

/* FIFO の空きバイト数 */
uint64_t host_audio_free(void);

/* ホストが実際に再生したフレーム数 (このストリーム分)。
 * ホストが書き戻していない間は 0 */
uint64_t host_audio_played(void);

/* PCM を FIFO へ。空き確認は呼び出し側
 * (満杯なら捨てられるだけなので、待つ判断は上位)。
 * push_word は 2 サンプル分を 1 回のワード書きで積む
 * (エミュレータが下位バイトから順に分解する) */
void host_audio_push(unsigned char c);
void host_audio_push_word(uint32_t w);

/* 通常終了: 停止だけして FIFO の残りはホストに
 * 最後まで再生させる。流し切りの待ちは呼び出し側
 * (trap.c の audio_close) が host_audio_played() を
 * 見て行う */
void host_audio_close(void);

/* 強制終了: FIFO を捨て、ホスト側に積まれた再生分も
 * 破棄させる (Ctrl-C で音も止めるため) */
void host_audio_flush(void);

#endif

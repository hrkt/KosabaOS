/* host_audio.c -- 仮想オーディオデバイスの口 (host_audio.h 参照)
 *
 * 不在判定は bridge.c / display.c と同じ形: 本物の QEMU
 * virt で未割り当てアドレス 0x1000a000 を読むと load
 * access fault (scause 5) でトラップするので、起動時に
 * 一度だけ「プローブ中」の旗を立てて ID を読み、
 * フォルトが来たら trap_handler が
 * host_audio_probe_fault() で受け止めて不在と記録する。
 * riscv-rust 上ではデバイスが居ればマジック "KAU1" が
 * 読め、居なければ未実装 MMIO として 0 が返る。
 *
 * 2026-12-14 の段0実測では karei の FM 描画が実時間
 * 予算の 11〜39 倍で、ストリーミング再生は中止した
 * (doc/wasm-audio-design.md)。今回は単音 BGM (xmas) の
 * ような軽い生成なら間に合う、という範囲でデバイスと
 * 経路だけを実装する。 */

#include <stdint.h>
#include "board.h"
#include "host_audio.h"
#include "klog.h"

#if BOARD_FEATURE_HOST_AUDIO

#define HOST_AUDIO_BASE 0x1000a000UL
#define REG_ID       0x00
#define REG_STATUS   0x04
#define REG_CONTROL  0x05
#define REG_RATE     0x06
#define REG_CHANNELS 0x09
#define REG_DATA     0x0c
#define REG_FREE     0x10
#define REG_PLAYED   0x14

#define CONTROL_CLEAR 0x01
#define CONTROL_START 0x02
#define CONTROL_STOP  0x04
#define CONTROL_FLUSH 0x08

static volatile unsigned char *const audio_regs =
    (volatile unsigned char *)HOST_AUDIO_BASE;

static int audio_found = 0;
static int probe_armed = 0;
static int probe_faulted = 0;

void host_audio_probe(void)
{
    static const char magic[4] = { 'K', 'A', 'U', '1' };
    int i;

    probe_faulted = 0;
    probe_armed = 1;
    /* ここで access fault になっても trap_handler が
     * 受け止めて次の命令へ戻す。読み捨てた値は使わない
     * (フォルトした読みの宛先レジスタは不定のため) */
    (void)audio_regs[REG_ID];
    probe_armed = 0;
    if (probe_faulted) {
        audio_found = 0;
        kputs("audio: virtual audio absent (probe fault)\n");
        return;
    }
    for (i = 0; i < 4; i++) {
        if (audio_regs[REG_ID + i] != (unsigned char)magic[i]) {
            audio_found = 0;
            kputs("audio: virtual audio absent\n");
            return;
        }
    }
    audio_found = 1;
    kputs("audio: virtual audio present\n");
}

int host_audio_probe_fault(uint64_t code, uint64_t stval)
{
    if (probe_armed && code == 5 &&
        stval >= HOST_AUDIO_BASE &&
        stval < HOST_AUDIO_BASE + 0x100) {
        probe_faulted = 1;
        return 1;
    }
    return 0;
}

int host_audio_present(void)
{
    return audio_found;
}

int host_audio_open(uint64_t rate, uint64_t channels)
{
    if (!audio_found) {
        return -1;
    }
    /* Web Audio へそのまま渡すので、常識的な範囲だけ
     * 受ける。範囲外はダミー時代と違って open を
     * 失敗させる (ボード側ドライバが対応レートを決める
     * という syscall 40 の約束どおり) */
    if (rate < 8000 || rate > 96000) {
        return -1;
    }
    audio_regs[REG_CONTROL] = CONTROL_CLEAR | CONTROL_STOP;
    audio_regs[REG_RATE] = (unsigned char)(rate & 0xFF);
    audio_regs[REG_RATE + 1] =
        (unsigned char)((rate >> 8) & 0xFF);
    audio_regs[REG_RATE + 2] =
        (unsigned char)((rate >> 16) & 0xFF);
    audio_regs[REG_CHANNELS] = (unsigned char)channels;
    audio_regs[REG_CONTROL] = CONTROL_START;
    return 0;
}

uint64_t host_audio_free(void)
{
    return (uint64_t)audio_regs[REG_FREE]
        | ((uint64_t)audio_regs[REG_FREE + 1] << 8)
        | ((uint64_t)audio_regs[REG_FREE + 2] << 16);
}

uint64_t host_audio_played(void)
{
    return (uint64_t)audio_regs[REG_PLAYED]
        | ((uint64_t)audio_regs[REG_PLAYED + 1] << 8)
        | ((uint64_t)audio_regs[REG_PLAYED + 2] << 16)
        | ((uint64_t)audio_regs[REG_PLAYED + 3] << 24);
}

void host_audio_push(unsigned char c)
{
    audio_regs[REG_DATA] = c;
}

void host_audio_push_word(uint32_t w)
{
    *(volatile uint32_t *)(audio_regs + REG_DATA) = w;
}

void host_audio_close(void)
{
    if (audio_found) {
        audio_regs[REG_CONTROL] = CONTROL_STOP;
    }
}

void host_audio_flush(void)
{
    if (audio_found) {
        audio_regs[REG_CONTROL] = CONTROL_FLUSH;
    }
}

#else /* !BOARD_FEATURE_HOST_AUDIO */

/* このボードには仮想オーディオの置き場所が無い
 * (k210)。アドレスには一切触らず、不在として振る舞う */

void host_audio_probe(void)
{
    kputs("audio: virtual audio absent (board)\n");
}

int host_audio_probe_fault(uint64_t code, uint64_t stval)
{
    (void)code;
    (void)stval;
    return 0;
}

int host_audio_present(void)
{
    return 0;
}

int host_audio_open(uint64_t rate, uint64_t channels)
{
    (void)rate;
    (void)channels;
    return -1;
}

uint64_t host_audio_free(void)
{
    return 0;
}

uint64_t host_audio_played(void)
{
    return 0;
}

void host_audio_push(unsigned char c)
{
    (void)c;
}

void host_audio_push_word(uint32_t w)
{
    (void)w;
}

void host_audio_close(void) {}
void host_audio_flush(void) {}

#endif

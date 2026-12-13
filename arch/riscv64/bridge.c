/* bridge.c -- ホストブリッジのデバイス口 (bridge.h 参照)
 *
 * 不在判定の要: 本物の QEMU virt で未割り当てアドレス
 * 0x10009000 を読むと、0 が返るのではなく load access
 * fault (scause 5) でトラップする。そこで起動時に一度だけ
 * 「プローブ中」の旗を立てて ID を読み、フォルトが来たら
 * trap_handler が bridge_probe_fault() で受け止めて
 * 不在と記録し、読み命令の次へ戻す。riscv-rust 上では
 * デバイスが居ればマジック "KHB1" が読め、居なければ
 * 未実装 MMIO として 0 が返るので、どちらでも判定できる。
 */

#include <stdint.h>
#include "board.h"
#include "bridge.h"
#include "klog.h"

#if BOARD_FEATURE_HOST_BRIDGE

#define BRIDGE_BASE 0x10009000UL
#define REG_ID      0x00
#define REG_STATUS  0x04
#define REG_DATA    0x05
#define REG_CONTROL 0x06

#define STATUS_RESP_READY 0x01
#define STATUS_SEND_READY 0x02
#define STATUS_RESP_DONE  0x04

static volatile unsigned char *const bridge_regs =
    (volatile unsigned char *)BRIDGE_BASE;

static int bridge_found = 0;
static int probe_armed = 0;
static int probe_faulted = 0;

void bridge_probe(void)
{
    static const char magic[4] = { 'K', 'H', 'B', '1' };
    int i;

    probe_faulted = 0;
    probe_armed = 1;
    /* ここで access fault になっても trap_handler が
     * 受け止めて次の命令へ戻す。読み捨てた値は使わない
     * (フォルトした読みの宛先レジスタは不定のため) */
    (void)bridge_regs[REG_ID];
    probe_armed = 0;
    if (probe_faulted) {
        bridge_found = 0;
        kputs("bridge: host bridge absent (probe fault)\n");
        return;
    }
    for (i = 0; i < 4; i++) {
        if (bridge_regs[REG_ID + i] != (unsigned char)magic[i]) {
            bridge_found = 0;
            kputs("bridge: host bridge absent\n");
            return;
        }
    }
    bridge_found = 1;
    kputs("bridge: host bridge present\n");
}

int bridge_probe_fault(uint64_t code, uint64_t stval)
{
    if (probe_armed && code == 5 &&
        stval >= BRIDGE_BASE && stval < BRIDGE_BASE + 0x100) {
        probe_faulted = 1;
        return 1;
    }
    return 0;
}

int bridge_present(void)
{
    return bridge_found;
}

void bridge_reset(void)
{
    bridge_regs[REG_CONTROL] = 0x01;
}

void bridge_send_byte(unsigned char c)
{
    bridge_regs[REG_DATA] = c;
}

int bridge_resp_ready(void)
{
    return (bridge_regs[REG_STATUS] & STATUS_RESP_READY) != 0;
}

unsigned char bridge_recv_byte(void)
{
    return bridge_regs[REG_DATA];
}

int bridge_resp_done(void)
{
    return (bridge_regs[REG_STATUS] & STATUS_RESP_DONE) != 0;
}

#else /* !BOARD_FEATURE_HOST_BRIDGE */

/* このボードにはブリッジの置き場所が無い (k210)。
 * アドレスには一切触らず、不在として振る舞う */

void bridge_probe(void)
{
    kputs("bridge: host bridge absent (board)\n");
}

int bridge_probe_fault(uint64_t code, uint64_t stval)
{
    (void)code;
    (void)stval;
    return 0;
}

int bridge_present(void)
{
    return 0;
}

void bridge_reset(void) {}
void bridge_send_byte(unsigned char c) { (void)c; }
int bridge_resp_ready(void) { return 0; }
unsigned char bridge_recv_byte(void) { return 0; }
int bridge_resp_done(void) { return 0; }

#endif

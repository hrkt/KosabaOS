/* smp.c -- hart1 の起こしとハートビート (doc/smp-design.md 段1) */

#include "smp.h"
#include "board.h"
#include "klog.h"
#include "proc.h"
#include "arch_trap.h"

struct hart_state hart1_state;

volatile uint64_t smp_heartbeat;
volatile uint64_t smp_hart1_alive;
volatile uint64_t smp_hart1_fault;

/* hart1 オーディオ供給係との受け渡し (段1 案B、doc/realtime-audio-design.md)。
 * request は hart0 が書き hart1 が読み、acked はその逆。
 * キャッシュ非コヒーレント (K210) の追い出し作法もここに閉じる */
static volatile uint64_t audio_feed_request; /* 0 = 停止要求 */
static volatile uint64_t audio_feed_acked;   /* 0 = 停止済み */
static uint64_t audio_feed_gen;
static arch_audio_step_fn audio_step_cb;

static int hart1_audio_poll(void)
{
    uint64_t req = audio_feed_request;
    if (req == 0) {
        if (audio_feed_acked != 0) {
            audio_feed_acked = 0;
        }
        return 0;
    }
    if (audio_feed_acked != req) {
        audio_feed_acked = req;
    }
    if (audio_step_cb != 0) {
        audio_step_cb();
    }
    return 1;
}

int arch_audio_worker_start(arch_audio_step_fn step_fn)
{
    smp_evict_cache();
    if (!smp_hart1_alive || smp_hart1_fault != 0 || step_fn == 0) {
        return 0;
    }
    audio_step_cb = step_fn;
    audio_feed_gen++;
    if (audio_feed_gen == 0) {
        audio_feed_gen = 1;
    }
    audio_feed_request = audio_feed_gen;
    smp_evict_cache();
    return 1;
}

void arch_audio_worker_stop(void)
{
    uint64_t t0 = arch_time_raw();
    audio_feed_request = 0;
    smp_evict_cache();
    while (audio_feed_acked != 0 && smp_hart1_fault == 0) {
        if (arch_time_raw() - t0 > arch_time_freq() / 10) {
            kputs("audio: hart1 feeder stop timeout\n");
            break;
        }
        sched_poll();
        smp_evict_cache();
    }
    smp_evict_cache();
}

int arch_audio_worker_faulted(void)
{
    return smp_hart1_fault != 0;
}

void arch_audio_worker_sync(void)
{
    smp_evict_cache();
}

/* キャッシュ追い出し用のダミー領域 (128KB)。K210 の
 * D キャッシュ (32KB と言われる) より大きく流し読み
 * すると、自ハートのキャッシュラインが全部入れ替わり、
 * dirty な行はメモリへ書き戻され、stale な行は捨て
 * られる。K210 のキャッシュはハート間でコヒーレント
 * でないので、ハート間の受け渡しでは「書いた側が追い
 * 出して書き戻す」「読む側が追い出して読み直す」が
 * 段1 の実測で得た作法 (doc/smp-design.md)。
 * virt では無害な空転になる */
static char evbuf[131072];

void smp_evict_cache(void)
{
    volatile char *p = evbuf;
    uint64_t sum = 0;
    int i;
    for (i = 0; i < 131072; i += 64) {
        sum += (uint64_t)p[i];
    }
    (void)sum;
}

void smp_start(void)
{
    int rc = board_start_hart1();
    if (rc == 0) {
        kputs("smp: hart1 start requested\n");
    } else {
        kputs("smp: hart1 not started (");
        if (rc < 0) {
            kputc('-');
            kput_dec((uint64_t)(-(int64_t)rc));
        } else {
            kput_dec((uint64_t)rc);
        }
        kputs(")\n");
    }
}

void hart1_main(uint64_t hartid)
{
    hart1_state.hartid = hartid;
    board_hart1_mark(0xC3);  /* S の hart1_main に着いた */
    smp_hart1_alive = 1;
    for (;;) {
        /* 段1 案B (2026-12-04): audio の DMA 供給係を
         * 引き受ける。再生係は DMA 化で一度引退した
         * (2026-11-21) が、装填の管理だけは hart0 の
         * SIE 落ちに巻き込まれない hart1 が向いている
         * (doc/realtime-audio-design.md 段1)。
         * 周の頭の追い出しが作法の要: 前の周の自分の
         * 書き (管理状態・帳簿・応答フラグ) をメモリへ
         * 出し、自分のキャッシュに残った古い行 (相手の
         * 要求フラグ・tail) を捨てて読み直させる。
         * K210 ではこれをしないと相手の更新が見えない */
        smp_evict_cache();
        if (hart1_audio_poll()) {
            smp_heartbeat++;
            continue;
        }
        /* 平常時: 生きている印に数え続ける。数えた行は
         * 次の周の頭の追い出しで書き戻される */
        {
            int i;
            for (i = 0; i < 1024; i++) {
                smp_heartbeat++;
            }
        }
    }
}

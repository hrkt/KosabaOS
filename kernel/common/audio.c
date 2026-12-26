/* audio.c -- オーディオ syscall (40〜42, 50, 53) とリング/DMA 供給
 *
 * 仕様は doc/syscalls.md (Ikesu 段2の確定仕様)。
 * 副コアへの DMA 供給委譲とキャッシュ同期は smp.h の arch 境界
 * (arch_audio_worker_*) の後ろに閉じ、ここには特定アーキの SMP
 * 前提を持ち込まない。
 */

#include <stdint.h>
#include "audio.h"
#include "board.h"
#include "arch_trap.h"
#include "uaccess.h"
#include "klog.h"
#include "proc.h"
#include "smp.h"
#include "host_audio.h"

/* シグナル・優先ポーリングの連携口 (trap.c → 将来 signal.c / syscall.c) */
extern int signal_poll_input(struct arch_trap_frame *frame);
extern int sig_take_pending_cur(void);
extern void trap_poll_priority(void);

#define AUDIO_SIG_EINTR (-4)
#define FNV1A64_OFFSET 14695981039346656037ULL /* 0xcbf29ce484222325 */
#define FNV1A64_PRIME 1099511628211ULL         /* 0x100000001b3 */

static int audio_open_flag;      /* 1 = 開いている */
static int audio_host_flag;      /* 1 = 仮想オーディオへ送るストリーム */
static int audio_owner_level = -1;  /* 開いた段 (終了時の強制後始末用) */
static uint64_t audio_rate;      /* audio_open の a0 の保持 */
static uint64_t audio_channels;  /* 1 または 2 */
static uint64_t audio_fnv;       /* 受けたバイト列の FNV-1a 64bit */
static uint64_t audio_samples;   /* 受け付けた総サンプル数 */
static int audio_vol_shift = 1;  /* 音量シフト (syscall 50、既定は半分) */
#define AUDIO_VOL_MUTE 5

int audio_is_open(void)
{
    return audio_open_flag;
}

static void kput_hex16(uint64_t x)
{
    int i;
    for (i = 60; i >= 0; i -= 4) {
        int d = (int)((x >> i) & 0xF);
        kputc((char)(d < 10 ? '0' + d : 'a' + (d - 10)));
    }
}

#if BOARD_FEATURE_AUDIO
/* --- リングバッファと供給 (追補3 + DMA 化) -------------------------- */
#define AUDIO_RING_BYTES 65536u  /* 2 の冪。8192 フレーム = 約 186ms 分 */
#define AUDIO_RING_MASK  (AUDIO_RING_BYTES - 1)
#define AUDIO_FEED_TICKS (arch_time_freq() / 10000)  /* フィード間隔 100µs */

static unsigned char audio_ring[AUDIO_RING_BYTES]
    __attribute__((aligned(8)));
static volatile uint64_t audio_ring_head;  /* 食べ手の読み位置 */
static volatile uint64_t audio_ring_tail;  /* 作り手の書き位置 */
static volatile uint64_t audio_underruns;  /* 無音を流したフレーム数 */
static int audio_stream_live;              /* 1 フレームでも流れたら 1 */

static int audio_dma_active;  /* このストリームは DMA が汲む */
static int audio_feed_worker; /* このストリームは副コア供給係が担当 */

#define AUDIO_DMA_BLOCK_FRAMES 1024
#define AUDIO_SILENCE_FRAMES 64
static uint32_t audio_silence_block[AUDIO_DMA_BLOCK_FRAMES];
static uint64_t dma_head;
static int dma_block_active;
static int dma_block_silence;
static uint64_t dma_block_frames;
static int dma_started;
static int audio_dma_closing;

#define AUDIO_LATE_FIFO_US 180
static uint64_t dma_block_due;
static uint64_t audio_late_count;
static uint64_t audio_late_us;
static uint64_t audio_late_max_us;

static uint64_t audio_out_frames;
static uint64_t audio_first_arm;
static uint64_t audio_step_last;
static uint64_t audio_step_gap_max_us;

static uint64_t audio_tail_local;

static void dma_arm_set_due(uint64_t frames)
{
    uint64_t rate = board_audio_actual_rate();
    if (rate == 0) {
        rate = audio_rate;
    }
    if (rate == 0) {
        dma_block_due = 0;
        return;
    }
    dma_block_due = board_audio_now() + frames * arch_time_freq() / rate;
}

static void dma_note_late(void)
{
    uint64_t now = board_audio_now();
    uint64_t late_us;
    if (dma_block_due == 0 || now <= dma_block_due) {
        return;
    }
    late_us = (now - dma_block_due) * 1000000 / arch_time_freq();
    if (late_us <= AUDIO_LATE_FIFO_US) {
        return;
    }
    audio_late_count++;
    audio_late_us += late_us - AUDIO_LATE_FIFO_US;
    if (late_us > audio_late_max_us) {
        audio_late_max_us = late_us;
    }
}

static uint64_t ring_used(void)
{
    return (audio_ring_tail - audio_ring_head) & AUDIO_RING_MASK;
}

uint64_t audio_timer_deadline(uint64_t next_deadline)
{
    uint64_t feed = arch_time_raw() + AUDIO_FEED_TICKS;
    if (audio_open_flag && !audio_feed_worker && feed < next_deadline) {
        return feed;
    }
    return next_deadline;
}

static int ring_peek_frame(uint16_t *l, uint16_t *r)
{
    uint64_t h = audio_ring_head;
    if (ring_used() < 8) {
        return 0;
    }
    *l = (uint16_t)audio_ring[h];
    *l |= (uint16_t)((uint16_t)audio_ring[(h + 1) &
                                          AUDIO_RING_MASK] << 8);
    *r = (uint16_t)audio_ring[(h + 4) & AUDIO_RING_MASK];
    *r |= (uint16_t)((uint16_t)audio_ring[(h + 5) &
                                          AUDIO_RING_MASK] << 8);
    return 1;
}

static void ring_drop_frame(void)
{
    audio_ring_head = (audio_ring_head + 8) & AUDIO_RING_MASK;
}

static int ring_pop_frame(uint16_t *l, uint16_t *r)
{
    if (!ring_peek_frame(l, r)) {
        return 0;
    }
    ring_drop_frame();
    return 1;
}

static void audio_dma_step(void)
{
    {
        uint64_t now = board_audio_now();
        if (audio_step_last != 0 &&
            (dma_block_active || ring_used() >= 8)) {
            uint64_t gap_us =
                (now - audio_step_last) * 1000000 / arch_time_freq();
            if (gap_us > audio_step_gap_max_us) {
                audio_step_gap_max_us = gap_us;
            }
        }
        audio_step_last = now;
    }
    if (dma_block_active) {
        if (!board_audio_dma_done()) {
            return;
        }
        dma_note_late();
        audio_out_frames += dma_block_frames;
        if (dma_block_silence) {
            audio_underruns += dma_block_frames;
        } else {
            dma_head = (dma_head + dma_block_frames * 8) &
                       AUDIO_RING_MASK;
            audio_ring_head = dma_head;
            board_audio_dma_note_frames(dma_block_frames);
            audio_stream_live = 1;
        }
        dma_block_active = 0;
    }
    if (ring_used() >= 8) {
        uint64_t frames = ring_used() / 8;
        uint64_t contig = (AUDIO_RING_BYTES - dma_head) / 8;
        if (!dma_started && !audio_dma_closing &&
            frames < AUDIO_DMA_BLOCK_FRAMES) {
            return;
        }
        if (frames > contig) {
            frames = contig;
        }
        if (frames > AUDIO_DMA_BLOCK_FRAMES) {
            frames = AUDIO_DMA_BLOCK_FRAMES;
        }
        board_audio_dma_arm(
            (const uint32_t *)(audio_ring + dma_head), frames * 2);
        dma_block_active = 1;
        dma_block_silence = 0;
        dma_block_frames = frames;
        dma_arm_set_due(frames);
        if (audio_first_arm == 0) {
            audio_first_arm = board_audio_now();
        }
        dma_started = 1;
    } else if (dma_started && !audio_dma_closing) {
        board_audio_dma_arm(audio_silence_block,
                            AUDIO_SILENCE_FRAMES * 2);
        dma_block_active = 1;
        dma_block_silence = 1;
        dma_block_frames = AUDIO_SILENCE_FRAMES;
        dma_arm_set_due(AUDIO_SILENCE_FRAMES);
    }
}

static void audio_feed_stop_worker(void)
{
    arch_audio_worker_stop();
    audio_feed_worker = 0;
}

void audio_on_fast_timer(void)
{
    int i;
    if (!audio_open_flag) {
        return;
    }
    if (audio_dma_active) {
        if (!audio_feed_worker) {
            audio_dma_step();
        }
        return;
    }
    for (i = 0; i < 32; i++) {
        uint16_t l, r;
        if (ring_peek_frame(&l, &r)) {
            if (!board_audio_try_push(l, r)) {
                break;
            }
            ring_drop_frame();
            audio_stream_live = 1;
        } else {
            if (audio_stream_live &&
                board_audio_try_push(0, 0)) {
                audio_underruns++;
            }
            break;
        }
    }
}

void audio_poll_step(void)
{
    if (audio_open_flag && !audio_feed_worker) {
        audio_dma_step();
    }
}

static int ring_pump_some(void)
{
    int done = 0;
    while (done < 32) {
        uint16_t l, r;
        uint32_t spin = 0;
        if (!ring_pop_frame(&l, &r)) {
            break;
        }
        while (!board_audio_try_push(l, r)) {
            if ((++spin & 0x3FF) == 0) {
                sched_poll();
            }
        }
        audio_stream_live = 1;
        done++;
    }
    return done;
}

static void ring_enqueue(const unsigned char *buf, uint64_t n)
{
    uint64_t i;
    for (i = 0; i < n; i++) {
        while (ring_used() >= AUDIO_RING_BYTES - 8) {
            if (ring_pump_some() == 0) {
                sched_poll();
            }
        }
        audio_ring[audio_ring_tail] = buf[i];
        audio_ring_tail = (audio_ring_tail + 1) & AUDIO_RING_MASK;
    }
}

static void ring_enqueue_dma(const unsigned char *buf, uint64_t n)
{
    uint64_t i;
    for (i = 0; i < n; i++) {
        while (((audio_tail_local - audio_ring_head) &
                AUDIO_RING_MASK) >= AUDIO_RING_BYTES - 8) {
            if (audio_feed_worker) {
                if (arch_audio_worker_faulted()) {
                    audio_feed_stop_worker();
                    audio_dma_step();
                } else {
                    sched_poll();
                    arch_audio_worker_sync();
                }
            } else {
                audio_dma_step();
                sched_poll();
            }
        }
        audio_ring[audio_tail_local] = buf[i];
        audio_tail_local = (audio_tail_local + 1) & AUDIO_RING_MASK;
    }
}

static void ring_enqueue_packed(const unsigned char *buf, uint64_t chunk)
{
    unsigned char pbuf[1024];
    uint64_t j;
    int mute = (audio_vol_shift == AUDIO_VOL_MUTE);
    if (audio_channels == 1) {
        for (j = 0; j < chunk; j += 2) {
            int16_t s = (int16_t)((uint16_t)buf[j] |
                                  ((uint16_t)buf[j + 1] << 8));
            s = mute ? 0 : (int16_t)(s >> audio_vol_shift);
            pbuf[j * 4] = (unsigned char)(s & 0xFF);
            pbuf[j * 4 + 1] = (unsigned char)((s >> 8) & 0xFF);
            pbuf[j * 4 + 2] = 0;
            pbuf[j * 4 + 3] = 0;
            pbuf[j * 4 + 4] = pbuf[j * 4];
            pbuf[j * 4 + 5] = pbuf[j * 4 + 1];
            pbuf[j * 4 + 6] = 0;
            pbuf[j * 4 + 7] = 0;
        }
        if (audio_dma_active) {
            ring_enqueue_dma(pbuf, chunk * 4);
        } else {
            ring_enqueue(pbuf, chunk * 4);
        }
    } else {
        for (j = 0; j < chunk; j += 2) {
            int16_t s = (int16_t)((uint16_t)buf[j] |
                                  ((uint16_t)buf[j + 1] << 8));
            s = mute ? 0 : (int16_t)(s >> audio_vol_shift);
            pbuf[j * 2] = (unsigned char)(s & 0xFF);
            pbuf[j * 2 + 1] = (unsigned char)((s >> 8) & 0xFF);
            pbuf[j * 2 + 2] = 0;
            pbuf[j * 2 + 3] = 0;
        }
        if (audio_dma_active) {
            ring_enqueue_dma(pbuf, chunk * 2);
        } else {
            ring_enqueue(pbuf, chunk * 2);
        }
    }
}

#else /* !BOARD_FEATURE_AUDIO */

uint64_t audio_timer_deadline(uint64_t next_deadline)
{
    return next_deadline;
}

void audio_on_fast_timer(void)
{
}

void audio_poll_step(void)
{
}

#endif /* BOARD_FEATURE_AUDIO */

static uint64_t audio_written_frames(void)
{
    if (audio_channels == 0) {
        return 0;
    }
    return audio_samples / audio_channels;
}

static uint64_t audio_played_frames(void)
{
    uint64_t written = audio_written_frames();
    uint64_t played;
    if (audio_host_flag) {
        played = host_audio_played();
    } else {
#if BOARD_FEATURE_AUDIO
        uint64_t queued = ring_used() / 8;
        played = (written > queued) ? written - queued : 0;
#else
        played = written;
#endif
    }
    return (played > written) ? written : played;
}

void audio_force_close_level(int level)
{
    if (!audio_open_flag || audio_owner_level != level) {
        return;
    }
#if BOARD_FEATURE_AUDIO
    if (audio_dma_active) {
        if (audio_feed_worker) {
            audio_feed_stop_worker();
        }
        board_audio_dma_stop();
        dma_block_active = 0;
        audio_dma_active = 0;
    }
    audio_ring_head = audio_ring_tail;
    audio_tail_local = audio_ring_tail;
    audio_stream_live = 0;
#endif
    audio_open_flag = 0;
    audio_owner_level = -1;
#if BOARD_FEATURE_AUDIO
    board_audio_close();
#endif
    if (audio_host_flag) {
        host_audio_flush();
        audio_host_flag = 0;
    }
    kputs("audio: close interrupted rate=");
    kput_dec(audio_rate);
    kputs(" channels=");
    kput_dec(audio_channels);
    kputs(" samples=");
    kput_dec(audio_samples);
    kputs(" fnv=");
    kput_hex16(audio_fnv);
    kputc('\n');
}

void audio_sys_open(struct arch_trap_frame *frame, int owner_level)
{
    uint64_t channels = arch_tf_arg(frame, 1);
    if (audio_open_flag || (channels != 1 && channels != 2)) {
        arch_tf_set_ret(frame, (uint64_t)-1);
        return;
    }
#if BOARD_FEATURE_AUDIO
    if (board_audio_open(arch_tf_arg(frame, 0), channels) != 0) {
        arch_tf_set_ret(frame, (uint64_t)-1);
        return;
    }
#endif
    audio_host_flag = 0;
#if !BOARD_FEATURE_AUDIO
    if (host_audio_present()) {
        if (host_audio_open(arch_tf_arg(frame, 0), channels) != 0) {
            arch_tf_set_ret(frame, (uint64_t)-1);
            return;
        }
        audio_host_flag = 1;
    }
#endif
    audio_open_flag = 1;
    audio_owner_level = owner_level;
    audio_rate = arch_tf_arg(frame, 0);
    audio_channels = channels;
    audio_fnv = FNV1A64_OFFSET;
    audio_samples = 0;
#if BOARD_FEATURE_AUDIO
    audio_ring_head = 0;
    audio_ring_tail = 0;
    audio_tail_local = 0;
    audio_underruns = 0;
    audio_late_count = 0;
    audio_late_us = 0;
    audio_late_max_us = 0;
    dma_block_due = 0;
    audio_out_frames = 0;
    audio_first_arm = 0;
    audio_step_last = 0;
    audio_step_gap_max_us = 0;
    audio_stream_live = 0;
    audio_dma_active = board_audio_dma_active();
    dma_head = 0;
    dma_block_active = 0;
    dma_block_silence = 0;
    dma_block_frames = 0;
    dma_started = 0;
    audio_dma_closing = 0;
    audio_feed_worker = 0;
    if (audio_dma_active) {
        audio_feed_worker = arch_audio_worker_start(audio_dma_step);
    }
    arch_timer_rearm(audio_timer_deadline(arch_timer_next_deadline()));
#endif
    arch_tf_set_ret(frame, 0);
}

int audio_sys_write(struct arch_trap_frame *frame)
{
    uint64_t nsamples = arch_tf_arg(frame, 1);
    uint64_t nbytes;
    unsigned char buf[256];
    uint64_t done = 0;
    int interrupted = 0;
    if (!audio_open_flag || nsamples > (uint64_t)-1 / 2) {
        arch_tf_set_ret(frame, (uint64_t)-1);
        return 0;
    }
    if (nsamples == 0) {
        arch_tf_set_ret(frame, 0);
        return 0;
    }
    nbytes = nsamples * 2;
    if (!uaccess_range_ok(arch_tf_arg(frame, 0), nbytes)) {
        arch_tf_set_ret(frame, (uint64_t)-1);
        return 0;
    }
    while (done < nbytes) {
        uint64_t chunk = nbytes - done;
        uint64_t i;
        if (chunk > sizeof(buf)) {
            chunk = sizeof(buf);
        }
        if (uaccess_copy_from_user_bulk(buf, arch_tf_arg(frame, 0) + done,
                                        chunk) != 0) {
            arch_tf_set_ret(frame, (uint64_t)-1);
            done = (uint64_t)-1;
            break;
        }
        if (audio_host_flag) {
            while (host_audio_free() < chunk) {
                if (signal_poll_input(frame)) {
                    return 1;
                }
                if (sig_take_pending_cur()) {
                    interrupted = 1;
                    break;
                }
                trap_poll_priority();
                sched_poll();
            }
            if (interrupted) {
                break;
            }
        }
        for (i = 0; i < chunk; i++) {
            audio_fnv ^= buf[i];
            audio_fnv *= FNV1A64_PRIME;
        }
        if (audio_host_flag) {
            int mute = (audio_vol_shift == AUDIO_VOL_MUTE);
            for (i = 0; i + 4 <= chunk; i += 4) {
                int16_t v0 = (int16_t)(
                    (uint16_t)buf[i] |
                    ((uint16_t)buf[i + 1] << 8));
                int16_t v1 = (int16_t)(
                    (uint16_t)buf[i + 2] |
                    ((uint16_t)buf[i + 3] << 8));
                v0 = mute ? 0 : (int16_t)(v0 >> audio_vol_shift);
                v1 = mute ? 0 : (int16_t)(v1 >> audio_vol_shift);
                host_audio_push_word(
                    (uint32_t)(uint16_t)v0 |
                    ((uint32_t)(uint16_t)v1 << 16));
            }
            for (; i < chunk; i += 2) {
                int16_t v = (int16_t)(
                    (uint16_t)buf[i] |
                    ((uint16_t)buf[i + 1] << 8));
                v = mute ? 0 : (int16_t)(v >> audio_vol_shift);
                host_audio_push((unsigned char)(v & 0xFF));
                host_audio_push((unsigned char)((v >> 8) & 0xFF));
            }
        }
#if BOARD_FEATURE_AUDIO
        ring_enqueue_packed(buf, chunk);
#endif
        done += chunk;
    }
#if BOARD_FEATURE_AUDIO
    if (audio_dma_active && done != (uint64_t)-1) {
        arch_audio_worker_sync();
        audio_ring_tail = audio_tail_local;
    }
#endif
    if (done != (uint64_t)-1) {
        audio_samples += done / 2;
        arch_tf_set_ret(frame, (interrupted && done == 0)
            ? (uint64_t)AUDIO_SIG_EINTR : done / 2);
    }
    return 0;
}

int audio_sys_close(struct arch_trap_frame *frame)
{
    if (!audio_open_flag) {
        arch_tf_set_ret(frame, (uint64_t)-1);
        return 0;
    }
#if BOARD_FEATURE_AUDIO
    if (audio_dma_active) {
        uint64_t t0;
        if (audio_feed_worker) {
            audio_feed_stop_worker();
        }
        t0 = arch_time_raw();
        audio_dma_closing = 1;
        for (;;) {
            if (dma_block_active && dma_block_silence) {
                board_audio_dma_stop();
                dma_block_active = 0;
            }
            if (!dma_block_active &&
                dma_head == audio_ring_tail) {
                break;
            }
            audio_dma_step();
            if (arch_time_raw() - t0 > arch_time_freq() * 2) {
                break;
            }
            sched_poll();
        }
        board_audio_dma_stop();
        dma_block_active = 0;
        audio_dma_active = 0;
        audio_ring_head = audio_ring_tail;
    } else {
        while (ring_used() >= 8u) {
            if (ring_pump_some() == 0) {
                sched_poll();
            }
        }
        audio_ring_head = audio_ring_tail;
    }
    kputs("audio: ring under=");
    kput_dec(audio_underruns);
    kputs(" late=");
    kput_dec(audio_late_count);
    kputs(" late_us=");
    kput_dec(audio_late_us);
    kputs(" late_max=");
    kput_dec(audio_late_max_us);
    kputs(" out=");
    kput_dec(audio_out_frames);
    kputs(" span_ms=");
    kput_dec(audio_first_arm == 0 ? 0 :
             (arch_time_raw() - audio_first_arm) * 1000 / arch_time_freq());
    kputs(" step_gap_max=");
    kput_dec(audio_step_gap_max_us);
    kputc('\n');
#endif
    if (audio_host_flag) {
        uint64_t written = audio_written_frames();
        uint64_t played = host_audio_played();
        int interrupted = 0;
        if (written > 0 && played < written &&
            !(played == 0 &&
              host_audio_free() < 64u * 1024u)) {
            uint64_t last_played = played;
            uint64_t last_move = arch_time_raw();
            uint64_t deadline = arch_time_raw()
                + ((written - played) /
                   (audio_rate ? audio_rate : 8000) + 10)
                  * arch_time_freq();
            while (played < written) {
                if (signal_poll_input(frame)) {
                    return 1;
                }
                if (sig_take_pending_cur()) {
                    interrupted = 1;
                    break;
                }
                trap_poll_priority();
                sched_poll();
                played = host_audio_played();
                if (played != last_played) {
                    last_played = played;
                    last_move = arch_time_raw();
                } else if (arch_time_raw() - last_move >
                           arch_time_freq() * 2) {
                    break;
                }
                if (arch_time_raw() > deadline) {
                    break;
                }
            }
        }
        audio_open_flag = 0;
        audio_owner_level = -1;
        if (interrupted) {
            host_audio_flush();
        } else {
            host_audio_close();
        }
        audio_host_flag = 0;
        kputs("audio: close rate=");
        kput_dec(audio_rate);
        kputs(" channels=");
        kput_dec(audio_channels);
        kputs(" samples=");
        kput_dec(audio_samples);
        kputs(" fnv=");
        kput_hex16(audio_fnv);
        kputc('\n');
        arch_tf_set_ret(frame, interrupted ? (uint64_t)AUDIO_SIG_EINTR : 0);
        return 0;
    }
    audio_open_flag = 0;
    audio_owner_level = -1;
#if BOARD_FEATURE_AUDIO
    board_audio_close();
#endif
    kputs("audio: close rate=");
    kput_dec(audio_rate);
    kputs(" channels=");
    kput_dec(audio_channels);
    kputs(" samples=");
    kput_dec(audio_samples);
    kputs(" fnv=");
    kput_hex16(audio_fnv);
    kputc('\n');
    arch_tf_set_ret(frame, 0);
    return 0;
}

void audio_sys_set_volume(struct arch_trap_frame *frame)
{
    int64_t v = (int64_t)arch_tf_arg(frame, 0);
    if (v >= 0) {
        if (v > AUDIO_VOL_MUTE) {
            v = AUDIO_VOL_MUTE;
        }
        audio_vol_shift = (int)v;
    }
    arch_tf_set_ret(frame, (uint64_t)audio_vol_shift);
}

void audio_sys_clock(struct arch_trap_frame *frame)
{
    if (!audio_open_flag) {
        arch_tf_set_ret(frame, (uint64_t)-1);
        return;
    }
    if (arch_tf_arg(frame, 0) == 0) {
        arch_tf_set_ret(frame, audio_played_frames());
    } else if (arch_tf_arg(frame, 0) == 1) {
        arch_tf_set_ret(frame, audio_written_frames() - audio_played_frames());
    } else if (arch_tf_arg(frame, 0) == 2) {
#if BOARD_FEATURE_AUDIO
        uint64_t rate = board_audio_actual_rate();
        arch_tf_set_ret(frame, rate ? rate : audio_rate);
#else
        arch_tf_set_ret(frame, audio_rate);
#endif
    } else {
        arch_tf_set_ret(frame, (uint64_t)-1);
    }
}

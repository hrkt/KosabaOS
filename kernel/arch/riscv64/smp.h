/* smp.h -- hart1 (2 つ目のハート) の起こしと状態
 * (doc/smp-design.md 段1)
 *
 * 段1 は「起こして、生きていることを確かめる」だけの
 * スパイク。hart1 は割り込みを受けず、自分のスタックと
 * このファイルのメールボックスだけに触る。スケジューラ
 * や FS、klog には触らない (複数書き手の前提が無い)。
 * 報告はメールボックスに置き、hart0 が読んで出す。
 *
 * 段1 案B (2026-12-04、doc/realtime-audio-design.md)
 * からは、audio の DMA 供給係も引き受ける。供給の管理
 * 状態は trap.c の static のままで、hart1 が触るのは
 * audio_hart1_feed_poll() (audio.h) の 1 口だけに閉じる
 */
#ifndef SMP_H
#define SMP_H

#include <stdint.h>

/* ハート別状態。tp が指す (段1 では hart1 だけが使う) */
struct hart_state {
    uint64_t hartid;
    uint64_t stack_top;
};

extern struct hart_state hart1_state;

/* メールボックス (hart1 が書き、hart0 が読む) */
extern volatile uint64_t smp_heartbeat;   /* hart1 が増やし続ける */
extern volatile uint64_t smp_hart1_alive; /* hart1_main に入ったら 1 */
extern volatile uint64_t smp_hart1_fault; /* 事故時の scause (0 = 無し) */

/* hart0 側: ボードの方法で hart1 を起こし、結果を
 * klog に 1 行残す */
void smp_start(void);

/* 自ハートの D キャッシュを流し読みで追い出す (K210 の
 * ハート間受け渡しの作法。virt では無害) */
void smp_evict_cache(void);

/* hart1 側の入口 (start.S の hart1_entry から呼ばれる)。
 * 生存印を立て、ハートビートを回し続ける。audio の供給
 * 係の担当中は、毎周の頭でキャッシュを追い出してから
 * audio_hart1_feed_poll() で装填の管理も回す */
void hart1_main(uint64_t hartid);

/* ボード層: hart1 を起こす。0 = 起きた (または起動を
 * 仕掛けた)、負 = 起こせなかった理由 (SBI のエラー等)。
 * virt: SBI HSM hart_start。K210: M シム側の解放ワード */
int board_start_hart1(void);

/* 段1 の切り分け用: hart1 の進み具合をキャッシュの
 * 効かない場所 (K210 は CLINT の mtimecmp1) に印として
 * 書く / 読む。virt では何もしない (印は常に 0) */
void board_hart1_mark(uint64_t mark);
uint64_t board_hart1_mark_read(void);

/* 副コアへのオーディオ DMA 供給係の委譲 (arch SMP 境界)。
 * 共通コード audio.c は hart1 の存在やキャッシュ追い出し作法を
 * 知らず、この 4 本だけを使う。副コアを持たない・未稼働の
 * アーキテクチャでは start が 0 を返して主コア駆動へフォールバックする */
typedef void (*arch_audio_step_fn)(void);
int  arch_audio_worker_start(arch_audio_step_fn step_fn);
void arch_audio_worker_stop(void);
int  arch_audio_worker_faulted(void);
void arch_audio_worker_sync(void);

#endif

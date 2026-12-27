/* rtc.c -- ARM PL031 RTC ドライバ (arm64-virt)
 *
 * QEMU aarch64 virt の PL031 RTC は 0x09010000 にあり、
 * オフセット +0x00 (RTCDR) を読むとホストの Unix epoch 秒が
 * 32 ビット値でそのまま返る。書き込み不可 (-1)。
 */

#include <stdint.h>
#include "time.h"

#define PL031_BASE 0x09010000ULL
#define RTCDR      (*(volatile uint32_t *)(PL031_BASE + 0x00ULL))

extern int boot_has_rtc;

int board_rtc_get(struct datetime *dt)
{
    uint64_t sec;
    if (!boot_has_rtc) {
        return -1;
    }
    sec = (uint64_t)RTCDR;
    time_from_epoch(sec, dt);
    return 0;
}

int board_rtc_set(const struct datetime *dt)
{
    (void)dt;
    return -1;
}

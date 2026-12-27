/* rtc.c (krane) -- RTC 未接続スタブ (実機 MT6358 PMIC RTC は後日対応) */

#include "time.h"

int board_rtc_get(struct datetime *dt)
{
    (void)dt;
    return -1;
}

int board_rtc_set(const struct datetime *dt)
{
    (void)dt;
    return -1;
}

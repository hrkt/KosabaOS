/* i2c.c (krane) -- I2C スタブ (実機 I2C-HID / PMIC は後日対応) */

#include <stdint.h>
#include "board.h"
#include "i2c.h"

int board_i2c_write(uint8_t addr, const uint8_t *buf, uint32_t len)
{
    (void)addr;
    (void)buf;
    (void)len;
    return 0;
}

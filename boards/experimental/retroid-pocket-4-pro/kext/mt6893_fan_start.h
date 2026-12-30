/* SPDX-License-Identifier: MIT
 *
 * How fast the fan starts, for boards/experimental/retroid-pocket-4-pro/boot/loader.c and mt6893_safety.cpp: quiet only if thermal_handover.py in
 * Linux passed a whole record with a calibration and temperatures that say that everything is cool, or else full. Plain C. */
#ifndef MT6893_FAN_START_H
#define MT6893_FAN_START_H

#include <stdint.h>
#include "mt6893_fan_regs.h"

#define FAN_QUIET 77u             /* 30 %, what Linux starts the fan with */
#define FAN_START_CHIP_TENTHS 500 /* every sensor of the chip below 50 C */
#define FAN_START_BOARD_TENTHS 420

/* The record's layout: mt6893_safety_proto.hpp, read_handover(). */
static inline uint32_t fan_start_duty(const uint8_t *r, uint64_t size) {
    static const uint8_t head[8] = {0x4D, 0x36, 0x54, 0x48, 1, 0, 56, 0};
    uint32_t crc = ~0u, i, bit;
    if (size != 56) return FAN_FULL;
    for (i = 0; i < 8; ++i)
        if (r[i] != head[i]) return FAN_FULL;
    if (r[8] == 0 || r[8] > 61 || r[9] != 17) return FAN_FULL;
    for (i = 0; i < 52; ++i) {
        crc ^= r[i];
        for (bit = 0; bit < 8; ++bit)
            crc = (crc >> 1) ^ ((crc & 1u) ? 0xEDB88320u : 0u);
    }
    crc = ~crc;
    for (i = 0; i < 4; ++i)
        if (r[52 + i] != (uint8_t)(crc >> (8 * i))) return FAN_FULL;
    for (i = 0; i < 18;
         ++i) { /* the board, then the chip: the CPU's eight, then others. Unknown is 0x7FFF, so too hot. */
        const int32_t tenths = (int16_t)(uint16_t)(r[10 + 2 * i] | r[11 + 2 * i] << 8);
        if (i > 8 && tenths == 0x7FFF) continue;
        if (tenths >= (i == 0 ? FAN_START_BOARD_TENTHS : FAN_START_CHIP_TENTHS)) return FAN_FULL;
    }
    return FAN_QUIET;
}

#endif

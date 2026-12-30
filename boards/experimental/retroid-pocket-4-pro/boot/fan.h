/* SPDX-License-Identifier: MIT
 *
 * The fan, for loader.c. Its host test is tests/mt6893_fan_test.c. */
#include "../kext/mt6893_fan_start.h"

static int hex_digit(uint8_t c) {
    return c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : -1;
}

static uint64_t thermal_record(uint64_t fdt, uint8_t record[0x70]) {
    const uint8_t *p = command_line(fdt, "macos.thermal=");
    uint64_t n = 0;
    for (; p && n < 0x70 && hex_digit(p[0]) >= 0 && hex_digit(p[1]) >= 0; ++n, p += 2)
        record[n] = (uint8_t)(hex_digit(p[0]) << 4 | hex_digit(p[1]));
    return n;
}

#ifndef FAN_MAX_DUTY
#define FAN_MAX_DUTY FAN_FULL
#endif
#ifdef FAN
/* Linux's shutdown has stopped the fan and cut its power. Full speed until the kext knows better, unless Linux says that all
 * is cool. The PWM runs before the fan has power, so that the fan never sees another speed. */
static void start_fan(uint64_t fdt) {
    uint8_t record[0x70];
    uint32_t duty = fan_start_duty(record, thermal_record(fdt, record));
    if (duty > FAN_MAX_DUTY) duty = FAN_MAX_DUTY;
    REG(FAN_TOPCKGEN_PA + FAN_MUX_CLEAR) = FAN_MUX_BITS;
    REG(FAN_TOPCKGEN_PA + FAN_MUX_UPDATE) = FAN_MUX_UPDATE_BIT;
    REG(FAN_INFRA_PA + FAN_GATE_RUN) = FAN_GATE_BITS;
    __asm__ volatile("dsb sy");
    if (REG(FAN_INFRA_PA + FAN_GATE_STATUS) & FAN_GATE_BITS) {
        puts_("[loader] the fan's clocks do not start\n");
        return;
    }
    puts_("[loader] fan from Linux: power ");
    hex(REG(FAN_GPIO_PA + FAN_POWER_OUT) & FAN_POWER_BIT);
    puts_(" channels ");
    hex(REG(FAN_PWM_PA + FAN_PWM_ENABLE));
    puts_(" control ");
    hex(REG(FAN_PWM_PA + FAN_PWM_CONTROL));
    puts_(" period ");
    hex(REG(FAN_PWM_PA + FAN_PWM_PERIOD));
    puts_(" duty ");
    hex(REG(FAN_PWM_PA + FAN_PWM_DUTY));
    REG(FAN_PWM_PA + FAN_PWM_CRYSTAL) = 0;
    REG(FAN_PWM_PA + FAN_PWM_CONTROL) = FAN_PWM_CONTROL_VALUE;
    REG(FAN_PWM_PA + FAN_PWM_PERIOD) = FAN_PERIOD_TICKS - 1;
    REG(FAN_PWM_PA + FAN_PWM_DUTY) = FAN_PERIOD_TICKS * duty / FAN_FULL - 1;
    REG(FAN_PWM_PA + FAN_PWM_ENABLE) |= FAN_PWM_CHANNEL;
    REG(FAN_GPIO_PA + FAN_PIN_MODE) =
        (REG(FAN_GPIO_PA + FAN_PIN_MODE) & ~FAN_PIN_MODE_MASK) | FAN_PIN_MODE_PWM;
    REG(FAN_GPIO_PA + FAN_POWER_OUT) |= FAN_POWER_BIT;
    REG(FAN_GPIO_PA + FAN_POWER_DIR) |= FAN_POWER_BIT;
    REG(FAN_GPIO_PA + FAN_POWER_MODE) &= ~FAN_POWER_MODE_MASK;
    __asm__ volatile("dsb sy");
    puts_(duty == FAN_FULL    ? "; now full, duty "
          : duty == FAN_QUIET ? "; now quiet, duty "
                              : "; now limited, duty ");
    hex(REG(FAN_PWM_PA + FAN_PWM_DUTY));
    put('\n');
}
#endif

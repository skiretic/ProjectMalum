/* SPDX-License-Identifier: MIT
 *
 * The fan of the Retroid Pocket 4 Pro: channel 1 of the MT6893's PWM block, power through a pin. No tachometer. Plain C,
 * for boards/experimental/retroid-pocket-4-pro/boot/loader.c too: Linux's shutdown stops the fan and cuts its power, and kexec runs that shutdown.
 *
 * Hardware facts from Linux (GPL-2.0): drivers/pwm/pwm-mediatek.c (MT8183 layout),
 * drivers/clk/mediatek/clk-mt6893-{infra_ao,topckgen}.c, drivers/pinctrl/mediatek/pinctrl-mt6893.c. No code taken. */
#ifndef MT6893_FAN_REGS_H
#define MT6893_FAN_REGS_H

#define FAN_TOPCKGEN_PA 0x10000000
#define FAN_INFRA_PA 0x10001000
#define FAN_GPIO_PA 0x10005000
#define FAN_PWM_PA 0x11006000

/* topckgen: the block's clock source, of which input 0 is the 26 MHz crystal. It needs no PLL. */
#define FAN_MUX_SET 0x0f4
#define FAN_MUX_CLEAR 0x0f8
#define FAN_MUX_BITS 0x81000000u /* gate and input */
#define FAN_MUX_UPDATE 0x008
#define FAN_MUX_UPDATE_BIT (1u << 28)

/* infracfg_ao: writing a 1 starts a clock, a 1 in the status means stopped. Bus, channel 1, block. */
#define FAN_GATE_RUN 0x084
#define FAN_GATE_STATUS 0x090
#define FAN_GATE_BITS ((1u << 15) | (1u << 17) | (1u << 21))

/* GPIO18 high = the fan has power. GPIO148 function 1 = PWM channel 1. */
#define FAN_POWER_DIR 0x000
#define FAN_POWER_OUT 0x100
#define FAN_POWER_BIT (1u << 18)
#define FAN_POWER_MODE 0x320
#define FAN_POWER_MODE_MASK (15u << 8)
#define FAN_PIN_MODE 0x420
#define FAN_PIN_MODE_MASK (15u << 16)
#define FAN_PIN_MODE_PWM (1u << 16)

#define FAN_PWM_ENABLE 0x000
#define FAN_PWM_CHANNEL (1u << 1)
#define FAN_PWM_CRYSTAL 0x210            /* 0: the clock from topckgen */
#define FAN_PWM_CONTROL 0x050            /* 0x10 + channel * 0x40, then the registers of the channel */
#define FAN_PWM_CONTROL_VALUE (1u << 15) /* the "old" mode, no divider */
#define FAN_PWM_PERIOD 0x07c
#define FAN_PWM_DUTY 0x080
#define FAN_PERIOD_TICKS 1040u /* 25 kHz; both registers hold the ticks less one */
#define FAN_FULL 255u

#endif

/* SPDX-License-Identifier: MIT
 *
 * What the first stage (stage1.c) gets from the kernel extension's drivers without a kernel (bare.cpp). */
#ifndef MT6893_BARE_H
#define MT6893_BARE_H
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif
void put(char c); /* stage1.c: the log */
uint64_t now_us(void);
int attempt(void (*run)(void *),
            void *context); /* stage1.S: 1 if a data abort ended it. No destructor runs then */

/* The card: its number of sectors, or 0. Then reads, and writes to the state of the partition that starts at `first` only. */
uint64_t card_start(void);
int card_read(void *context, uint64_t sector, uint32_t count, void *to);
int card_write_state(uint64_t first, uint32_t at, const void *sector);
void card_stop(void);
int vol_down(void);
void record(void);         /* recording build: registers as the bootloader left them, to the log */
uint64_t clock_chip(void); /* Unix time, or 0 */
#ifdef __cplusplus
}
#endif
#endif

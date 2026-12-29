/* Between loader.c and cores.c. */
#include <stdint.h>

struct cores_config {                               /* from pack.py */
    uint64_t count;                                 /* cores that the device tree describes, 1: only the first */
    uint64_t mask, mhz;                             /* defaults of macos.cpus= and macos.mhz=, 16 bits per cluster */
    uint64_t smc, shift, gicr, sram;                /* cores.h CH_* */
    uint64_t count_at, reg[8];                      /* the digit after "cpus=", and the "reg" of each cpu node */
};
#define HIDDEN __attribute__((visibility("hidden")))
extern void put(char c) HIDDEN;
extern void puts_(const char *s) HIDDEN;
extern void hex(uint64_t v) HIDDEN;
extern void stop(const char *why) __attribute__((noreturn)) HIDDEN;
extern void clean_invalidate(uint64_t at, uint64_t size) HIDDEN;
extern const uint8_t *command_line(uint64_t fdt, const char *key) HIDDEN;
extern void set_up_cores(uint64_t fdt, const struct cores_config *c, uint64_t freq) HIDDEN;

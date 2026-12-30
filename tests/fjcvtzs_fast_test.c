/* fjcvtzs_fast.h against the FJCVTZS of the processor that runs this, an Arm Mac: result, Z and the exception flags, in every
 * rounding mode and with FZ. The values that the macro leaves to the C function must be the ones it says. */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define ULL(v) ((unsigned long long)(v))

uint64_t usual(uint64_t bits, uint64_t out[3]); /* fjcvtzs_fast_test.S: 1 if the macro did it; Xd, Z, x5 */

static uint64_t cases, done, wrong;

static void one(uint64_t bits, uint64_t fpcr) {
    double d;
    uint64_t want, flags, fpsr, out[3] = {0, 0, 0};
    memcpy(&d, &bits, 8);
    __asm__ volatile("msr fpcr, %4\n isb\n msr fpsr, xzr\n mov %0, #-1\n fjcvtzs %w0, %d3\n mrs %1, nzcv\n mrs %2, fpsr\n msr fpcr, xzr"
                     : "=&r"(want), "=&r"(flags), "=&r"(fpsr) : "w"(d), "r"(fpcr) : "cc");
    const uint64_t did = usual(bits, out);
    const uint64_t exponent = bits >> 52 & 0x7ff;
    const uint64_t should = bits == 0 || (exponent >= 1023 && exponent <= 1053);
    ++cases, done += did;
    const uint64_t ixc = out[1] ? 0 : 0x10;
    if (did != should || out[2] != bits ||
        (did && (out[0] != want || flags != out[1] << 30 || (fpsr & 0x9f) != ixc))) {
        if (++wrong < 10)
            printf("%016llx fpcr %llx: did %llu, x %llx for %llx, z %llu for %llx, fpsr %llx\n", ULL(bits), ULL(fpcr), ULL(did), ULL(out[0]),
                   ULL(want), ULL(out[1]), ULL(flags), ULL(fpsr));
    }
}

static uint64_t rnd(void) {
    static uint64_t s = 0x9e3779b97f4a7c15u;
    s ^= s << 13, s ^= s >> 7, s ^= s << 17;
    return s;
}

int main(void) {
    for (uint64_t mode = 0; mode < 8; ++mode) {
        const uint64_t fpcr = mode << 22;
        /* Every exponent and sign, with each single bit of the mantissa, all below it, and all above it. */
        for (uint64_t top = 0; top < 4096; ++top)
            for (unsigned k = 0; k <= 52; ++k) {
                const uint64_t low = (1ull << k) - 1, all = (1ull << 52) - 1;
                one(top << 52 | (1ull << k & all), fpcr), one(top << 52 | low, fpcr), one(top << 52 | (all & ~low), fpcr);
            }
        /* Every integer near a power of two, and with the nearest fractions on both sides. */
        for (unsigned k = 0; k < 33; ++k)
            for (int64_t near = -300; near <= 300; ++near) {
                const double v = (double)((int64_t)(1ull << k) + near);
                uint64_t bits;
                memcpy(&bits, &v, 8);
                for (int64_t step = -2; step <= 2; ++step)
                    one(bits + (uint64_t)step, fpcr), one((bits + (uint64_t)step) ^ 1ull << 63, fpcr);
            }
        for (unsigned k = 0; k < 20000000; ++k) { /* the usual exponents, whole numbers half of the time */
            const uint64_t r = rnd(), e = rnd() % 33;
            uint64_t bits = (r & 1ull << 63) | (1022 + e) << 52 | (r & ((1ull << 52) - 1));
            if (rnd() & 1 && e >= 1) bits &= ~((1ull << (53 - e)) - 1);
            one(bits, fpcr);
        }
    }
    printf("fjcvtzs: %llu cases, %llu done by the macro, %llu wrong\n", ULL(cases), ULL(done), ULL(wrong));
    return wrong != 0;
}

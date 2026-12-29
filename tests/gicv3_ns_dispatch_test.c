/* Host unit tests for the interrupt dispatch on a GICv3 in Non-Secure state.
 *
 * Uses runtime checks (never NDEBUG-stripped assert()) so both Debug and Release (-O2 -DNDEBUG)
 * builds execute every verification.
 */
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "../core/kernel/gicv3_ns_dispatch.h"

#define CHECK(cond, msg)                                                                                     \
    do {                                                                                                     \
        if (!(cond)) {                                                                                       \
            fprintf(stderr, "FAIL [%s:%d]: %s\n", __FILE__, __LINE__, (msg));                                \
            return 1;                                                                                        \
        }                                                                                                    \
    } while (0)

typedef struct {
    uint32_t hppir1;
    uint32_t iar1;
    int read_iar_calls;
    int eoir_calls;
    uint32_t last_eoir;
    int vtimer_calls;
    uint32_t last_vtimer_iar;
    int repend_calls;
    uint32_t last_repend;
    int repend_after_eoir;
    int crumb_calls;
    uint64_t last_crumb_id;
    uint64_t last_crumb_a0;
} mock_gic_t;

static uint32_t mock_read_hppir1(void *ctx) {
    return ((mock_gic_t *)ctx)->hppir1;
}

static uint32_t mock_read_iar1(void *ctx) {
    mock_gic_t *m = (mock_gic_t *)ctx;
    m->read_iar_calls++;
    return m->iar1;
}

static void mock_write_eoir1(void *ctx, uint32_t iar) {
    mock_gic_t *m = (mock_gic_t *)ctx;
    m->eoir_calls++;
    m->last_eoir = iar;
}

static void mock_handle_vtimer(void *ctx, uint32_t iar) {
    mock_gic_t *m = (mock_gic_t *)ctx;
    m->vtimer_calls++;
    m->last_vtimer_iar = iar;
}

static void mock_repend(void *ctx, uint32_t intid) {
    mock_gic_t *m = (mock_gic_t *)ctx;
    m->repend_calls++;
    m->last_repend = intid;
    m->repend_after_eoir = (m->eoir_calls > 0) ? 1 : 0;
}

static void mock_crumb(void *ctx, uint64_t id, uint64_t a0, uint64_t a1) {
    mock_gic_t *m = (mock_gic_t *)ctx;
    (void)a1;
    m->crumb_calls++;
    m->last_crumb_id = id;
    m->last_crumb_a0 = a0;
}

static const gicv3_ns_ops_t kMockOps = {
    mock_read_hppir1, mock_read_iar1, mock_write_eoir1, mock_handle_vtimer, mock_repend, mock_crumb,
};

static int test_gicv3_ns_dispatch(void) {
    CHECK(gicv3_is_ns_gicd(0x00000037u) == 1, "DS==0 is Non-Secure");
    CHECK(gicv3_is_ns_gicd(0x00000077u) == 0, "DS==1 is single security state (QEMU)");

    const uint64_t ic = 0xfffffe0012345678ULL;
    mock_gic_t m;

    /* Case A: ic != 0 && hppir != 27 -> pass straight to AppleARMGICv3 without reading IAR1 */
    memset(&m, 0, sizeof(m));
    m.hppir1 = 333u;
    m.iar1 = 333u;
    CHECK(gicv3_ns_sleh_irq_dispatch(ic, &kMockOps, &m) == ic, "Case A returns ic");
    CHECK(m.read_iar_calls == 0 && m.eoir_calls == 0 && m.vtimer_calls == 0, "Case A touches no IAR/EOIR");

    /* Case B1: vtimer PPI 27 with ic == 0 and ic != 0 */
    for (int with_ic = 0; with_ic < 2; ++with_ic) {
        memset(&m, 0, sizeof(m));
        m.hppir1 = 27u;
        m.iar1 = 27u;
        CHECK(gicv3_ns_sleh_irq_dispatch(with_ic ? ic : 0ULL, &kMockOps, &m) == 0ULL, "Case B1 returns 0");
        CHECK(m.read_iar_calls == 1 && m.vtimer_calls == 1 && m.eoir_calls == 1 && m.last_eoir == 27u,
              "Case B1 handles and EOIs PPI 27");
        CHECK(m.repend_calls == 0 && m.crumb_calls == 0, "Case B1 no repend/crumb");
    }

    /* Case B2: spurious INTIDs 1020..1023 must NEVER be EOI'd */
    for (uint32_t sp = 1020u; sp <= 1023u; ++sp) {
        memset(&m, 0, sizeof(m));
        m.hppir1 = 27u;
        m.iar1 = sp;
        CHECK(gicv3_ns_sleh_irq_dispatch(ic, &kMockOps, &m) == 0ULL, "Case B2 returns 0");
        CHECK(m.read_iar_calls == 1 && m.eoir_calls == 0 && m.vtimer_calls == 0 && m.repend_calls == 0,
              "Case B2 never EOIs spurious INTID");
    }

    /* Case B3: Race (hppir == 27, ic != 0, IAR1 returns SGI/PPI/SPI) -> EOI then repend, return ic */
    const uint32_t race_ids[3] = {1u, 30u, 333u};
    for (int i = 0; i < 3; ++i) {
        memset(&m, 0, sizeof(m));
        m.hppir1 = 27u;
        m.iar1 = race_ids[i];
        CHECK(gicv3_ns_sleh_irq_dispatch(ic, &kMockOps, &m) == ic, "Case B3 returns ic");
        CHECK(m.eoir_calls == 1 && m.last_eoir == race_ids[i], "Case B3 EOIs raced INTID");
        CHECK(m.repend_calls == 1 && m.last_repend == race_ids[i] && m.repend_after_eoir == 1,
              "Case B3 repends after EOI");
        CHECK(m.crumb_calls == 1 && m.last_crumb_id == GICV3_CRUMB_RACE_REPEND, "Case B3 logs race crumb");
        CHECK(m.vtimer_calls == 0, "Case B3 does not run vtimer");
    }

    /* Case C: Early boot (ic == 0) non-timer INTID -> log crumb 0x6200, EOI, return 0 */
    memset(&m, 0, sizeof(m));
    m.hppir1 = 333u;
    m.iar1 = 333u;
    CHECK(gicv3_ns_sleh_irq_dispatch(0ULL, &kMockOps, &m) == 0ULL, "Case C returns 0");
    CHECK(m.eoir_calls == 1 && m.last_eoir == 333u && m.repend_calls == 0, "Case C EOIs without repend");
    CHECK(m.crumb_calls == 1 && m.last_crumb_id == GICV3_CRUMB_EARLY_OTHER, "Case C logs early crumb");

    return 0;
}

int main(void) {
    if (test_gicv3_ns_dispatch() != 0) return 1;
    return 0;
}

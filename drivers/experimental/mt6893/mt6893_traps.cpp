// SPDX-License-Identifier: MIT
/* What the kernel does with instructions that the Cortex-A55 and Cortex-A78 do not have (trap_census.hpp). Both are ARMv8.2
 * cores without FEAT_FlagM, JSCVT, FRINTTS, LRCPC2, SHA3 and PAC, so both need the same.
 *
 *   malum_flagm_patch=0   no fast paths: every such instruction takes the long way through the kernel
 *   malum_trapstat=N      count them, and log it every N seconds. The counting itself switches the fastest path off.
 *
 * The results are also in the I/O Registry's root: ioreg -d1 -w0 -l | grep Trap */

#include "mt6893_traps.hpp"

#include "status_bcm2712.hpp"
#include "trap_census.hpp"
#include "vma2_kpi.hpp"

/* This board has no status service. */
bool malum::status::set_object(const char *key, OSObject *value) noexcept {
    IORegistryEntry *const root = kpi_IORegistryEntry_getRegistryRoot();
    return root && kpi_IORegistryEntry_setPropObj(root, key, value);
}

namespace malum::mt6893_traps {

void start() noexcept {
    /* el1_only.py --trace keeps its records where the shim's table is. */
    if (malum_trap_census_abi.magic != trap_census::kAbiMagic) return;
    /* libcorecrypto's pages may be rewritten without fips_mode: build_mt6893_image.py replaces cc_fips_test, whose self-test
     * that would break. Rosetta's threads share one core, and 6 is a Cortex-A78. */
    (void)trap_census::configure_shim({.pacrw = 2u, .rosetta_cpu = 6u});
    (void)trap_census::publish_policy();
    (void)trap_census::start();
}

} // namespace malum::mt6893_traps

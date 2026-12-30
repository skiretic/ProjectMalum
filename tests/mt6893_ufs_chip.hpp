// SPDX-License-Identifier: MIT
#pragma once
/* What surrounds the MT6893's UFS host: clocks, resets, the M-PHY, the reference clock and the firmware's part, for the
 * test of the cold start. Like ufs_model.hpp it has its own numbers and does not use the driver's headers. It is stricter
 * than the chip may be: a register behind a stopped clock, a closed reset or without its memory's supply is a failure,
 * and the controller may be enabled only once everything before it was done.
 *
 * Hardware facts: sources in drivers/experimental/mt6893/mt6893_ufs_power.hpp and mt6893_ufs_host.hpp. */
#include "ufs_model.hpp"

namespace ufsmodel {

struct Chip {
    Model &m;
    uint32_t mux = 0x04050607u, gates = 0u, ref = 3u, control = 0x80u, in_reset = 0u;
    uint32_t phy_8c = 0u, phy_9c = 0u, phy_ac = 0u, phy_44 = 0u;
    bool pin = true, hibernating = false;
    bool refuses_reset_low = false, refuses_reset_high = false;
    bool forgets_ref = false; /* the reset also stops the reference clock */
    uint32_t were_reset = 0u;
    bool gates_stuck = false, no_ref = false;
    uint64_t pin_since = 0u, reset_since = 0u;
    bool device_was_reset = false, host_was_reset = false;
    uint32_t changes = 0u, calls = 0u, ref_off_calls = 0u; /* anything that a read-only driver must not do */

    explicit Chip(Model &model) : m(model) { /* the link as Linux runs it */
        m.attributes = true;
        m.default_attributes();
        for (uint32_t id : {0x1568, 0x1583})
            m.attr[id] = 4;
        for (uint32_t id : {0x1560, 0x1580, 0x156A})
            m.attr[id] = 2;
        m.attr[0x1571] = 0x11;
    }

    /* As an orderly Linux shutdown leaves it. */
    void after_shutdown() {
        m.hce = 0;
        m.link = m.initialised = false;
        m.run = m.task_run = 0;
        m.lose_cache();
        ref = 0;
        control = 0;
        pin = false;
        mux |= 1u << 23;
        gates = 1u << 28 | 1u << 13 | 1u << 11 | 1u << 3;
        phy_8c = 1u << 8 | 1u << 9 | 1u << 10;
        phy_44 = 1u << 17 | 1u << 19 | 1u << 20;
        phy_ac = 1u << 0;
        phy_9c = 1u << 18;
    }
    bool phy_awake() const {
        return !(phy_8c & (1u << 8 | 1u << 10)) && !(phy_44 & (1u << 17 | 1u << 19)) && !(phy_ac & 1u) &&
               !(phy_9c & 1u << 18);
    }
    bool ufs_answers(const char *what) {
        const bool ok = !(mux >> 23 & 1u) && !(gates & (1u << 28 | 1u << 11)) && !in_reset;
        if (!ok) m.complain(std::string("the bus would hang: ") + what);
        return ok;
    }
    uint32_t *phy(uint32_t off) {
        if ((gates & (1u << 13 | 1u << 11)) || in_reset) m.complain("M-PHY without its clock or in reset");
        switch (off) {
        case 0x008C:
            return &phy_8c;
        case 0xA09C:
            return &phy_9c;
        case 0xA0AC:
            return &phy_ac;
        case 0xB044:
            return &phy_44;
        }
        m.complain("M-PHY register");
        return &phy_8c;
    }

    uint32_t read(uint64_t pa) {
        if (pa == 0x100000D0ULL) return mux;
        if (pa == 0x100010ACULL) return gates;
        if (pa >= 0x0C000000ULL && pa < 0x0C010000ULL) return 1; /* the interrupt's route */
        if (pa >= 0x11FA0000ULL && pa < 0x11FAC000ULL) return *phy(static_cast<uint32_t>(pa - 0x11FA0000ULL));
        if (pa < 0x11270000ULL || pa >= 0x11272300ULL) {
            m.complain("read outside the UFS block");
            return 0;
        }
        if (!ufs_answers("read")) return 0;
        const auto off = static_cast<uint32_t>(pa - 0x11270000ULL);
        if (off == 0x140) return control;
        if (off == 0x144) return ref;
        if (off == 0x22C8) return (m.link ? hibernating ? 3u : 2u : 1u) << 28 | 1u;
        return m.rd(off);
    }

    void write(uint64_t pa, uint32_t v) {
        if (pa >= 0x0C000000ULL && pa < 0x0C010000ULL) return;
        if (pa == 0x100000D8ULL) {
            ++changes;
            if (v != 1u << 23) m.complain("clock source changed");
            if (!gates_stuck) mux &= ~v;
            return;
        }
        if (pa == 0x100010A8ULL) {
            ++changes;
            if (v & ~(1u << 28 | 1u << 13 | 1u << 11)) m.complain("another device's gate");
            gates &= ~v;
            return;
        }
        for (uint32_t i = 0; i < 4; ++i) {
            constexpr uint64_t at[] = {0x10001130ULL, 0x10001140ULL, 0x10001140ULL, 0x10001150ULL};
            constexpr uint32_t bit[] = {1u << 15, 1u << 7, 1u << 9, 1u << 21};
            if (v != bit[i] || (pa != at[i] && pa != at[i] + 4)) continue;
            ++changes;
            if (pa == at[i]) {
                if (m.hce) m.complain("host reset while it is enabled");
                in_reset |= 1u << i;
                were_reset |= 1u << i;
                reset_since = m.now;
                return;
            }
            if (m.now - reset_since < 100) m.complain("the reset is too short");
            in_reset &= ~(1u << i);
            if (!in_reset) {
                control = 0;
                host_was_reset = were_reset == 0xFu;
                were_reset = 0u;
                if (forgets_ref) ref = 0u;
                phy_8c = 1u << 10; /* the reset forgets the settings, and nobody restores them */
            }
            return;
        }
        if (pa >= 0x11FA0000ULL && pa < 0x11FAC000ULL) {
            ++changes;
            uint32_t *r = phy(static_cast<uint32_t>(pa - 0x11FA0000ULL));
            if (r == &phy_8c && (*r & ~v & 1u << 10) && !(v & 1u << 11)) m.complain("PLL power falls");
            if (r == &phy_8c && (*r & ~v & 1u << 8) && (v & 1u << 9)) m.complain("PLL stays isolated");
            if (r == &phy_44 && (*r & ~v & 1u << 17) && !(v & 1u << 18)) m.complain("CDR power falls");
            if (r == &phy_44 && (*r & ~v & 1u << 19) && (v & 1u << 20)) m.complain("CDR stays isolated");
            if (r == &phy_ac && (*r & ~v & 1u) && !(v & 2u)) m.complain("squelch off");
            *r = v;
            return;
        }
        if (pa < 0x11270000ULL || pa >= 0x11272300ULL) return m.complain("write outside the UFS block");
        if (!ufs_answers("write")) return;
        const auto off = static_cast<uint32_t>(pa - 0x11270000ULL);
        if (off == 0x22C0) return;
        if (off == 0x140) {
            ++changes;
            if ((v ^ control) & ~0x80u) m.complain("another bit of the vendor's control register");
            control = v;
            return;
        }
        if (off == 0x144) {
            ++changes;
            ref = v & 1u ? no_ref ? 1u : 3u : 0u;
            return;
        }
        if (off == 0x34 && (v & 1u) && !m.hce) {
            ++changes;
            if (!device_was_reset || !pin || m.now - pin_since < 10000) m.complain("device not reset");
            if (!host_was_reset) m.complain("host not reset");
            if (!phy_awake()) m.complain("M-PHY not ready");
            if (ref != 3u || !(control & 0x80u)) m.complain("no reference clock or no early gating");
            device_was_reset = host_was_reset = hibernating = false;
        }
        m.wr(off, v);
    }

    static constexpr uint64_t kRefused = ~1ULL; /* -2 */
    uint64_t firmware(uint64_t service, uint64_t op, uint64_t a, uint64_t b) {
        ++changes;
        ++calls;
        if (service != 0xC2000276ULL) m.complain("firmware service");
        /* As this machine's firmware: it does not know the SRAM and M-PHY operations. */
        if ((op == 0x20 && a == 1 && b == 0) || (op == 0x100 && a == 1 && b == 0)) return kRefused;
        if (op == 0x02 && b == 0 && (a == 0 ? refuses_reset_low : a == 1 && refuses_reset_high))
            return kRefused;
        if (op == 0x02 && a <= 1 && b == 0) {
            if (a == 0) {
                if (m.hce) m.complain("device reset under a running controller");
                m.lose_cache();
                m.initialised = m.init_flag = m.link = false;
                m.ua_pending = true;
            } else if (!pin) {
                device_was_reset = true;
                pin_since = m.now;
            }
            pin = a != 0;
        } else if (op == 0x08 && a <= 1 && b <= 1) {
            if (a == 0) ++ref_off_calls;
        } else {
            m.complain("firmware call");
        }
        return 0;
    }
};

} // namespace ufsmodel

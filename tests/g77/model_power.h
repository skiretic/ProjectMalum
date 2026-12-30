// SPDX-License-Identifier: MIT
// The reset and the power of the Mali-G77 for the models here: when the GPU says that a reset is over, and that its L2, cores and tiler are ready.
// Every sign takes time, or never comes, and what may not be done before it is an error. For delay_us() to move the time on: at_once()
// for a model without a clock of its own. Include it after CHECK is defined.
#pragma once
#include <stdint.h>

namespace g77 {
struct PowerModel {
    enum Part { Cores, Tiler, L2, Parts };
    const uint64_t &us;
    // Not kinder than the hardware may be. The numbers are invented; all of it took less than 70 us on the device.
    uint32_t soft_us = 23, hard_us = 41, on_us[Parts] = {9, 5, 11}, off_us = 3;
    uint32_t stale_us = 0;       // so long after the reset's sign the parts still look as before it
    uint32_t never[Parts] = {};  // these never come, from the next reset on
    int lose = -1;               // this part goes off again after it has looked ready once
    bool fails = false, soft_fails = false; // no reset reacts; only the hard one does
    bool opens_masks = false;    // a reset leaves the interrupt masks open
    unsigned soft = 0, hard = 0; // how often each was asked for

    explicit PowerModel(const uint64_t &now) : us(now) {}
    void at_once() { soft_us = hard_us = off_us = on_us[Cores] = on_us[Tiler] = on_us[L2] = 0; }

    bool resetting() const { return busy_ && us < over_; }
    uint32_t event() { // bit 8 of the GPU's events
        if (busy_ && us >= over_) busy_ = false, sign_ = true;
        return sign_ ? 1u << 8 : 0;
    }
    void clear(uint32_t v) {
        (void)event();
        if (v >> 8 & 1) sign_ = false;
    }
    // Before each access. During a reset only its sign may be looked at and cleared.
    void access(uint32_t reg) { CHECK(!resetting() || reg == 0x020 || reg == 0x024 || reg == 0x030, "register %x during a reset", reg); }
    // False: the GPU does not react and goes on. True: everything it did is over, and its registers are lost.
    bool command(uint32_t v, uint32_t gpu_mask, uint32_t job_mask, uint32_t mmu_mask) {
        CHECK(v == 1 || v == 2, "command %x", v);
        CHECK(!event(), "the sign of the reset before was not cleared");
        CHECK(!gpu_mask && !job_mask && !mmu_mask, "a reset with interrupts on");
        CHECK(v == 1 || soft > soft_answered_, "a hard reset without a soft one");
        v == 1 ? soft++ : hard++;
        if (fails || (soft_fails && v == 1)) return false;
        soft_answered_ = soft;
        busy_ = true, over_ = us + (v == 1 ? soft_us : hard_us);
        for (int p = 0; p < Parts; p++) old_[p] = ready((Part)p), now_[p] = next_[p] = 0, gone_[p] = never[p];
        old_until_ = over_ + stale_us;
        fresh_ = true, lost_ = false;
        return true;
    }
    uint32_t ready(Part p) {
        uint32_t v = us >= at_[p] ? next_[p] : now_[p];
        if (p == lose && v) {
            if (lost_) return 0;
            lost_ = true;
        }
        return (v & ~gone_[p]) | (us < old_until_ ? old_[p] : 0);
    }
    // Registers 0x180, 0x190, 0x1a0. settings: what the GPU needs to know before this part comes on
    void on(Part p, uint32_t v, bool settings) {
        CHECK(!event(), "power before the reset's sign was taken");
        CHECK(settings || !fresh_, "part %d on before its settings", p);
        if (p != L2) CHECK(now(L2), "part %d on without the L2", p);
        // after a reset only this order has ever run on the device
        if (p == Tiler && fresh_) CHECK(now(Cores), "the tiler on before the cores");
        if (p == Tiler) fresh_ = false;
        now_[p] = now(p), next_[p] = now_[p] | v, at_[p] = us + on_us[p];
    }
    void off(Part p) { now_[p] = now(p), next_[p] = 0, at_[p] = us + off_us; }

  private:
    uint32_t now(Part p) const { return (us >= at_[p] ? next_[p] : now_[p]) & ~gone_[p]; }
    uint32_t now_[Parts] = {}, next_[Parts] = {}, old_[Parts] = {}, gone_[Parts] = {};
    uint64_t at_[Parts] = {}, over_ = 0, old_until_ = 0;
    unsigned soft_answered_ = 0;
    bool busy_ = false, sign_ = false, fresh_ = false, lost_ = false;
};
} // namespace g77

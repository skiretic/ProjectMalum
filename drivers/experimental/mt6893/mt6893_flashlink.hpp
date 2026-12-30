// SPDX-License-Identifier: MIT
//
// Hardware facts from FreeBSD's sys/dev/ufshci (BSD-2-Clause), Trusted Firmware-A's drivers/ufs and plat/mediatek
// (BSD-3-Clause), the device's own device tree, and logs of the device. Known only from Linux (GPL-2.0): the reset block,
// all of the PHY's registers, the registers 0x140 and 0x144, the attributes 0x155E, 0xD0A6 and 0xD0A8, the meaning of
// version 5, and a few times: drivers/phy/mediatek/phy-mtk-ufs.c, drivers/ufs/host/ufs-mediatek.c,
// drivers/ufs/core/ufshcd.c. Written from a fact sheet alone, without the old code or the Linux drivers at hand. No code
// taken.
//
// MT6893 UFS: brings the internal storage from a stopped (or unknown)
// controller to a fast link.
//
// The storage holds the machine's firmware and calibration data. So this code:
//   - sends the device nothing but the finished operations of its Machine
//     (empty request, start flag, link start). None stores or erases;
//   - sets attributes of this end only, and only until the next reset;
//   - resets the device only at the start of an attempt, with the controller
//     seen to be off, and at most four times per call;
//   - never waits or retries without a limit.
//
// Freestanding, no allocation, no global state. One caller at a time, who may
// sleep. The caller has switched on the clocks of the controller and the PHY.

#pragma once

#include <stddef.h>
#include <stdint.h>

namespace malum::mt6893_flashlink {

// The three register blocks. Offsets are relative to these addresses.
enum class Area : uint8_t {
    controller, // 0x11270000
    resets,     // 0x10001000, shared with other blocks
    phy,        // 0x11FA0000
};

inline constexpr unsigned kHighestGear = 4;
inline constexpr unsigned kMostAttempts = 4;

struct Result {
    bool up = false;
    // The controller refused to stop. It may still use the memory it was told
    // about, so the caller must never give that memory back.
    bool controller_stuck = false;
    // The gear in use, 0 = slow mode. If the directions differ, the lower one.
    uint8_t gear = 0;
    uint8_t sending_gear = 0;
    uint8_t receiving_gear = 0;
    // The limit to pass to the next start_fresh().
    uint8_t next_limit = 0;
    // The first thing that failed in the last attempt; "" if nothing did.
    const char *trouble = "";
};

// What the code is given. Bool operations return false for "refused, failed or
// no valid answer".
template <class M>
concept Machine = requires(M &m, Area area, uint32_t n, uint32_t &value, bool &yes, const char *text) {
    static_cast<uint32_t>(m.read(area, n));
    m.write(area, n, n);
    static_cast<uint64_t>(m.firmware(n, n, n));
    static_cast<bool>(m.own_attribute(n, value));
    static_cast<bool>(m.device_attribute(n, value));
    static_cast<bool>(m.set_own_attribute(n, n));
    static_cast<bool>(m.start_link());
    static_cast<bool>(m.open_lists());
    static_cast<bool>(m.device_replies());
    static_cast<bool>(m.ask_device_to_start());
    static_cast<bool>(m.device_still_starting(yes));
    static_cast<uint64_t>(m.now_us());
    m.spin_us(n);
    m.sleep_ms(n);
    m.say(text, n, n); // the caller's log puts its own name in front
};

template <Machine M> class FlashLink {
  public:
    explicit constexpr FlashLink(M &machine) : m_(machine) {}

    // Resets the device and starts the link, up to gear `limit` (0 to 4; 0 =
    // stay in the slow mode). Whatever is in the device's write cache is lost:
    // the caller has dealt with that. No request may be open.
    Result start_fresh(unsigned limit) {
        Result result;
        limit = lower(limit, kHighestGear);
        offer_was_logged_ = false;

        for (unsigned attempt = 1; attempt <= kMostAttempts; ++attempt) {
            // Every attempt starts from the beginning, since the state of link
            // and device is unknown after a failure.
            const Failure failure = try_once(attempt, limit, result);
            if (failure.what == nullptr) {
                result.up = true;
                result.next_limit = static_cast<uint8_t>(limit);
                result.trouble = "";
                return result;
            }
            m_.say(failure.what, attempt, limit);
            result.trouble = failure.what;
            // Only a failed change of speed speaks against the speed.
            if (failure.kind == Kind::speed) limit /= 2;
            result.next_limit = static_cast<uint8_t>(limit);
            if (failure.kind == Kind::stuck) {
                result.controller_stuck = true;
                return result;
            }
        }

        if (!stop_controller()) {
            // `trouble` keeps what failed first.
            m_.say("controller does not stop after the last attempt", kMostAttempts, limit);
            result.controller_stuck = true;
        }
        return result;
    }

    // Makes the controller and the PHY safe to look at, without a link. The
    // controller must be off; if it is not, nothing is touched. The device is
    // NOT reset, so this alone does not prepare for enabling the controller:
    // only start_fresh() does.
    bool surroundings_ready() {
        const char *trouble = nullptr;
        if ((read(kEnable) & kEnableBit) != 0) {
            trouble = "controller is not off";
        } else {
            write(kInterruptEnable, 0);
            trouble = prepare_surroundings();
        }
        if (trouble != nullptr) m_.say(trouble, 0, 0);
        return trouble == nullptr;
    }

  private:
    // --- Controller registers -------------------------------------------------
    static constexpr uint32_t kIdleSleep = 0x18;
    static constexpr uint32_t kEvents = 0x20;
    static constexpr uint32_t kEventLinkError = 1u << 2;
    static constexpr uint32_t kEventPowerMode = 1u << 4;
    static constexpr uint32_t kInterruptEnable = 0x24;
    static constexpr uint32_t kStatus = 0x30;
    static constexpr uint32_t kStatusDevice = 1u << 0;
    static constexpr uint32_t kStatusCommandReady = 1u << 3;
    static constexpr uint32_t kStatusPowerModeShift = 8;
    static constexpr uint32_t kStatusPowerModeMask = 7;
    static constexpr uint32_t kPowerModeDone = 1;
    static constexpr uint32_t kEnable = 0x34;
    static constexpr uint32_t kEnableBit = 1u << 0;
    static constexpr uint32_t kLowestLayerErrors = 0x38;
    static constexpr uint32_t kClockGating = 0x140;
    static constexpr uint32_t kClockGatingEarly = 1u << 7;
    static constexpr uint32_t kReferenceClock = 0x144;
    static constexpr uint32_t kReferenceWanted = 1u << 0;
    static constexpr uint32_t kReferenceRuns = 1u << 1;

    // --- Reset block ------------------------------------------------------------
    struct ResetLine {
        uint32_t into;
        uint32_t out_of;
        uint32_t bit;
    };
    static constexpr ResetLine kResets[] = {
        {0x130, 0x134, 1u << 15}, // controller
        {0x140, 0x144, 1u << 7},  // link protocol
        {0x140, 0x144, 1u << 9},  // PHY
        {0x150, 0x154, 1u << 21}, // encryption
    };

    // --- PHY ----------------------------------------------------------------------
    static constexpr uint32_t kPhyRegisters[] = {0x008C, 0xA09C, 0xA0AC, 0xB044};
    // Each forced part is a pair: a support (power, or the squelch detector)
    // and a connection that is safe only while the support is on (isolation
    // off, or the receiver's lines no longer floating). The registers are
    // indexes into kPhyRegisters.
    struct ForcedPart {
        uint8_t support_register;
        uint32_t support_force, support_on;
        uint8_t connection_register;
        uint32_t connection_force, connection_cut; // cut 0: no value bit
    };
    static constexpr ForcedPart kForcedParts[] = {
        {0, 1u << 10, 1u << 11, 0, 1u << 8, 1u << 9},   // PLL
        {2, 1u << 0, 1u << 1, 1, 1u << 18, 0},          // receiver
        {3, 1u << 17, 1u << 18, 3, 1u << 19, 1u << 20}, // clock recovery
    };

    // --- Secure firmware ------------------------------------------------------------
    static constexpr uint32_t kFirmwareDeviceReset = 0x02;
    static constexpr uint32_t kFirmwareReferenceClock = 0x08;
    static constexpr uint32_t kOff = 0, kOn = 1;
    static constexpr uint32_t kBefore = 0, kAfter = 1;

    // --- Attributes -------------------------------------------------------------------
    static constexpr uint32_t kLineControlRequest = 0x155E;
    static constexpr uint32_t kSendingLanes = 0x1560;
    static constexpr uint32_t kSendingLanesConnected = 0x1561;
    static constexpr uint32_t kSendingGear = 0x1568;
    static constexpr uint32_t kSendingTermination = 0x1569;
    static constexpr uint32_t kClockSeries = 0x156A;
    static constexpr uint32_t kPowerMode = 0x1571;
    static constexpr uint32_t kReceivingLanes = 0x1580;
    static constexpr uint32_t kReceivingLanesConnected = 0x1581;
    static constexpr uint32_t kReceivingGear = 0x1583;
    static constexpr uint32_t kReceivingTermination = 0x1584;
    static constexpr uint32_t kHighestReceivingGear = 0x1587;
    static constexpr uint32_t kVersion = 0x15A9;
    static constexpr uint32_t kTraining = 0x15D4;
    static constexpr uint32_t kClockSaving = 0xD0A6;
    static constexpr uint32_t kClockSavingDeepStall = 1u << 6;
    static constexpr uint32_t kProtocolLowPower = 0xD0A8;

    static constexpr uint32_t kSeriesB = 2;
    static constexpr uint32_t kFastBothWays = 0x11;
    static constexpr uint32_t kTrainingFull = 1, kTrainingNone = 3;
    static constexpr uint32_t kVersionMask = 0xF, kVersion1_8 = 5;
    static constexpr uint32_t kMostLanes = 2;

    struct Setting {
        uint32_t number;
        uint32_t value;
    };
    // --- Times ----------------------------------------------------------------------------
    static constexpr uint32_t kControllerLimitUs = 100'000;
    static constexpr uint32_t kReferenceLimitUs = 3'000;
    static constexpr uint32_t kDeviceStartLimitUs = 3'000'000;
    static constexpr uint32_t kPowerModeLimitUs = 500'000;

    static constexpr uint32_t kLogPauseMs = 50;         // lets the line reach the log
    static constexpr uint32_t kDeviceResetHoldUs = 20;  // at least 10 wanted
    static constexpr uint32_t kDeviceWakeMs = 20;       // at least 10 needed
    static constexpr uint32_t kBlockResetUs = 100;      // the one value known to work
    static constexpr uint32_t kPhySettleUs = 10;        // at least 1 needed
    static constexpr uint32_t kReferenceSettleUs = 100; // at least 32 needed
    static constexpr uint32_t kEnableSettleUs = 200;    // at least 100 needed

    // --- Failures -------------------------------------------------------------------------
    enum class Kind : uint8_t { ordinary, speed, stuck };
    struct Failure {
        const char *what; // nullptr: no failure
        Kind kind;
    };

    // --- One attempt ------------------------------------------------------------------------
    Failure try_once(unsigned attempt, unsigned limit, Result &result) {
        // First, because an enabled controller may still read and write memory
        // for old requests while everything below is pulled from under it.
        if (!stop_controller()) return {"controller does not stop", Kind::stuck};

        if (const char *t = reset_device(attempt, limit)) return {t, Kind::ordinary};
        if (const char *t = prepare_surroundings()) return {t, Kind::ordinary};
        if (const char *t = start_controller()) return {t, Kind::ordinary};
        if (const char *t = bring_link_up()) return {t, Kind::ordinary};
        // The device finishes its own start while the link is still slow. So a
        // device that is itself at fault is not mistaken for a bad speed.
        if (const char *t = finish_device_start()) return {t, Kind::ordinary};
        if (limit != 0) {
            if (const char *t = go_fast(limit, result)) return {t, Kind::speed};
        }
        return {nullptr, Kind::ordinary};
    }

    bool stop_controller() {
        write(kInterruptEnable, 0);
        // Written even if it reads 0: it could be on its way up.
        write(kEnable, 0);
        return wait(kControllerLimitUs, 10, [this] { return (read(kEnable) & kEnableBit) == 0; });
    }

    // The controller is off. If the firmware refuses either call, nothing is
    // known about the device and the attempt must end.
    const char *reset_device(unsigned attempt, unsigned limit) {
        m_.say("resetting the device", attempt, limit);
        m_.sleep_ms(kLogPauseMs); // should the machine hang, this line is the last one
        if (!firmware(kFirmwareDeviceReset, 0, 0)) return "firmware refused device reset";
        m_.spin_us(kDeviceResetHoldUs);
        if (!firmware(kFirmwareDeviceReset, 1, 0)) return "firmware refused end of device reset";
        m_.sleep_ms(kDeviceWakeMs);
        return nullptr;
    }

    // Everything around the controller except the device's reset. The
    // controller is off, interrupts are off.
    const char *prepare_surroundings() {
        // All four together: each of them keeps the state of the earlier link.
        for (const ResetLine &line : kResets)
            m_.write(Area::resets, line.into, line.bit);
        m_.spin_us(kBlockResetUs);
        for (const ResetLine &line : kResets)
            m_.write(Area::resets, line.out_of, line.bit);
        m_.spin_us(kBlockResetUs);

        // Only after the reset, as nobody knows what the reset leaves there.
        give_back_phy_signals();
        if (phy_is_forced()) return "a PHY signal stays forced";

        if (const char *t = start_reference_clock()) return t;

        // Whether the clock gating bit works can't be seen: it reads 0 on this
        // device right after a 1 was written. So no check.
        write(kClockGating, read(kClockGating) | kClockGatingEarly);
        quiet_controller();
        return nullptr;
    }

    // A link that falls asleep by itself is not handled by the driver, and
    // nobody listens to interrupts yet.
    void quiet_controller() {
        write(kInterruptEnable, 0);
        write(kIdleSleep, 0);
    }

    // --- PHY signals back to the hardware -------------------------------------------------
    // The order: supports first, then connections, and the forces end the other
    // way round, connections before supports. Each step is done for ALL parts
    // before the next one begins. Two reasons: a part without power behind an
    // open isolation sends undefined levels into its neighbors, and noise from
    // the lines counts as a signal without the squelch detector. So nothing is
    // connected while any part still lacks its support, and no support leaves
    // our hands while we hold a connection open. Within a step the parts do
    // not depend on each other; there the table's order (by address) has no
    // meaning.
    //
    // Each word is read once and then carried along. Reading again between the
    // writes would be wrong: a value bit whose force is off need not read back
    // what was written.
    void give_back_phy_signals() {
        uint32_t words[4];
        for (unsigned i = 0; i < 4; ++i)
            words[i] = m_.read(Area::phy, kPhyRegisters[i]);
        const auto store = [this, &words](unsigned i) { m_.write(Area::phy, kPhyRegisters[i], words[i]); };
        // A part that the hardware holds completely is left alone. If only one
        // half is forced we take the support too: else nobody would know
        // whether it is on. Decided once, as the force bits change below.
        bool ours[3];
        bool any = false;
        for (unsigned n = 0; n < 3; ++n) {
            const ForcedPart &part = kForcedParts[n];
            ours[n] = (words[part.support_register] & part.support_force) != 0 ||
                      (words[part.connection_register] & part.connection_force) != 0;
            any = any || ours[n];
        }
        if (!any) return;

        for (unsigned n = 0; n < 3; ++n) {
            if (!ours[n]) continue;
            const ForcedPart &part = kForcedParts[n];
            words[part.support_register] |= part.support_on | part.support_force;
            store(part.support_register);
        }
        m_.spin_us(kPhySettleUs);
        for (unsigned n = 0; n < 3; ++n) {
            const ForcedPart &part = kForcedParts[n];
            // The receiver's lines have no value bit: the end of their force,
            // in the next step, is what connects them.
            if (!ours[n] || part.connection_cut == 0) continue;
            words[part.connection_register] &= ~part.connection_cut;
            store(part.connection_register);
        }
        m_.spin_us(kPhySettleUs);
        for (unsigned n = 0; n < 3; ++n) {
            if (!ours[n]) continue;
            words[kForcedParts[n].connection_register] &= ~kForcedParts[n].connection_force;
            store(kForcedParts[n].connection_register);
        }
        for (unsigned n = 0; n < 3; ++n) {
            if (!ours[n]) continue;
            words[kForcedParts[n].support_register] &= ~kForcedParts[n].support_force;
            store(kForcedParts[n].support_register);
        }
    }

    bool phy_is_forced() {
        uint32_t left = 0;
        for (const ForcedPart &part : kForcedParts) {
            left |= m_.read(Area::phy, kPhyRegisters[part.support_register]) & part.support_force;
            left |= m_.read(Area::phy, kPhyRegisters[part.connection_register]) & part.connection_force;
        }
        return left != 0;
    }

    // --- Reference clock --------------------------------------------------------------------
    bool reference_clock_runs() {
        constexpr uint32_t both = kReferenceWanted | kReferenceRuns;
        return (read(kReferenceClock) & both) == both;
    }

    const char *start_reference_clock() {
        // A running clock is left alone, and the firmware is not bothered.
        if (!reference_clock_runs()) {
            const char *trouble = nullptr;
            if (!firmware(kFirmwareReferenceClock, kOn, kBefore)) {
                trouble = "firmware refused the reference clock";
            } else {
                write(kReferenceClock, read(kReferenceClock) | kReferenceWanted);
                if (!wait(kReferenceLimitUs, 10, [this] { return reference_clock_runs(); })) {
                    trouble = "reference clock does not start";
                } else if (!firmware(kFirmwareReferenceClock, kOn, kAfter)) {
                    trouble = "firmware refused the running reference clock";
                }
            }
            if (trouble != nullptr) {
                // Back to "off" for clock and firmware alike, else the firmware
                // keeps parts of its supply on, and the next attempt would find
                // a running clock that the firmware does not know about.
                firmware(kFirmwareReferenceClock, kOff, kBefore);
                write(kReferenceClock, read(kReferenceClock) & ~kReferenceWanted);
                firmware(kFirmwareReferenceClock, kOff, kAfter);
                return trouble;
            }
        }
        m_.spin_us(kReferenceSettleUs);
        return nullptr;
    }

    // --- Controller and link -----------------------------------------------------------------
    const char *start_controller() {
        write(kEnable, kEnableBit);
        m_.spin_us(kEnableSettleUs); // the bit isn't stable before
        if (!wait(kControllerLimitUs, 10, [this] { return (read(kEnable) & kEnableBit) != 0; }))
            return "controller does not start";
        // Enabling resets the controller, so say it again.
        quiet_controller();
        if (!wait(kControllerLimitUs, 10, [this] { return (read(kStatus) & kStatusCommandReady) != 0; }))
            return "controller takes no link command";
        return nullptr;
    }

    const char *bring_link_up() {
        uint32_t saving = 0;
        if (!m_.set_own_attribute(kLineControlRequest, 0)) return "line control not set";
        if (!m_.set_own_attribute(kProtocolLowPower, 0)) return "protocol part not awake";
        if (!m_.own_attribute(kClockSaving, saving) ||
            !m_.set_own_attribute(kClockSaving, saving & ~kClockSavingDeepStall))
            return "deep stall not switched off";

        if (!m_.start_link()) return "link does not start";
        if (!wait(kControllerLimitUs, 10, [this] { return (read(kStatus) & kStatusDevice) != 0; }))
            return "no device on the link";
        // The start leaves a "line reset" behind. Reading clears it, so that
        // errors count from here on.
        (void)read(kLowestLayerErrors);
        write(kEvents, kEventLinkError);

        if (!m_.open_lists()) return "device does not answer";
        return nullptr;
    }

    const char *finish_device_start() {
        if (!m_.ask_device_to_start()) return "device was not asked to start";
        // The time counts from the answer to the request. If it included the
        // request, a thread that was away during it would leave the device no
        // time at all.
        bool answered = true;
        const bool ended = wait(kDeviceStartLimitUs, 1000, [this, &answered] {
            bool still_starting = true;
            answered = m_.device_still_starting(still_starting);
            return !answered || !still_starting;
        });
        if (!answered) return "no answer about the device's start";
        if (!ended) return "device does not finish its start";
        return nullptr;
    }

    // --- Speed ----------------------------------------------------------------------------------
    const char *go_fast(unsigned limit, Result &result) {
        uint32_t own_gear = 0, device_gear = 0, sending_lanes = 0, receiving_lanes = 0;
        if (!m_.own_attribute(kHighestReceivingGear, own_gear) || own_gear == 0 ||
            !m_.device_attribute(kHighestReceivingGear, device_gear) || device_gear == 0)
            return "highest gears unknown";
        if (!m_.own_attribute(kSendingLanesConnected, sending_lanes) ||
            !m_.own_attribute(kReceivingLanesConnected, receiving_lanes) ||
            !lanes_make_sense(sending_lanes) || !lanes_make_sense(receiving_lanes))
            return "connected lanes unknown";
        if (!offer_was_logged_) {
            offer_was_logged_ = true;
            m_.say("gears (this end, device), lanes (sending, receiving), one hex digit each",
                   (digit(own_gear) << 4) | digit(device_gear), (sending_lanes << 4) | receiving_lanes);
        }

        // What one end sends, the other one must be able to receive.
        const uint32_t sending_gear = lower(limit, device_gear);
        const uint32_t receiving_gear = lower(limit, own_gear);

        // An end older than UniPro 1.8 has no training to ask for.
        uint32_t training = kTrainingNone;
        if (sending_gear == 4) {
            uint32_t version = 0;
            if (!m_.own_attribute(kVersion, version)) return "version of this end unknown";
            if ((version & kVersionMask) >= kVersion1_8) training = kTrainingFull;
        }

        // Sorted by number, in one table, so that it can be compared with the
        // sheet's list line by line and a missing one stands out: the change
        // takes whatever is there, and would not complain. The order has no
        // other meaning; only the power mode has a fixed place, after all this.
        const Setting settings[] = {
            {kSendingLanes, sending_lanes},
            {kSendingGear, sending_gear},
            {kSendingTermination, 1},
            {kClockSeries, kSeriesB},
            {kReceivingLanes, receiving_lanes},
            {kReceivingGear, receiving_gear},
            {kReceivingTermination, 1},
            // Timeouts for the other end: flow control, replay, acknowledge,
            // for class 0 and class 1.
            {0x15B0, 8191},
            {0x15B1, 65535},
            {0x15B2, 32767},
            {0x15B3, 8191},
            {0x15B4, 65535},
            {0x15B5, 32767},
            {kTraining, training},
            // The same three for this end.
            {0xD041, 8191},
            {0xD042, 65535},
            {0xD043, 32767},
        };
        for (const Setting &s : settings) {
            if (m_.set_own_attribute(s.number, s.value)) continue;
            // "No training" may be refused: an end without the attribute does none.
            if (s.number == kTraining && s.value == kTrainingNone) continue;
            return s.number == kTraining ? "training refused" : "speed setting refused";
        }

        // An old event would look like the end of this change.
        write(kEvents, kEventPowerMode);
        // This write starts the change, with all that was set above.
        if (!m_.set_own_attribute(kPowerMode, kFastBothWays)) return "change of speed refused";
        if (!wait(kPowerModeLimitUs, 100, [this] { return (read(kEvents) & kEventPowerMode) != 0; }))
            return "change of speed does not end";
        // The event comes after a failure, too; only this field tells.
        const uint32_t outcome = (read(kStatus) >> kStatusPowerModeShift) & kStatusPowerModeMask;
        write(kEvents, kEventPowerMode); // leave no old event to the driver
        if (outcome != kPowerModeDone) return "change of speed failed";
        // A gear can be agreed on and still not work.
        if (!m_.device_replies()) return "device does not answer at the new speed";

        result.sending_gear = static_cast<uint8_t>(sending_gear);
        result.receiving_gear = static_cast<uint8_t>(receiving_gear);
        result.gear = static_cast<uint8_t>(lower(sending_gear, receiving_gear));
        return nullptr;
    }

    // --- Small helpers ----------------------------------------------------------------------------
    static constexpr uint32_t lower(uint32_t a, uint32_t b) { return a < b ? a : b; }
    static constexpr uint32_t digit(uint32_t value) { return lower(value, 0xF); }
    static constexpr bool lanes_make_sense(uint32_t n) { return n >= 1 && n <= kMostLanes; }

    uint32_t read(uint32_t offset) { return m_.read(Area::controller, offset); }
    void write(uint32_t offset, uint32_t value) { m_.write(Area::controller, offset, value); }
    bool firmware(uint32_t operation, uint32_t a, uint32_t b) {
        return static_cast<uint64_t>(m_.firmware(operation, a, b)) == 0;
    }

    // Looks until `look` says yes or the time is over. The clock is read BEFORE
    // each look: a thread that lost the processor for long still looks once
    // more after the time is over, and only that look counts as a failure.
    // The number of looks is limited as well, should the clock stand still.
    template <class Look> bool wait(uint32_t limit_us, uint32_t pause_us, Look look) {
        const uint64_t begin = m_.now_us();
        for (uint32_t looks_left = 2 * (limit_us / pause_us) + 2; looks_left != 0; --looks_left) {
            const bool time_is_over = m_.now_us() - begin >= limit_us;
            if (look()) return true;
            if (time_is_over) return false;
            if (pause_us >= 1000)
                m_.sleep_ms(pause_us / 1000);
            else
                m_.spin_us(pause_us);
        }
        return false;
    }

    M &m_;
    bool offer_was_logged_ = false;
};

} // namespace malum::mt6893_flashlink

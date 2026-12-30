// SPDX-License-Identifier: MIT
/* The Retroid Pocket 4 Pro's touchscreen for macOS: a HID pointer for one finger (mt6893_touch_proto.hpp), a trackpad for
 * more (mt6893_trackpad_proto.hpp).
 *
 * A thread looks every 8 ms, without bus traffic, whether the chip has signalled a frame, and reads one over I2C0 then,
 * while a finger is down, and ten times a second in any case. No interrupt: the chip's line ends at the pin interrupt
 * block, which several drivers will want and which has no driver yet.
 *
 * Set up here: the interrupt type of the chip's pin, a reset of the chip, and its supply if that is off or
 * too low (a regulator behind I2C5, always on in Linux). The bus is mt6893_i2c.cpp's, which sends the chip nothing but
 * mt6893_touch_messages.hpp. Its timing (100 kHz) and pins come from Linux; without it set_up_buses() has set them up, and if
 * they are missing, that is done here.
 *
 * Boot-args: malum_touch=1 turns it on, as a mouse with absolute positions and a trackpad for two and more fingers; 2 is
 * the mouse alone. malum_touch=3 reports a digitizer
 * instead: taps do not click in macOS's desktop then, and the pointer disappears. malum_rotate as for the gamepad, malum_touch_log=1 prints touches, for tests: without it none is ever
 * logged.
 *
 * Hardware facts from Linux (GPL-2.0): drivers/pinctrl/mediatek/mtk-eint.c and the MT6893 device tree. No code taken. */

#include "mt6893_touch.hpp"

#include "malum_platform.hpp"
#include "mt6893_guide.hpp"
#include "mt6893_hid.hpp"
#include "mt6893_i2c.hpp"
#include "mt6893_screen_off.hpp"
#include "mt6893_sd_power.hpp"
#include "mt6893_sd_power_proto.hpp"
#include "mt6893_touch_proto.hpp"
#include "mt6893_trackpad_proto.hpp"
#include "mt6893_unfreeze.hpp"

namespace malum::mt6893_touch {
namespace {

/* --- The chip on I2C0 ---------------------------------------------------------------------------------------------- */

using Session = mt6893_i2c::Session;
constexpr mt6893_i2c::Bus kBus = mt6893_i2c::Bus::I2c0;
constexpr uint32_t kBusWaitMs = 1000u;
constexpr uint32_t kBusPins = 0x490u, kBusPinsMask = 0xFFu << 16,
                   kBusPinsMode = 0x11u << 16; /* GPIO204, 205 */

/* If nobody has set the bus up, that is done here, once. What is missing after it is an error. */
bool prepare_bus() noexcept {
    MmioRegion gpio;
    if (!gpio.map(mt6893_sd::kGpioPhys, mt6893_sd::kBlockBytes)) return false;
    const auto usable = [&gpio](bool quiet) {
        return (gpio.rd32(kBusPins) & kBusPinsMask) == kBusPinsMode &&
               Session(kBus, kBusWaitMs, quiet).ready();
    };
    if (usable(true) || (mt6893_i2c::set_up_bus(kBus) && usable(false))) return true;
    klog("[MT6893-TOUCH] the bus cannot be used, its pins read %#x\n", gpio.rd32(kBusPins));
    return false;
}

template <uint32_t N> bool tell(Session &bus, const uint8_t (&message)[N]) noexcept {
    return bus.write(kChipAddress, message, N);
}
/* The chip does not take a read behind a repeated start. */
template <uint32_t N> bool ask(Session &bus, const uint8_t (&reg)[2], uint8_t (&answer)[N]) noexcept {
    return tell(bus, reg) && bus.receive(kChipAddress, answer, N);
}

/* --- The chip's reset and signal pins ------------------------------------------------------------------------------ */

constexpr uint32_t kPinOutput = 0x000u, kPinHigh = 0x100u, kPinLevel = 0x200u, kPinSet = 4u, kPinClear = 8u;
constexpr uint32_t kResetBit = 1u << 20, kSignalBit = 1u << 21;
constexpr uint32_t kPinModes = 0x320u, kPinModesMask = 0xFFu << 16; /* GPIO20 and 21: 0 = plain pins */
/* The pin interrupt block, one bit a pin; only GPIO21's is written. */
constexpr uint64_t kEintPhys = 0x1000B000ULL;
constexpr uint32_t kEintStatus = 0x000u, kEintAcknowledge = 0x040u, kEintEdge = 0x1C0u, kEintFalling = 0x380u;

class Pins {
  public:
    bool open() noexcept {
        if (!gpio_.map(mt6893_sd::kGpioPhys, mt6893_sd::kBlockBytes) ||
            !eint_.map(kEintPhys, mt6893_sd::kBlockBytes))
            return false;
        const uint32_t modes = gpio_.rd32(kPinModes);
        klog("[MT6893-TOUCH] from Linux: reset %s, signal %s, pin modes %#x\n",
             (gpio_.rd32(kPinHigh) & kResetBit) != 0u ? "released" : "HELD",
             (gpio_.rd32(kPinLevel) & kSignalBit) != 0u ? "high" : "low", modes);
        if ((modes & kPinModesMask) != 0u) return false;
        eint_.wr32(kEintEdge, kSignalBit);
        eint_.wr32(kEintFalling, kSignalBit);
        eint_.wr32(kEintAcknowledge, kSignalBit);
        return true;
    }
    void reset_chip() const noexcept {
        gpio_.wr32(kPinHigh + kPinClear, kResetBit);
        gpio_.wr32(kPinOutput + kPinSet, kResetBit);
        kpi_IOSleep(20u);
        gpio_.wr32(kPinHigh + kPinSet, kResetBit);
        kpi_IOSleep(60u);
    }
    bool low() const noexcept { return (gpio_.rd32(kPinLevel) & kSignalBit) == 0u; }
    /* The line has fallen since the last call. */
    bool fallen() const noexcept {
        if ((eint_.rd32(kEintStatus) & kSignalBit) == 0u) return false;
        eint_.wr32(kEintAcknowledge, kSignalBit);
        return true;
    }

  private:
    MmioRegion gpio_, eint_;
};

/* --- The thread ---------------------------------------------------------------------------------------------------- */

Pins g_pins;
bool g_test_source;
IOService *g_provider;
mt6893_hid::Device g_device, g_trackpad;
bool g_moves_pointer;   /* one finger is a mouse, not a digitizer's */
bool g_running, g_stop; /* atomic */

/* Reset, then what the vendor's driver does: enter the information mode, check the code, leave it. */
bool start_chip() noexcept {
    constexpr uint32_t kAttempts = 3u;
    for (uint32_t attempt = 0u; attempt < kAttempts; ++attempt) {
        g_pins.reset_chip();
        uint8_t code[4] = {}, version[4] = {};
        Session bus(kBus, kBusWaitMs, true);
        bool ok = tell(bus, kInfoStart);
        kpi_IOSleep(10u);
        ok = ok && ask(bus, kCheckRegister, code) && check_code_valid(code) &&
             ask(bus, kVersionRegister, version);
        const uint32_t events = bus.last_events();
        if (ok) bus.show_speed(kChipAddress, kVersionRegister, sizeof(kVersionRegister));
        const bool left = tell(bus, kInfoEnd);
        kpi_IOSleep(5u);
        if (ok && left) {
            klog("[MT6893-TOUCH] chip found, firmware %02x%02x%02x%02x\n", version[3], version[2], version[1],
                 version[0]);
            return true;
        }
        klog("[MT6893-TOUCH] no answer from the chip: events %#x, code %02x%02x%02x%02x\n", events, code[0],
             code[1], code[2], code[3]);
    }
    return false;
}

struct Counts {
    uint32_t signals, lows, slow_finds; /* what made a new touch known */
    uint32_t frames, invalid, bus_errors;
    uint32_t several, not_taken; /* frames with two and more fingers; trackpad frames that macOS refused */
};
Counts g_counts;

enum class Look : uint8_t { Nothing, Frame, Error };

/* One finger is in the first seven bytes. The rest is read only if there are more, as the vendor's driver does. */
Look read_touch(Touches &touches) noexcept {
    uint8_t frame[kLongFrameBytes] = {};
    uint32_t bytes = 0u;
    if (g_test_source) {
        bytes = take_test_touch(frame);
        if (bytes == 0u) return Look::Nothing;
    } else {
        Session bus(kBus, kBusWaitMs, true);
        uint8_t head[kFrameBytes] = {}, more[kLongFrameBytes - kFrameBytes] = {};
        if (!ask(bus, kFrameRegister, head)) return Look::Error;
        bytes = kFrameBytes;
        if (head[6] == 0xABu && frame_bytes(head) > kFrameBytes) {
            if (!ask(bus, kMoreFingers, more)) return Look::Error;
            bytes = kLongFrameBytes;
        }
        mem_copy(frame, head, sizeof(head));
        mem_copy(frame + sizeof(head), more, sizeof(more));
        /* Invalid ones too, as the vendor's driver does. */
        if (!tell(bus, kAcknowledge)) return Look::Error;
    }
    return decode_frame(frame, bytes, touches) ? Look::Frame : Look::Nothing;
}

void log_report(const TouchReport &r, const Touch &touch, IOReturn result) noexcept {
    klog("[MT6893-TOUCH] TEST: %s%s%s at %u, %u of 32767; panel %u, %u%s\n",
         (r.bits & kInRange) != 0u ? "finger" : "nothing", (r.bits & kPressed) != 0u ? " PRESSED" : "",
         (r.bits & kSecondary) != 0u ? " SECONDARY" : "", r.x_low | r.x_high << 8, r.y_low | r.y_high << 8,
         touch.at.x, touch.at.y, result == kIOReturnSuccess ? "" : ", NOT TAKEN");
}

void print_counts(uint32_t seconds) noexcept {
    klog("[MT6893-TOUCH] after %u s: %u frames, %u with several fingers; touches noticed by signal %u, level "
         "%u, slow look %u; %u "
         "empty "
         "looks, %u bus errors, %u trackpad frames refused\n",
         seconds, g_counts.frames, g_counts.several, g_counts.signals, g_counts.lows, g_counts.slow_finds,
         g_counts.invalid, g_counts.bus_errors, g_counts.not_taken);
}

/* A test of the panel: how many fingers, and how many frames a second. */
class Rate {
  public:
    void add(uint32_t now, uint32_t fingers) noexcept {
        if (fingers != fingers_ || now - start_ >= 1000u) {
            if (fingers_ >= 2u && now - start_ >= 100u)
                klog("[MT6893-TOUCH] TEST: %u fingers, %u frames in %u ms\n", fingers_, frames_,
                     now - start_);
            start_ = now;
            frames_ = 0u;
            fingers_ = fingers;
        }
        ++frames_;
    }

  private:
    uint32_t start_ = 0u, frames_ = 0u, fingers_ = 0u;
};

/* One line a gesture: what the trackpad sent. The way of the first two fingers is in pixels of the panel. */
class Sent {
  public:
    /* True when it printed a line. */
    bool add(uint32_t now, const TrackpadFrame &frame, const Touches &touches, bool taken,
             bool print) noexcept {
        const uint32_t fingers = (frame.bytes - kFrameHead) / kFingerBytes;
        if (frames_ == 0u) start_ = now;
        ++frames_;
        refused_ += !taken;
        if (fingers > most_) most_ = fingers;
        if (touches.count >= 2u) {
            for (uint32_t i = 0u; i < 2u; ++i) {
                to_[2u * i] = static_cast<int32_t>(touches.finger[i].at.x);
                to_[2u * i + 1u] = static_cast<int32_t>(touches.finger[i].at.y);
            }
            if (!placed_) mem_copy(from_, to_, sizeof(to_));
            placed_ = true;
        }
        if (fingers != 0u) return false;
        if (print)
            klog("[MT6893-TOUCH] TEST: trackpad sent %u frames in %u ms, up to %u fingers, moved %d, %d and "
                 "%d, "
                 "%d; %u refused\n",
                 frames_, now - start_, most_, to_[0] - from_[0], to_[1] - from_[1], to_[2] - from_[2],
                 to_[3] - from_[3], refused_);
        *this = Sent();
        return print;
    }

  private:
    uint32_t start_ = 0u, frames_ = 0u, most_ = 0u, refused_ = 0u;
    int32_t from_[4] = {}, to_[4] = {};
    bool placed_ = false;
};

void run(uint32_t quarters, bool trackpad, bool log) noexcept {
    constexpr uint32_t kStepMs = 8u, kSlowLookMs = 100u, kSilentMs = 1000u, kMaxErrors = 10u,
                       kMaxRestarts = 5u;
    constexpr uint32_t kRestStepMs = 40u, kRestLookMs = 500u; /* mt6893_screen_off.cpp */
    constexpr uint32_t kMaxLines = 200u, kListMs = 10000u, kCountMs = 60000u;
    Hand hand(quarters, trackpad);
    Touches touches = {};
    Rate rate;
    Sent sent;
    TouchReport last = hand.release(0u); /* nothing is sent before the first touch: it would move a pointer */
    uint32_t looked = 0u, heard = 0u, errors = 0u, restarts = 0u, lines = 0u, count_at = kCountMs;
    bool listed = !log;
    const uint64_t start = now_usec();
    uint64_t began = start;
    for (;;) {
        /* The bus takes up to 5 ms for five fingers: that is part of the step. */
        const uint64_t busy_ms = (now_usec() - began) / 1000u;
        /* In the dark, but not with a finger down. The chip's signal is latched: a touch is only noticed a little later. */
        const uint32_t step_ms =
            touches.count != 0u ? kStepMs : mt6893_screen_off::poll_ms(kStepMs, kRestStepMs);
        const uint32_t slow_look_ms = mt6893_screen_off::poll_ms(kSlowLookMs, kRestLookMs);
        kpi_IOSleep(busy_ms + 2u >= step_ms ? 2u : step_ms - static_cast<uint32_t>(busy_ms));
        if (__atomic_load_n(&g_stop, __ATOMIC_ACQUIRE)) return;
        began = now_usec();
        const uint32_t now = static_cast<uint32_t>((now_usec() - start) / 1000u);
        const bool fallen = !g_test_source && g_pins.fallen(), low = !g_test_source && g_pins.low();
        bool fresh = false;
        if (fallen || low || touches.count != 0u || g_test_source || now - looked >= slow_look_ms) {
            looked = now;
            const bool was_down = touches.count != 0u;
            const Look look = read_touch(touches);
            fresh = look == Look::Frame;
            errors = look == Look::Error ? errors + 1u : 0u;
            g_counts.bus_errors += look == Look::Error;
            g_counts.invalid += look == Look::Nothing;
            if (look == Look::Frame) {
                heard = now;
                ++g_counts.frames;
                g_counts.several += touches.count >= 2u;
                if (log && lines < kMaxLines) rate.add(now, touches.count);
                if (!was_down && touches.count != 0u)
                    ++(fallen ? g_counts.signals : low ? g_counts.lows : g_counts.slow_finds);
            }
        }
        /* The chip should tell when the finger leaves. If it does not, do not leave a button held. */
        const bool lost = errors >= kMaxErrors || (touches.count != 0u && now - heard >= kSilentMs);
        const Touch first = touches.first();
        if (lost) touches = {};
        const TouchReport report = lost ? hand.release(now) : hand.update(now, touches, fresh);
        if (g_moves_pointer && !(report == last))
            mt6893_unfreeze::pointer_to(report.x_low | report.x_high << 8, report.y_low | report.y_high << 8);
        const IOReturn result = report == last ? kIOReturnSuccess : mt6893_hid::deliver(g_device, &report);
        if (mt6893_guide::enabled())
            mt6893_guide::touch_report(report.bits, report.x_low | report.x_high << 8,
                                       report.y_low | report.y_high << 8);
        if (log && report.bits != last.bits && lines++ < kMaxLines) log_report(report, first, result);
        if (const TrackpadFrame &frame = hand.frame(); frame.bytes != 0u) {
            const bool taken = mt6893_hid::deliver(g_trackpad, frame.data, frame.bytes) == kIOReturnSuccess;
            g_counts.not_taken += !taken;
            lines += sent.add(now, frame, touches, taken, log && lines < kMaxLines);
        }
        last = report;
        if (errors >= kMaxErrors) {
            errors = 0u;
            if (restarts++ >= kMaxRestarts || !start_chip()) {
                last.bits = 0u;
                (void)mt6893_hid::deliver(g_device, &last);
                klog("[MT6893-TOUCH] given up after %u bus errors\n", g_counts.bus_errors);
                return;
            }
        }
        if (!listed && now >= kListMs) {
            listed = true;
            mt6893_hid::print_event_drivers("MT6893-TOUCH");
        }
        if (now >= count_at) {
            print_counts(now / 1000u);
            count_at = log || mt6893_guide::enabled() ? count_at + kCountMs : ~0u;
        }
    }
}

uint32_t trackpad_property(uint8_t number, uint8_t *out, uint32_t room) noexcept {
    uint8_t bytes[kPropertyBytes] = {};
    const uint32_t length = property(number, mt6893_hid::picture_quarters(), bytes);
    if (length > room) return 0u;
    mem_copy(out, bytes, length);
    return length;
}

/* macOS's driver for built-in trackpads takes a mouse with this transport, and starts it without a command. */
bool publish_trackpad() noexcept {
    g_trackpad =
        mt6893_hid::device("Retroid Pocket Trackpad", kTrackpadDescriptor, kTrackpadFrameBytes, 0x01u, 0x02u);
    g_trackpad.transport = "FIFO";
    g_trackpad.feature = trackpad_property;
    g_trackpad.location = 1u; /* becomes the trackpad's number, and macOS leaves number 0 out of its list */
    return mt6893_hid::publish(g_trackpad, g_provider);
}

void drive() noexcept {
    const uint32_t quarters = mt6893_hid::picture_quarters();
    const int mode = mt6893_hid::number_arg("malum_touch", 0);
    const bool tablet = mode != 3;
    if (!g_test_source) {
        klog("[MT6893-TOUCH] switching on I2C0\n"); /* the last line if that hangs */
        (void)mt6893_sd::supply_touchscreen();      /* if it stays off, the chip gives no answer */
        if (!g_pins.open() || !prepare_bus() || !start_chip()) {
            klog("[MT6893-TOUCH] off: the chip cannot be used\n");
            return;
        }
    }
    constexpr const char *kName = "Retroid Pocket Touchscreen";
    g_device = tablet ? mt6893_hid::device(kName, kTabletDescriptor, sizeof(TouchReport), 0x01u, 0x02u)
                      : mt6893_hid::device(kName, kDigitizerDescriptor, sizeof(TouchReport), 0x0Du, 0x04u);
    g_moves_pointer = tablet;
    if (!mt6893_hid::publish(g_device, g_provider)) {
        klog("[MT6893-TOUCH] could not publish the HID device\n");
        return;
    }
    klog("[MT6893-TOUCH] published as a %s, picture turned by %u degrees\n", tablet ? "tablet" : "digitizer",
         quarters * 90u);
    const bool trackpad = mode == 1 && publish_trackpad();
    if (mode == 1)
        klog("[MT6893-TOUCH] %s\n", trackpad ? "with a trackpad for two and more fingers"
                                             : "no trackpad for two and more fingers: could not publish it");
    run(quarters, trackpad, mt6893_hid::number_arg("malum_touch_log", 0) != 0);
}

void thread(void *) noexcept {
    drive();
    __atomic_store_n(&g_running, false, __ATOMIC_RELEASE);
}

/* The last frame of a test. Its length goes in last and comes out first; a frame that comes while the last one is read is
 * lost. */
uint8_t g_test_frame[kLongFrameBytes];
uint32_t g_test_bytes; /* atomic */
uint32_t g_test_keys = 0xFFFFu;

} // namespace

void test_input(uint8_t command, const uint8_t *payload, uint32_t length) noexcept {
    if (command == kTestTouch && length >= kFrameBytes && length <= kLongFrameBytes &&
        __atomic_load_n(&g_test_bytes, __ATOMIC_ACQUIRE) == 0u) {
        mem_copy(g_test_frame, payload, length);
        __atomic_store_n(&g_test_bytes, length, __ATOMIC_RELEASE);
    }
    if (command == kTestKeys && length == 2u)
        __atomic_store_n(&g_test_keys, static_cast<uint32_t>(payload[0] | payload[1] << 8), __ATOMIC_RELEASE);
}

uint32_t take_test_touch(uint8_t (&out)[kLongFrameBytes]) noexcept {
    const uint32_t bytes = __atomic_load_n(&g_test_bytes, __ATOMIC_ACQUIRE);
    if (bytes == 0u) return 0u;
    mem_copy(out, g_test_frame, sizeof(out));
    __atomic_store_n(&g_test_bytes, 0u, __ATOMIC_RELEASE);
    return bytes;
}

uint32_t test_keys() noexcept {
    return __atomic_load_n(&g_test_keys, __ATOMIC_ACQUIRE);
}

void start() noexcept {
    g_provider = mt6893_hid::find_node("/arm-io/mt6893-touch");
    if (!g_provider) {
        g_provider = mt6893_hid::find_node("/arm-io/mt6893-touch-test");
        g_test_source = g_provider != nullptr;
    }
    if (!g_provider) {
        klog("[MT6893-TOUCH] off: not in the device tree\n");
    } else if (mt6893_hid::number_arg("malum_touch", 0) == 0) {
        klog("[MT6893-TOUCH] off (malum_touch=1 turns it on)\n");
    } else {
        __atomic_store_n(&g_running, true, __ATOMIC_RELEASE);
        if (kpi_IOCreateThread(thread, nullptr)) return;
        __atomic_store_n(&g_running, false, __ATOMIC_RELEASE);
        klog("[MT6893-TOUCH] no thread\n");
    }
}

bool quiesce(uint32_t wait_ms) noexcept {
    __atomic_store_n(&g_stop, true, __ATOMIC_RELEASE);
    for (uint32_t waited = 0u; __atomic_load_n(&g_running, __ATOMIC_ACQUIRE); ++waited) {
        if (waited >= wait_ms) return false;
        kpi_IOSleep(1u);
    }
    return true;
}

} // namespace malum::mt6893_touch

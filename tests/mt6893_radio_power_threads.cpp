// SPDX-License-Identifier: MIT
//
// Two radios that start and stop at the same time, each in a thread of its
// own, with the caller's lock around every call as the contract asks, and a
// third thread that is the firmware. Then two subsystems side by side without
// any common lock: this shows that the header has no state outside its object.
// For the thread sanitizer.
#include "mt6893_radio_power_model.hpp"

#include "mt6893_radio_power.hpp"

#include <atomic>

using namespace malum::mt6893_radio_power;
using P = Power<Model>;

#define OK(c) NEED(c, "%s:%d: %s", __FILE_NAME__, __LINE__, #c)

int main() {
    {
        g_case = "two radios";
        Model m(7);
        m.threaded = true;
        m.begin();
        P p(m);
        std::mutex caller;
        std::atomic<bool> stop{false};
        std::atomic<int> both{0};
        auto radio = [&](Radio r, uint32_t bit, u32 seed) {
            g_case = "two radios";
            std::mt19937 rng(seed);
            auto locked = [&](auto f) {
                bool ok;
                {
                    std::lock_guard hold(caller);
                    m.begin();
                    ok = f();
                    m.no_lock_held();
                    if (p.on()) m.check_on(p.has(Radio::Bluetooth), p.has(Radio::Wifi));
                    else m.check_off();
                    if (p.has(Radio::Bluetooth) && p.has(Radio::Wifi)) ++both;
                }
                for (u32 i = rng() % 4; i; --i) std::this_thread::yield();
                return ok;
            };
            for (int i = 0; i < 40; ++i) {
                OK(locked([&] { return p.switch_on(r); }));
                OK(locked([&] { return p.wake(r); }));
                OK(locked([&] { return p.bus_clocks(true); }));
                OK(locked([&] { return m.plls_on(); }));
                OK(locked([&] { return p.clock_vote(bit, true); }));
                OK(locked([&] { Awake<Model> awake(p, r); return bool(awake); }));
                OK(locked([&] { uint32_t v = 0; return p.chip_read(0x02C, v) && v == 0x66358A11; }));
                OK(locked([&] { return p.clock_vote(bit, false); }));
                OK(locked([&] { return p.bus_clocks(false); }));
                OK(locked([&] { p.release(r); return true; }));
                OK(locked([&] { return p.switch_off(r) && !p.has(r); }));
            }
        };
        std::thread firmware([&] {
            g_case = "firmware";
            for (u32 n = 0; !stop; ++n) {
                m.firmware_step(n % 3 == 0 ? 11 : n % 3 == 1 ? 19 : 20);
                for (int i = 0; i < 20; ++i) std::this_thread::yield();
            }
        });
        std::thread a(radio, Radio::Bluetooth, kVoteBluetooth, 1), b(radio, Radio::Wifi, kVoteWifi, 2);
        a.join();
        b.join();
        stop = true;
        firmware.join();
        OK(!p.on() && both > 0);
        m.check_off();
        printf("ok   two radios in two threads (%d steps with both on)\n", both.load());
    }
    {
        auto alone = [](u32 seed) {
            g_case = "two subsystems";
            Model m(seed);
            P p(m);
            for (int i = 0; i < 10; ++i) {
                m.begin();
                OK(p.switch_on(Radio::Wifi) && p.wake(Radio::Wifi) && p.bus_clocks(true) && p.bus_clocks(false));
                OK(p.switch_on(Radio::Bluetooth) && p.switch_off(Radio::Wifi) && p.switch_off(Radio::Bluetooth));
                m.check_off();
            }
        };
        std::thread a(alone, 1), b(alone, 2);
        a.join();
        b.join();
        puts("ok   two subsystems in two threads without a common lock");
    }
}

/* The hands-on input test: prints what to press in large letters and what arrived (mt6893_guide_proto.hpp).
 *
 * Only with malum_input_guide=1. It replaces the prompts of malum_usb_keys=1 and malum_pad_log=1. Its last lines are a
 * summary, since the RAM console keeps only the end of a long run. */

#include "mt6893_guide.hpp"

#include "mt6893_guide_proto.hpp"
#include "vma2_kpi.hpp"

namespace malum::mt6893_guide {
namespace {

constexpr uint32_t kStartMs = 45000u; /* the console is quiet by then and USB is up */
constexpr uint32_t kTickMs = 20u;

/* Written by the drivers' threads, one writer a field; read by the guide's. */
Input g_input;

template <typename T> void set(T &field, T value) noexcept {
    __atomic_store_n(&field, value, __ATOMIC_RELEASE);
}
template <typename T> T get(const T &field) noexcept {
    return __atomic_load_n(&field, __ATOMIC_ACQUIRE);
}

/* The counters first: what they announce is then at least as new. */
Input look() noexcept {
    Input in = {};
    in.keys = get(g_input.keys);
    in.presses = get(g_input.presses);
    in.letter = get(g_input.letter);
    in.button = get(g_input.button);
    in.arrow = get(g_input.arrow);
    in.held = get(g_input.held);
    in.x = get(g_input.x);
    in.y = get(g_input.y);
    in.up = get(g_input.up);
    in.right = get(g_input.right);
    return in;
}

void banner(const char *text) noexcept {
    char row[kBannerColumns + 1u];
    klog("\n");
    for (uint32_t i = 0u; i < kBannerRows; ++i)
        if (banner_row(text, i, row)) klog("%s\n", row);
    klog("\n");
}

void received(const char *verdict, const Step &s, const Input &in) noexcept {
    klog("GUIDE %s: %s. Last key %c, button %u, arrow %#x; pointer %s %u %s %u, scroll %s %u %s %u\n",
         s.label, verdict, in.letter != 0u ? in.letter : '-', in.button, in.arrow,
         in.x < 0 ? "left" : "right", in.x < 0 ? -in.x : in.x, in.y < 0 ? "up" : "down",
         in.y < 0 ? -in.y : in.y, in.up < 0 ? "down" : "up", in.up < 0 ? -in.up : in.up,
         in.right < 0 ? "left" : "right", in.right < 0 ? -in.right : in.right);
}

void thread(void *) noexcept {
    Guide guide;
    kpi_IOSleep(kStartMs);
    const uint64_t start = now_usec();
    while (!guide.finished()) {
        const Input in = look();
        switch (guide.tick(static_cast<uint32_t>((now_usec() - start) / 1000u), in)) {
        case Event::None:
            break;
        case Event::Show:
            banner(guide.step().label);
            break;
        case Event::Ok:
            received("ok", guide.step(), in);
            banner("OK");
            break;
        case Event::Wrong:
            received("SOMETHING ELSE CAME", guide.step(), in);
            break;
        case Event::Missed:
            received("MISSED", guide.step(), in);
            banner("MISSED");
            break;
        }
        kpi_IOSleep(kTickMs);
    }
    banner("DONE");
    uint32_t passed = 0u;
    for (uint32_t i = 0u; i < kStepCount; ++i)
        passed += guide.passed() >> i & 1u;
    klog("GUIDE RESULT: %u of %u ok\n", passed, kStepCount);
    for (uint32_t i = 0u; i < kStepCount; ++i) {
        const bool ok = (guide.passed() >> i & 1u) != 0u, wrong = (guide.wrong() >> i & 1u) != 0u;
        if (!ok || wrong)
            klog("GUIDE RESULT: %s %s\n", kSteps[i].label, ok ? "ok, after something else" : "NOT OK");
    }
}

} // namespace

bool enabled() noexcept {
    static uint32_t s_mode; /* 0: not read yet, 1: off, 2: on */
    uint32_t mode = get(s_mode);
    if (mode == 0u) {
        int value = 0;
        mode =
            kpi_PE_parse_boot_argn("malum_input_guide", &value, sizeof(value)) != 0 && value != 0 ? 2u : 1u;
        set(s_mode, mode);
    }
    return mode == 2u;
}

void keyboard_key(char letter) noexcept {
    set(g_input.letter, static_cast<uint8_t>(letter));
    set(g_input.keys, g_input.keys + 1u);
}

void pad_report(uint32_t held, uint32_t pressed, const uint8_t *keys, uint32_t key_count, int32_t x,
                int32_t y, int32_t up, int32_t right) noexcept {
    set(g_input.x, g_input.x + x);
    set(g_input.y, g_input.y + y);
    set(g_input.up, g_input.up + up);
    set(g_input.right, g_input.right + right);
    set(g_input.held, held);
    if (pressed == 0u) return;
    uint8_t button = 0u, arrow = 0u;
    while ((pressed >> button & 1u) == 0u)
        ++button;
    for (uint32_t i = 0u; i < key_count; ++i)
        if (keys[i] >= 0x4Fu && keys[i] <= 0x52u) arrow = keys[i];
    set(g_input.button, button);
    set(g_input.arrow, arrow);
    set(g_input.presses, g_input.presses + 1u);
}

void start() noexcept {
    if (enabled() && !kpi_IOCreateThread(thread, nullptr)) klog("GUIDE: no thread\n");
}

} // namespace malum::mt6893_guide

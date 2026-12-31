// SPDX-License-Identifier: MIT
/* mt6893_audio.cpp itself, on the real drivers below it and the model of mt6893_safety_driver.cpp: a program plays at full scale through one
 * volume control, headphones go in and out, and at every moment the level at the headphone buffer's output is worked out from the ring
 * where the DMA reads, the gain field and the buffer's gain. */

#define MT6893_WITH_AUDIO 1
#define main safety_main
#include <vector>
#include "mt6893_safety_driver.cpp"
#undef main

static void (*g_in_clip)();      /* runs while a clip is under way */
static void (*g_during_start)(); /* runs when the slider is set */
static void (
    *g_in_tick)(); /* runs when a tick has begun and looks at the time: what other threads do there */
#undef cpu_cache_clean_inv
#define cpu_cache_clean_inv(va, len) ((void)(va), (void)(len), g_in_clip ? g_in_clip() : (void)0)
#include "../drivers/experimental/mt6893/mt6893_audio.cpp"

namespace sim {
constexpr size_t kBytes = 512;
alignas(16) uint8_t g_objects[8][kBytes];
int32_t g_shown;                /* where the slider is */
bool g_slider_is_stuck = false; /* hardwareValueChanged() has no effect */
using Handler = IOReturn (*)(OSObject *, IOAudioControl *, int32_t, int32_t);
uint32_t g_timeout; /* of the driver's timer, ms. 0: none */
Handler g_moved;
OSObject *g_target;
template <class T> T *object(int i) {
    return reinterpret_cast<T *>(g_objects[i]);
}
/* The user, or macOS, moves the slider. */
bool slide(int32_t value) {
    if (value == g_shown) return true;
    if (g_moved(g_target, object<IOAudioControl>(1), g_shown, value) != kIOReturnSuccess) return false;
    g_shown = value;
    return true;
}
} // namespace sim

/* What audio.cpp needs beyond the model's own. */
uint32_t kpi_max_rt_quantum, kpi_min_rt_quantum;
extern "C" {
uint64_t kpi_mach_absolute_time() {
    if (auto run = g_in_tick) {
        g_in_tick = nullptr;
        run();
    }
    return model::g_now_us;
}
void kpi_nanoseconds_to_absolutetime(uint64_t ns, uint64_t *t) {
    *t = ns / 1000u;
}
bool kpi_IOAudioEngine_initHardware(void *, IOService *) {
    return true;
}
void kpi_IOAudioEngine_setDescription(void *, const char *) {}
void kpi_IOAudioEngine_setSampleRate(void *, const _IOAudioSampleRate *) {}
void kpi_IOAudioEngine_setNumSampleFramesPerBuffer(void *, uint32_t) {}
void kpi_IOAudioEngine_setSampleOffset(void *, uint32_t) {}
IOReturn kpi_IOAudioEngine_addAudioStream(void *, IOAudioStream *) {
    return 0;
}
IOWorkLoop *kpi_IOAudioEngine_getWorkLoop(const void *) {
    return sim::object<IOWorkLoop>(3);
}
void kpi_IOAudioEngine_takeTimeStamp(void *, bool, uint64_t *) {}
IOReturn kpi_IOAudioEngine_addDefaultAudioControl(void *, IOAudioControl *) {
    return 0;
}
IOAudioStream *kpi_IOAudioStream_alloc(const OSMetaClass *) {
    return sim::object<IOAudioStream>(2);
}
bool kpi_IOAudioStream_initWithAudioEngine(IOAudioStream *, IOAudioEngine *, uint32_t, uint32_t, const char *,
                                           OSDictionary *) {
    return true;
}
void kpi_IOAudioStream_addAvailableFormat(IOAudioStream *, const _IOAudioStreamFormat *,
                                          const _IOAudioSampleRate *, const _IOAudioSampleRate *,
                                          const void *, uint32_t) {}
IOReturn kpi_IOAudioStream_setFormat(IOAudioStream *, const _IOAudioStreamFormat *, bool) {
    return 0;
}
void kpi_IOAudioStream_setSampleBuffer(IOAudioStream *, void *, uint32_t) {}
IOAudioControl *kpi_IOAudioLevelControl_createVolumeControl(int32_t value, int32_t, int32_t, int32_t, int32_t,
                                                            uint32_t, const char *, uint32_t, uint32_t) {
    sim::g_shown = value;
    return sim::object<IOAudioControl>(1);
}
IOAudioControl *kpi_IOAudioToggleControl_createMuteControl(bool, uint32_t, const char *, uint32_t, uint32_t) {
    return sim::object<IOAudioControl>(4);
}
void kpi_IOAudioControl_setValueChangeHandler(IOAudioControl *control, sim::Handler handler,
                                              OSObject *target) {
    if (control != sim::object<IOAudioControl>(1)) return;
    sim::g_moved = handler;
    sim::g_target = target;
}
int32_t kpi_IOAudioControl_getIntValue(IOAudioControl *) {
    return sim::g_shown;
}
OSObject *kpi_OSNumber_withNumber(uint64_t value, uint32_t) {
    std::memcpy(sim::g_objects[5], &value, sizeof(value));
    return sim::object<OSObject>(5);
}
IOReturn kpi_IOAudioControl_hardwareValueChanged(IOAudioControl *, OSObject *value) {
    if (g_during_start) g_during_start();
    if (!sim::g_slider_is_stuck) std::memcpy(&sim::g_shown, value, sizeof(sim::g_shown));
    return 0;
}
bool kpi_IORegistryEntry_setPropU64(void *, const char *, uint64_t, uint32_t) {
    return true;
}
IOTimerEventSource *kpi_IOTimerEventSource_create(uint32_t, OSObject *,
                                                  void (*)(OSObject *, IOTimerEventSource *)) {
    return sim::object<IOTimerEventSource>(6);
}
IOReturn kpi_IOTimerEventSource_setTimeoutMS(IOTimerEventSource *, uint32_t ms) {
    sim::g_timeout = ms;
    return 0;
}
void kpi_IOTimerEventSource_cancelTimeout(IOTimerEventSource *) {
    sim::g_timeout = 0;
}
IOReturn kpi_IOWorkLoop_addEventSource(IOWorkLoop *, IOEventSource *) {
    return 0;
}
void *kpi_IOMallocData(size_t n) {
    return std::calloc(1, n);
}
}

/* Only for registering the device, which does not happen here: names without code, so that a call would crash. */
#define NAME_2(p, x) #p #x
#define NAME_1(p, x) NAME_2(p, x)
#define NOTHING(x)                                                                                           \
    asm(".data\n.p2align 4\n.globl " NAME_1(__USER_LABEL_PREFIX__, x) "\n" NAME_1(                           \
        __USER_LABEL_PREFIX__, x) ":\n.quad 0, 0\n.text\n")
NOTHING(kpi_IOAudioDevice_activateAudioEngine);
NOTHING(kpi_IOAudioDevice_ctor);
NOTHING(kpi_IOAudioDevice_dtor);
NOTHING(kpi_IOAudioDevice_init);
NOTHING(kpi_IOAudioDevice_initHardware);
NOTHING(kpi_IOAudioDevice_setDeviceModelName);
NOTHING(kpi_IOAudioDevice_setDeviceName);
NOTHING(kpi_IOAudioDevice_setDeviceTransportType);
NOTHING(kpi_IOAudioDevice_setManufacturerName);
NOTHING(kpi_IOAudioDevice_start);
NOTHING(kpi_IOAudioEngine_ctor);
NOTHING(kpi_IOAudioEngine_dtor);
NOTHING(kpi_IOAudioEngine_free);
NOTHING(kpi_IOAudioEngine_init);
NOTHING(kpi_IOAudioEngine_stop);
NOTHING(kpi_IOFreeData);
NOTHING(kpi_IORegistryEntry_setName);
NOTHING(kpi_IOService_attach);
NOTHING(kpi_IOService_detach);
NOTHING(kpi_IOService_getResourceService);
NOTHING(kpi_IOService_registerService);
NOTHING(kpi_IOWorkLoop_removeEventSource);
NOTHING(kpi_OSKextLoadKextWithIdentifier);
NOTHING(kpi_OSMetaClass_ctor);
NOTHING(kpi_OSMetaClass_getClassSize);
NOTHING(kpi_OSMetaClass_instanceConstructed);
NOTHING(kpi_OSMetaClass_postModLoad);
NOTHING(kpi_OSMetaClass_preModLoad);
NOTHING(kpi_gIOServicePlane);
NOTHING(kpi_gMetaClass_IOAudioDevice);
NOTHING(kpi_gMetaClass_IOAudioEngine);
NOTHING(kpi_gMetaClass_IOAudioStream);
NOTHING(kpi_vtable_IOAudioDevice);
NOTHING(kpi_vtable_IOAudioEngine);
NOTHING(kpi_vtable_OSMetaClass);

namespace {
using namespace malum::mt6893_audio;
constexpr double kNone = -999.0;

struct Player {
    std::vector<float> mix = std::vector<float>(2u * kRingFrames);
    std::string property;
    engine *e = nullptr;
    bool stalls = false, lost = true;
    uint32_t written = 0;
    double most[2] = {kNone, kNone}; /* at the speakers, at the headphones, since forget() */
    int first_sound = -1, ticks = 0;

    explicit Player(const char *args) {
        for (size_t i = 0; i < mix.size(); ++i)
            mix[i] = i / 2u % 48u < 24u ? 1.0f : -1.0f;
        uint8_t settings[mt6893_i2c::kTuningBytes];
        make_up(settings);
        property.assign(reinterpret_cast<const char *>(settings), sizeof(settings));
        fresh_audio(args, property);
        CHECK(hw::open());
        g_real = true;
        g_loud = hw::loud();
        g_headphones = hw::headphones_only();
        g_cap = 65536u;
        sim::g_slider_is_stuck = false;
        CHECK(g_engines.make(g_headphones));
        e = g_engines.begin();
        e->object = sim::object<void>(0);
        CHECK(engine_init_hardware(e->object, nullptr));
    }
    void plug(bool in) { model::g_jack.plug(in); }
    void forget() {
        most[0] = most[1] = kNone;
        first_sound = -1;
        ticks = 0;
    }
    void start() {
        CHECK(engine_start(e->object) == kIOReturnSuccess && e->real);
        lost = true;
        forget();
    }
    void stop() { CHECK(engine_stop(e->object) == kIOReturnSuccess); }
    void write() {
        if (stalls) return void(lost = true);
        const uint32_t at = engine_current_frame(e->object);
        if (lost) written = (at + kOffsetFrames) % kRingFrames;
        lost = false;
        const uint32_t until = (at + kOffsetFrames + 2048u) % kRingFrames;
        const stream_format f = format_of(2u);
        while ((until - written + kRingFrames) % kRingFrames != 0u) {
            uint32_t n = std::min<uint32_t>(
                {512u, (until - written + kRingFrames) % kRingFrames, kRingFrames - written});
            CHECK(engine_clip(e->object, mix.data(), e->ring, written, n,
                              reinterpret_cast<const _IOAudioStreamFormat *>(&f),
                              e->stream) == kIOReturnSuccess);
            written = (written + n) % kRingFrames;
        }
    }
    double now() const { /* the loudest that the next 10 ms bring */
        const uint32_t at = engine_current_frame(e->object), field = model::reg(model::kAfe + 0x10Cu) >> 16;
        int64_t top = 0;
        for (uint32_t i = 0; i < 2u * 480u; ++i)
            top = std::max<int64_t>(top, std::llabs(int64_t{e->ring[(2u * at + i) % (2u * kRingFrames)]}));
        const uint32_t step = model::g_pmic[0x260Cu] & 31u;
        return top == 0 || field == 0u || step == 31u
                   ? kNone
                   : 20 * std::log10(top / 0x1p31 * field / 65536.0) + 8.0 - step;
    }
    void look() {
        const double level = now();
        double &m = most[hw::headphones() ? 1 : 0];
        m = std::max(m, level);
        if (level > kNone && first_sound < 0) first_sound = ticks;
    }
    void step() {
        kpi_IOSleep(10u);
        ++ticks;
        tick(*e);
        CHECK(e->real);
        look();
        write();
        look();
    }
    void run(int n) {
        while (n-- > 0)
            step();
    }
};

#define NEAR(level, db)                                                                                      \
    do {                                                                                                     \
        if (std::abs((level) - (db)) > 0.6) std::printf("  %s is %.1f dB, not %.1f\n", #level, level, db);   \
        CHECK(std::abs((level) - (db)) <= 0.6);                                                              \
    } while (0)
constexpr double kQuiet = -37.4, kSpeakersStart = -19.9;
const char *const kLoudArgs = "malum_audio_loud=1";

/* 1: headphones, stop, unplug, louder for the speakers, and the next plug still gets the headphones' own level. */
void slider_without_sound() {
    for (const bool start_between : {false, true}) {
        Player p(kLoudArgs);
        p.plug(true);
        p.start();
        p.run(300);
        NEAR(p.most[1], kQuiet);
        p.stop();
        p.plug(false);
        (void)sim::slide(140);
        (void)sim::slide(176);
        if (start_between) {
            p.start();
            p.run(300);
            CHECK(p.most[1] == kNone); /* there it counts; more was too much before they had been heard */
            NEAR(p.most[0], -10.3);
            p.plug(true);
            p.forget();
            p.run(300);
        } else {
            p.plug(true);
            p.start();
            p.run(300);
        }
        NEAR(p.most[1], kQuiet);
        CHECK(sim::g_shown == 80);
        p.stop();
    }
    { /* the half second after a plug has gone out while it plays */
        Player p(kLoudArgs);
        p.plug(true);
        p.start();
        p.run(300);
        p.plug(false);
        for (int i = 0; i < 200; ++i) {
            p.run(1);
            if (i > 0) (void)sim::slide(std::min(176, sim::g_shown + 8));
        }
        p.plug(true);
        p.forget();
        p.run(300);
        NEAR(p.most[1], kQuiet);
        p.stop();
    }
}

/* 2: a finger is on the slider, or a key is held, while the plug goes in. */
void slider_during_the_plug() {
    for (const int32_t to : {120, 128, 150, 176})
        for (const int from : {0, 1, 20, 38, 45, 60, 100}) {
            Player p(kLoudArgs);
            p.start();
            p.run(300);
            p.plug(true);
            p.forget();
            for (int i = 0; i < 150; ++i) { /* 1.5 s */
                p.run(1);
                if (i >= from) (void)sim::slide(to - i % 2);
            }
            NEAR(p.most[1], kQuiet);
            p.stop();
        }
}

/* 3: the program stalls around the plug, for any time, and goes on. */
void stall_during_the_plug() {
    for (const int before : {0, 5, 30})
        for (int stall = 0; stall < 120; stall += 7) {
            Player p(kLoudArgs);
            p.start();
            (void)sim::slide(150);
            p.run(300);
            CHECK(p.most[0] > -20.5);
            p.stalls = true;
            p.run(before);
            p.plug(true);
            p.forget();
            p.run(stall);
            p.stalls = false;
            p.run(200);
            NEAR(p.most[1], kQuiet);
            p.stop();
        }
}

/* A clip is held up on another core while the plug goes in: what it wrote and what comes next stays silent or quiet. */
Player *g_player;
void clip_held_up() {
    for (const int held : {1, 10, 45, 80}) {
        Player p(kLoudArgs);
        p.start();
        p.run(300);
        g_player = &p;
        static int ticks;
        ticks = held;
        g_in_clip = [] {
            g_in_clip = nullptr;
            g_player->plug(true);
            g_player->forget();
            for (int i = 0; i < ticks; ++i) {
                kpi_IOSleep(10u);
                tick(*g_player->e);
                g_player->look();
            }
        };
        p.lost = true;
        p.write();
        p.look();
        CHECK(g_in_clip == nullptr);
        p.lost = true;
        p.run(200);
        NEAR(p.most[1], kQuiet);
        p.stop();
    }
}

/* 5: out and in again before the speakers have gone on, with the slider moved in between, and then one step quieter. Also after so many
 * changes that the speakers stay off, and when one answer of the jack is lost, which must not make a gap. */
void out_and_in_again() {
    for (const bool unsteady : {false, true})
        for (const int out : {3, 10, 20, 30, 45}) {
            Player p(kLoudArgs);
            p.start();
            p.run(300);
            for (int i = 0; unsteady && i < 9; ++i) {
                p.plug(true);
                p.run(40);
                p.plug(false);
                p.run(120);
            }
            if (!unsteady) CHECK(sim::slide(100));
            p.plug(true);
            p.run(300);
            p.forget();
            p.plug(false);
            p.run(unsteady ? 150 : 2); /* the speakers stay off, or the first looks */
            CHECK(hw::headphones());
            for (int i = 0; i < out; ++i) {
                (void)sim::slide(std::min(176, 120 + 4 * i));
                p.run(1);
            }
            CHECK(hw::headphones());
            p.plug(true);
            for (int i = 0; i < 200; ++i) {
                p.run(1);
                if (i > 0 && i < 20) (void)sim::slide(sim::g_shown - 6); /* a held key, quieter */
            }
            CHECK(p.most[1] <= kQuiet + 0.6);
            p.stop();
        }
    Player p(kLoudArgs);
    p.plug(true);
    p.start();
    p.run(300);
    CHECK(sim::slide(100));
    p.run(20);
    model::g_pmic_dead = true;
    p.run(1);
    model::g_pmic_dead = false;
    for (int i = 0; i < 100; ++i) {
        p.run(1);
        CHECK(p.now() > -31.0); /* no gap */
    }
    CHECK(sim::g_shown == 100);
    p.stop();
}

/* 6: a clip from before a stop is held up on another core, and does its last part (samples, gain, its number) in the middle of the next
 * start, after the ring was silenced. One thread cannot run that, so its writes are made here. */
template <class E> void clip_begins(E &e) {
    if constexpr (requires { e.clips_begun; }) ++e.clips_begun;
}
template <class E> void clip_ends(E &e, uint32_t turn, uint32_t gain) {
    e.gain = gain;
    if constexpr (requires { e.clipped; }) e.clipped = turn;
    if constexpr (requires { e.clips_ended; }) ++e.clips_ended;
}
template <class E> uint32_t turn_of(E &e) {
    if constexpr (requires { e.turn; }) return e.turn;
    return 0u;
}
uint32_t g_old_turn, g_old_gain;
void clip_across_a_start() {
    Player p(kLoudArgs);
    p.start();
    p.run(300);
    CHECK(sim::slide(176));
    p.run(100);
    g_player = &p;
    static std::vector<int32_t> held;
    held.assign(p.e->ring, p.e->ring + 2u * kRingFrames);
    g_old_turn = turn_of(*p.e);
    g_old_gain = p.e->gain;
    CHECK(g_old_gain > 20000u);
    clip_begins(*p.e);
    p.stop();
    p.plug(true);
    g_during_start = [] {
        g_during_start = nullptr;
        std::copy(held.begin(), held.end(), g_player->e->ring);
        clip_ends(*g_player->e, g_old_turn, g_old_gain);
    };
    p.start();
    CHECK(g_during_start == nullptr);
    p.look();
    p.run(300);
    NEAR(p.most[1], kQuiet);
    p.stop();
}

/* 7: a tick has begun when another thread stops the stream, and waits until that has faded out (12-29: with headphones, 65 ms). That is no
 * failure. Nor is it one if the next stream has begun by then, and that one goes on. */
void stop_during_a_tick() {
    for (const bool plugged : {false, true})
        for (const bool again : {false, true}) {
            Player p(kLoudArgs);
            p.plug(plugged);
            p.start();
            p.run(100);
            model::g_log.clear();
            g_player = &p;
            static bool starts;
            starts = again;
            g_in_tick = [] {
                g_player->stop();
                if (starts) g_player->start();
            };
            timer_fired(sim::object<OSObject>(0), p.e->timer);
            CHECK(g_in_tick == nullptr);
            CHECK(p.e->failures == 0u && !logged("off until the next start") && p.e->real == again);
            CHECK(sim::g_timeout == (again ? kTickMs : kRestMs)); /* the codec stays on for the next sound */
            if (!again) p.start();
            p.run(100);
            CHECK(p.e->failures == 0u && p.most[plugged ? 1 : 0] > -40.0 && p.most[plugged ? 0 : 1] == kNone);
            p.stop();
        }
}

/* 8: a real fault still ends the sound until the next start, once, and the log says what was wrong. */
void real_faults() {
    for (const int fault : {0, 1}) {
        Player p(kLoudArgs);
        p.start();
        p.run(100);
        model::g_log.clear();
        const uint32_t reg = fault == 0 ? 0x10Cu : 0x10u;
        if (fault == 0)
            model::reg(model::kAfe + reg) = 0x1234u << 16;
        else
            model::reg(model::kAfe + reg) &= ~0x10u; /* the stream stands still */
        for (int i = 0; i < 20; ++i) {
            kpi_IOSleep(10u);
            timer_fired(sim::object<OSObject>(0), p.e->timer);
        }
        CHECK(p.e->failures == 1u && !p.e->real && hw::headphones());
        CHECK(model::g_chip[7u << 16 | 0x58u << 8 | 1u] == 0u &&
              model::g_chip[7u << 16 | 0x5Au << 8 | 1u] == 0u);
        CHECK(logged("off until the next start"));
        CHECK(fault == 0 ? logged("the gain field is not as written: register 0x10c reads 0x12340000")
                         : logged("the stream stands still: register 0x"));
        CHECK(engine_stop(p.e->object) == kIOReturnSuccess);
    }
}

/* 12: what the chip's filter makes of the samples is no fault, at any volume and with the plug going in and out. */
using Mix = std::vector<float>;
Mix worst_mix() { /* 66 samples that all add up between the two in the middle, again and again */
    Mix mix(2u * kRingFrames);
    for (uint32_t i = 0; i < kRingFrames; ++i)
        mix[2u * i] = mix[2u * i + 1u] =
            static_cast<uint32_t>(std::fabs(i % 96u - 32.5)) % 2u == 0u ? 1.0f : -1.0f;
    return mix;
}
Mix music_mix() { /* a tone with beats of noise, a little over full scale: a finished recording */
    Mix mix(2u * kRingFrames);
    uint32_t x = 1u;
    for (uint32_t i = 0; i < kRingFrames; ++i) {
        x = x * 1664525u + 1013904223u;
        const double noise = static_cast<int32_t>(x) * 0x1p-31, beat = std::exp(-(i % 3072u) / 1500.0);
        const double v = 0.35 * std::sin(2 * M_PI * i / 96.0) + noise * beat;
        mix[2u * i] = mix[2u * i + 1u] = static_cast<float>(std::clamp(v, -0.98, 0.98));
    }
    return mix;
}
/* The largest after the gain, as a part of what the limit of the samples gives there. */
double after_the_gain(const Player &p) {
    const double field = model::reg(model::kAfe + 0x10Cu) >> 16, most = p.e->gain;
    return field == 0.0 || most < kSilence ? 0.0 : std::abs(model::after_gain()) / (most * field / 512.0);
}
double run_unevenly(Player &p,
                    int n) { /* a timer is never exact: so all places between the samples come up */
    double largest = 0.0;
    while (n-- > 0) {
        model::g_now_us += 7u;
        p.run(1); /* the sound must not end */
        if (p.now() > kNone) largest = std::max(largest, after_the_gain(p));
    }
    return largest;
}
void peaks_between_samples() {
    for (const bool music : {false, true})
        for (const char *args : {kLoudArgs, ""})
            for (const int32_t volume : {56, 88, 124, 152, 176}) {
                Player p(args);
                p.start();
                p.run(300);
                CHECK(sim::slide(volume));
                p.run(120); /* until nothing louder is in the ring or remembered */
                p.mix = music ? music_mix() : worst_mix();
                run_unevenly(p, 60);
                const double speakers = run_unevenly(p, 300);
                double headphones = 0.0;
                for (int i = 0; i < 2; ++i) {
                    p.plug(true);
                    run_unevenly(p, 100);
                    CHECK(hw::headphones());
                    headphones = std::max(headphones, run_unevenly(p, 300));
                    p.plug(false);
                    run_unevenly(p, 200);
                    CHECK(!hw::headphones());
                }
                /* It was really there: more than the 5 % that a low tone may have, and never more than the room. */
                for (const double part : {speakers, headphones})
                    CHECK(part > (music ? 1.2 : 3.2) && part < kRoomFilter / 100.0);
                CHECK(p.e->failures == 0u);
                p.stop();
            }
}

/* 13: a real fault ends the sound at the next look, whatever is played: samples that are too loud for the volume, and a gain field that does
 * nothing. */
void too_loud() {
    enum Fault { FullScale, Louder, StageOpen };
    for (const Fault fault : {FullScale, Louder, StageOpen})
        for (const bool plugged : {false, true})
            for (const int32_t volume : {56, 88, 124}) {
                /* Without the argument the headphones' field is 18 dB down; that is the one that has something to hold back. */
                if (fault == StageOpen && !plugged) continue;
                Player p(fault == StageOpen ? "" : kLoudArgs);
                p.plug(plugged);
                p.start();
                p.run(300);
                (void)sim::slide(volume);
                p.run(120);
                const uint32_t most = p.e->gain;
                CHECK(most != 0u && most < 32768u && p.e->failures == 0u);
                model::g_log.clear();
                if (fault == StageOpen)
                    model::g_gain_stage_open = true;
                else /* a tenth more is enough: before the gain there is no filter */
                    for (uint32_t i = 0; i < 2u * kRingFrames; ++i)
                        p.e->ring[i] =
                            static_cast<int32_t>(fault == FullScale ? 0x7FFFFF00u : (most << 15) / 10u * 11u);
                kpi_IOSleep(10u);
                tick(*p.e);
                model::g_gain_stage_open = false;
                CHECK(p.e->failures == 1u && !p.e->real && logged("louder than"));
                CHECK((model::reg(model::kAfe + 0x10u) & 0x10u) == 0u &&
                      model::reg(model::kAfe + 0x10Cu) == 0u);
                CHECK(model::g_chip[7u << 16 | 0x58u << 8 | 1u] == 0u &&
                      model::g_chip[7u << 16 | 0x5Au << 8 | 1u] == 0u);
                p.stop();
            }
    /* After the gain alone, with samples that are right: 3.4 times is the filter, 3.6 times is not. */
    for (const uint32_t level : {1000u, 10000u, 30000u})
        for (const uint32_t field : {8000u, 63311u})
            for (const int sign : {1, -1}) {
                const auto at = [&](double part) {
                    const auto out = static_cast<int32_t>(sign * part * level * field / 512.0);
                    Reading r = {};
                    r.left = level << 15;
                    r.right = 0u - r.left;
                    r.out = static_cast<uint32_t>(out) & 0xFFFFFFFu;
                    r.gain = field;
                    return r;
                };
                CHECK(!louder_than(at(3.4), level, kRoomFilter) && louder_than(at(3.6), level, kRoomFilter));
                CHECK(!louder_than(at(1.0), level) && louder_than(at(1.1), level)); /* a tone of a test */
                for (const bool left : {true, false}) {
                    Reading r = at(1.0);
                    (left ? r.left : r.right) = (level << 15) / 100u * 106u;
                    CHECK(louder_than(r, level, kRoomFilter));
                }
            }
}

/* The driver's thread stands still while the ring plays on: the safety layer's thread ends the sound, and the next start is as always. */
void nobody_looks() {
    Player p(kLoudArgs);
    const uint32_t &field = model::reg(model::kAfe + 0x10Cu);
    hw::check_alive(); /* nothing plays */
    p.start();
    p.run(300);
    CHECK(field != 0u && p.now() > kNone);
    for (int i = 0; i < 300; ++i) { /* no harm while it works */
        p.run(1);
        if (i % 100 == 0) hw::check_alive();
    }
    kpi_IOSleep(900u);
    hw::check_alive(); /* late, but not lost */
    CHECK(field != 0u && !logged("NOBODY LOOKS"));
    kpi_IOSleep(200u);
    hw::check_alive();
    CHECK(field == 0u && p.now() == kNone && logged("NOBODY LOOKS"));
    timer_fired(sim::object<OSObject>(0), p.e->timer); /* it goes on, and finds that */
    CHECK(p.e->failures == 1u && !p.e->real && logged("off until the next start"));
    p.stop();
    p.start();
    p.run(300);
    CHECK(field != 0u && p.now() > kNone);
    p.stop();
    model::g_log.clear();
    kpi_IOSleep(3000u);
    hw::check_alive(); /* stopped in order */
    CHECK(!logged("NOBODY LOOKS"));
    p.start();
    hw::check_alive(); /* before the first tick, long after the last one */
    CHECK(!logged("NOBODY LOOKS") && hw::alone_ms() == 1100u);
    p.stop();
}

/* A program that asks late still gets nothing from the time in which the microphone's supply comes up, and the driver notes
 * what the chip delivered after it. */
void microphone_start() {
    Player p("");
    engine &m = g_engines.first[1];
    std::vector<int32_t> ring(2u * kRingFrames);
    std::vector<uint32_t> out(kRingFrames);
    m.object = sim::object<void>(7);
    m.stream = sim::object<IOAudioStream>(2);
    m.ring = ring.data();
    m.real = m.active = true;
    kpi_IOSleep(900u);
    m.begun = model::g_now_us - 120000u; /* 120 ms, 5760 frames: the last 20 ms are sound */
    for (uint32_t i = 0; i < kRingFrames; ++i)
        ring[2u * i] = i < kMicrophoneSettleFrames ? INT32_MAX : 1000 << 8;
    const stream_format f = format_of(1u);
    const auto ask = [&](uint32_t first, uint32_t count) {
        return engine_convert_input(m.object, m.ring, out.data(), first, count,
                                    reinterpret_cast<const _IOAudioStreamFormat *>(&f), m.stream);
    };
    CHECK(ask(kMicrophoneSettleFrames - 480u, 960u) == kIOReturnSuccess);
    for (uint32_t i = 0; i < 960u; ++i)
        CHECK(out[i] == (i < 480u ? 0u : float_bits(4000 << 8)));
    CHECK(m.notes.clipped == 0u && m.notes.loudest == 1000u && m.peak == 4000u);
    ring[2u * 5000u] = INT32_MAX;
    CHECK(ask(4990u, 20u) == kIOReturnSuccess && m.notes.clipped == 1u && m.notes.longest == 1u &&
          m.notes.first_ms == 104u && m.notes.loudest == 8388607u);
    m.object = nullptr;
}

/* Both keep their own level, the user can change both, and a start is not cut off. */
void own_levels() {
    Player p(kLoudArgs);
    CHECK(sim::g_shown == 88 && !sim::slide(176) &&
          sim::g_shown == 139); /* a remembered volume before anything has been heard */
    p.start();
    p.run(15);
    CHECK(p.first_sound >= 0 && p.first_sound < 8); /* short sounds, too, come at once */
    p.run(25);
    NEAR(p.most[0], kSpeakersStart);
    p.run(260);
    NEAR(p.most[0], -10.3);
    CHECK(sim::slide(176));
    p.forget();
    p.run(20);
    NEAR(p.most[0], -3.3);
    p.plug(true);
    p.forget();
    p.run(1);
    CHECK(hw::headphones() && p.now() == kNone); /* from silence, */
    p.run(30);
    CHECK(p.most[1] == kNone);
    double last = kNone; /* and up without a peak */
    for (int i = 0; i < 270; ++i) {
        p.run(1);
        CHECK(p.now() >= last - 0.6 || p.now() == kNone);
        last = std::max(last, p.now());
    }
    NEAR(last, -28.4);      /* what macOS remembered, but no more */
    CHECK(sim::slide(110)); /* heard for two seconds: now louder is what the listener wants */
    p.forget();
    p.run(20);
    NEAR(p.most[1], -26.1);
    p.plug(false);
    p.run(200);
    CHECK(!hw::headphones() && sim::g_shown == 176);
    p.plug(true);
    p.forget();
    p.run(200);
    NEAR(p.most[1], -26.1); /* their own, kept */
    CHECK(sim::g_shown == 110);
    p.stop();
    CHECK(sim::slide(60)); /* without a stream, too */
    p.start();
    p.run(100);
    CHECK(sim::g_shown == 60);
    NEAR(p.most[1], -44.9);
    /* The slider could not be moved: louder from a wrong position is refused, quieter is not. */
    p.plug(false);
    p.run(200);
    CHECK(sim::slide(120));
    sim::g_slider_is_stuck = true;
    p.plug(true);
    p.forget();
    p.run(300);
    CHECK(sim::g_shown == 120 && !sim::slide(130) && !sim::slide(110));
    CHECK(sim::slide(50));
    p.run(20);
    NEAR(p.most[1], -44.9);
    p.stop();
    /* Short sounds with the slider moved between them: the headphones follow, from one stream to the next. */
    Player h(kLoudArgs);
    h.plug(true);
    for (int i = 0; i < 12; ++i) {
        h.start();
        h.run(40);
        h.stop();
    }
    NEAR(h.most[1], kQuiet);
    CHECK(sim::slide(100) && !sim::slide(176) && sim::g_shown == 104 && sim::slide(100));
    h.start();
    h.run(40);
    NEAR(h.most[1], -29.9);
    CHECK(sim::slide(150)); /* louder than ever while it plays */
    h.forget();
    h.run(250);
    NEAR(h.most[1], -11.1);
    h.stop();
    kpi_IOSleep(6000u);
    h.start();
    h.run(40);
    NEAR(h.most[1], -11.1);
    CHECK(sim::g_shown == 150);
    h.stop();
    /* The plug is out, and coreaudiod or a hand sets the speakers' volume while nothing plays; it is in again for the next sound. */
    h.plug(false);
    kpi_IOSleep(500u);
    (void)sim::slide(176);
    h.plug(true);
    h.start();
    h.run(100);
    CHECK(h.most[1] < -10.5);
    h.stop();
    /* Without the argument the headphones have 27 dB less, and start as loud. */
    Player q("");
    q.plug(true);
    q.start();
    q.run(300);
    NEAR(q.most[1], kQuiet);
}
} // namespace

int main(int count, char **names) {
    const std::string only = count > 1 ? names[1] : "";
    if (only.empty() || only == "1") slider_without_sound();
    if (only.empty() || only == "2") slider_during_the_plug();
    if (only.empty() || only == "3") stall_during_the_plug();
    if (only.empty() || only == "4") clip_held_up();
    if (only.empty() || only == "5") out_and_in_again();
    if (only.empty() || only == "6") clip_across_a_start();
    if (only.empty() || only == "7") stop_during_a_tick();
    if (only.empty() || only == "8") real_faults();
    if (only.empty() || only == "9") own_levels();
    if (only.empty() || only == "10") microphone_start();
    if (only.empty() || only == "11") nobody_looks();
    if (only.empty() || only == "12") peaks_between_samples();
    if (only.empty() || only == "13") too_loud();
    if (g_failures == 0) std::puts("mt6893 audio driver: ok");
    return g_failures != 0;
}

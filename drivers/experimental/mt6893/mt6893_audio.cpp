// SPDX-License-Identifier: MIT
/* Audio of the MT6893 (Retroid Pocket 4 Pro) for CoreAudio: an IOAudioDevice with two engines, the speakers and the
 * microphone. They are separate so that playing music does not switch the microphone on.
 *
 * With the boot argument malum_audio=1 they are the device's own (mt6893_audio_hw.hpp). With malum_audio_sim=1 both are a
 * simulation: the position comes from the system clock, output ends in memory and the microphone hears a sine. Without
 * either nothing here runs. The IOAudioFamily part follows Malum's
 * drivers/bcm2712/hdmi_audio_engine.cpp (MIT). */

#include <stddef.h>
#include <stdint.h>

#include "mt6893_audio_front.hpp"
#include "mt6893_audio_hw.hpp"
#include "mt6893_audio_policy.hpp"
#include "mt6893_audio_test.hpp"
#include "vma2_kpi.hpp"

/* Not exported: build_mt6893_kext.py finds them in thread_policy_set(). */
extern "C" uint32_t kpi_max_rt_quantum, kpi_min_rt_quantum;

namespace malum::mt6893_audio {
namespace {

inline constexpr uint32_t kDeviceBytes = 0xE0u, kEngineBytes = 0x118u, kStreamBytes = 0x150u; /* macOS 27 */
inline constexpr IOReturn kNoResources = static_cast<IOReturn>(0xE00002BEu);
constexpr IOReturn kNotPermitted = static_cast<IOReturn>(0xE00002E2u);
inline constexpr uint32_t kUsageOutput = 0x6F757470u;      /* 'outp' */
inline constexpr uint32_t kTransportBuiltIn = 0x626C746Eu; /* 'bltn' */
inline constexpr IOOptionBits kPhysicallyContiguous = 0x10u;
inline constexpr uint32_t kMutedBit = 1u << 31;

/* As IOAudioTypes.h has them; the KPI header only declares the names. */
struct sample_rate {
    uint32_t whole, fraction;
};
struct stream_format {
    uint32_t channels, sample_format, representation;
    uint8_t bit_depth, bit_width, alignment, byte_order, mixable, pad[3];
    uint32_t driver_tag;
};
static_assert(sizeof(stream_format) == 24u);

constexpr stream_format format_of(uint32_t channels) noexcept {
    return {channels,
            0x6C70636Du /* 'lpcm' */,
            0x73696E74u /* 'sint' */,
            kSampleBits,
            32u,
            1u /* high */,
            1u /* little endian */,
            1u,
            {},
            0u};
}

struct engine {
    const char *name;
    uint32_t channels;
    uint32_t terminal; /* USB terminal type */
    bool input;

    void *object = nullptr;
    IOAudioStream *stream = nullptr;
    IOBufferMemoryDescriptor *ring_memory = nullptr;
    int32_t *ring = nullptr;
    IOTimerEventSource *timer = nullptr;

    bool active = false; /* atomic */
    uint64_t begun = 0u; /* Mach time of frame 0 */
    uint64_t loops = 0u; /* atomic: loops reported to IOAudioFamily */
    uint64_t last_stamp = 0u;
    uint64_t simulated = 0u; /* atomic, input: frames the simulation has written */

    /* On the real hardware. Without it, or after it has failed, the system clock keeps the time. */
    bool real = false; /* atomic: the hardware uses this ring */
    uint64_t phys = 0u;
    uint32_t cleared = 0u; /* the ring is silent up to here */
    uint32_t seen = 0u;    /* atomic: position at the last tick */
    uint32_t failures = 0u;
    LoopClock clock{};

    /* Output. The volume word is written on the work loop and read by the thread that mixes. */
    uint32_t volume = 0u;              /* atomic: the wanted gain, and kMutedBit */
    IOAudioControl *control = nullptr; /* retained by the engine */
    Volumes volumes{};                 /* work loop only; not with malum_audio_jack=3 */
    /* Counts the changes of the output. A clip that sees a new number starts from silence, and nothing is heard before one has. */
    uint32_t turn = 0u, clipped = 0u;            /* atomic */
    uint32_t clips_begun = 0u, clips_ended = 0u; /* atomic */
    bool plugged = false;                        /* at the last tick. Work loop only, as volumes */
    uint32_t gain = 0u;                          /* where the ramp is */
    uint64_t rng = 0u;
    HighPass filter[2] = {};
    AverageLimit average{};
    Loudest loudest{};

    uint32_t chip[3] =
        {}; /* the loudest at the front end's monitors since the last publish(): left, right, left after the gain */
    uint32_t starts = 0u, calls = 0u, peak = 0u, bad = 0u;
    uint64_t frames = 0u;
    MicrophoneNotes notes{}; /* input: of the last stream. Written by the thread that reads, printed as they are */
};

/* On the heap, for the kext's static data has little room. Never given back. */
struct engines {
    engine *first = nullptr;
    engine *begin() const noexcept { return first; }
    engine *end() const noexcept { return first ? first + 2 : nullptr; }
    bool make(bool headphones) noexcept {
        auto *made = static_cast<engine *>(kpi_IOMallocData(2u * sizeof(engine)));
        if (!made) return false;
        made[0] = {.name = headphones ? "Headphones" : "Speakers",
                   .channels = 2u,
                   .terminal = headphones ? 0x0302u : 0x0301u,
                   .input = false};
        made[1] = {.name = "Microphone", .channels = 1u, .terminal = 0x0201u, .input = true};
        first = made;
        return true;
    }
};
engines g_engines = {};
void *g_device = nullptr;
uint32_t g_cap = 0u;
bool g_headphones = false; /* and nothing else, malum_audio_jack=3 */
bool g_loud = false;       /* as loud as in Android, malum_audio_loud=1 */
bool g_real = false;       /* malum_audio=1 */
uint32_t g_stall_ms = 0u;  /* malum_audio_stall: a test, stands still for so long in the 8th loop */
bool g_sim_plug = false;   /* malum_audio_sim=2: headphones come and go every 10 s */
constexpr uint32_t kRestMs = 5000u;
constexpr uint32_t kFrameBytes = 8u; /* of the hardware: two channels, also for the one microphone */
CustomMetaClass g_device_meta = {}, g_engine_meta = {};
uint64_t *g_device_vtable = nullptr, *g_engine_vtable = nullptr;

const Range &range() noexcept {
    return !g_headphones ? kSpeakers : g_loud ? kHeadphonesLoud : kHeadphones;
}

engine *engine_for(const void *self) noexcept {
    for (engine &e : g_engines)
        if (self && e.object == self) return &e;
    return nullptr;
}

hw::Stream stream_of(const engine &e) noexcept {
    return e.input ? hw::Stream::Microphone : hw::Stream::Speakers;
}
uint32_t ring_channels(const engine &e) noexcept {
    return g_real ? kFrameBytes / sizeof(int32_t) : e.channels;
}

const OSObject *object(const void *p) noexcept {
    return static_cast<const OSObject *>(p);
}

/* The simulated hardware. */

uint64_t frames_since_start(const engine &e, uint64_t now) noexcept {
    uint64_t ns = 0u;
    if (now > e.begun) kpi_absolutetime_to_nanoseconds(now - e.begun, &ns);
    return calc::expected_frames(ns, kRateHz);
}

uint64_t time_of_frame(const engine &e, uint64_t frame) noexcept {
    uint64_t ticks = 0u;
    kpi_nanoseconds_to_absolutetime(calc::frames_to_nanoseconds(frame, kRateHz), &ticks);
    return e.begun + ticks;
}

/* The microphone's samples up to three ticks ahead. Both the tick and a reader call it, so that a late tick does not
 * leave the reader with old samples, as DMA would not either. A frame always gets the same sample, so two at once do
 * no harm. */
void simulate_input(engine &e, uint64_t frames) noexcept {
    const uint64_t end = frames + 3u * kTickMs * kRateHz / 1000u;
    uint64_t at = __atomic_load_n(&e.simulated, __ATOMIC_ACQUIRE);
    if (at >= end) return;
    if (end - at > kRingFrames) at = end - kRingFrames;
    for (; at < end; ++at)
        e.ring[at % kRingFrames] = tone(at);
    __atomic_store_n(&e.simulated, end, __ATOMIC_RELEASE);
}

/* The engines. */

/* For tests: ioreg -r -c MalumMT6893AudioEngine -l */
void publish(engine &e) noexcept {
    const auto put = [&e](const char *key, uint64_t v) noexcept {
        (void)kpi_IORegistryEntry_setPropU64(e.object, key, v, 64u);
    };
    put("MalumAudioStarts", e.starts);
    put("MalumAudioLoops", __atomic_load_n(&e.loops, __ATOMIC_RELAXED));
    put("MalumAudioCalls", __atomic_load_n(&e.calls, __ATOMIC_RELAXED));
    put("MalumAudioFrames", __atomic_load_n(&e.frames, __ATOMIC_RELAXED));
    put("MalumAudioPeak", __atomic_load_n(&e.peak, __ATOMIC_RELAXED));
    put("MalumAudioReal", __atomic_load_n(&e.real, __ATOMIC_RELAXED));
    put("MalumAudioFailures", e.failures);
    put("MalumAudioBadCalls", __atomic_load_n(&e.bad, __ATOMIC_RELAXED));
    if (e.input) {
        put("MalumAudioRawPeak", __atomic_load_n(&e.notes.loudest, __ATOMIC_RELAXED));
        put("MalumAudioRawJump", __atomic_load_n(&e.notes.jump, __ATOMIC_RELAXED));
        put("MalumAudioClipped", __atomic_load_n(&e.notes.clipped, __ATOMIC_RELAXED));
        put("MalumAudioClippedRows", __atomic_load_n(&e.notes.rows, __ATOMIC_RELAXED));
        put("MalumAudioClippedLongest", __atomic_load_n(&e.notes.longest, __ATOMIC_RELAXED));
        put("MalumAudioClippedFirstMs", __atomic_load_n(&e.notes.first_ms, __ATOMIC_RELAXED));
        put("MalumAudioClippedLastMs", __atomic_load_n(&e.notes.last_ms, __ATOMIC_RELAXED));
    }
    if (!e.input) put("MalumAudioVolumeWord", __atomic_load_n(&e.volume, __ATOMIC_RELAXED));
    if (e.input || !g_real) return;
    put("MalumAudioAloneMs", hw::alone_ms());
    put("MalumAudioHeadphones", e.real && hw::headphones());
    put("MalumAudioPlug", static_cast<uint32_t>(hw::plug())); /* 0 empty, 1 plugged, 2 not clear */
    constexpr const char *kChip[3] = {"MalumAudioChipLeft", "MalumAudioChipRight", "MalumAudioChipOut"};
    for (uint32_t i = 0u; i < 3u; ++i) {
        put(kChip[i], e.chip[i]);
        e.chip[i] = 0u;
    }
}

/* On the work loop. */
void set_gain(engine &e) noexcept {
    const uint32_t muted = __atomic_load_n(&e.volume, __ATOMIC_RELAXED) & kMutedBit;
    __atomic_store_n(&e.volume, e.volumes.gain() | muted, __ATOMIC_SEQ_CST);
}
/* The control shows the position of the output in use, and only a louder one than that is a wish to hear it louder. */
void show_volume(engine &e, bool headphones, bool changed) noexcept {
    e.volumes.use(headphones, changed);
    const uint32_t value = e.volumes.position();
    set_gain(e);
    bool shown = false;
    if (OSObject *number = e.control ? kpi_OSNumber_withNumber(value, 32u) : nullptr) {
        (void)kpi_IOAudioControl_hardwareValueChanged(e.control, number); /* does not call volume_changed() */
        kpi_OSObject_release(number);
        shown = kpi_IOAudioControl_getIntValue(e.control) == static_cast<int32_t>(value);
    }
    e.volumes.shown(shown);
    klog("[MT6893-AUDIO] volume %u of %u for the %s%s\n", value, range().steps,
         headphones ? "headphones" : "speakers", shown ? "" : ", but the slider does not show it");
}
bool plugged_now() noexcept {
    return !g_real || hw::plug() == jack::State::Plugged;
}
/* At every start and when the sound goes to the other output. */
void use_output(engine &e, bool headphones) noexcept {
    if (e.input || g_headphones) return;
    show_volume(e, headphones, false);
    e.plugged = headphones && plugged_now();
    __atomic_store_n(&e.turn, e.turn + 1u, __ATOMIC_SEQ_CST); /* after the volume */
}
void watch_output(engine &e, bool headphones, bool sounds) noexcept {
    if (e.input || g_headphones) return;
    if (headphones != e.volumes.headphones()) return use_output(e, headphones);
    /* Out and in again, too quickly for the speakers, or a moment in which the jack was not clear: the slider may have been moved for
     * them. The sound goes on. */
    const bool before = e.plugged;
    e.plugged = headphones && plugged_now();
    if (e.plugged && !before) show_volume(e, true, true);
    if (__atomic_load_n(&e.clipped, __ATOMIC_ACQUIRE) !=
        e.turn) { /* the ring may still hold the other one's sound */
        if (g_real) hw::stay_quiet();
    } else if (sounds && (!headphones || e.plugged)) {
        e.volumes.sounds();
        set_gain(e); /* it rises after the first sound */
    }
}

/* The real hardware. */

void silence(engine &e, uint32_t first, uint32_t count) noexcept {
    int32_t *at = e.ring + first * ring_channels(e);
    mem_zero(at, count * ring_channels(e) * sizeof(int32_t));
    if (g_real) cpu_cache_clean_inv(at, count * kFrameBytes);
}

uint64_t nanoseconds(uint64_t ticks) noexcept {
    uint64_t ns = 0u;
    kpi_absolutetime_to_nanoseconds(ticks, &ns);
    return ns;
}

/* The hardware is off; go on by the clock, so that programs do not hang. Position 0 of the loop to come is now. */
void keep_time_without(engine &e) noexcept {
    ++e.failures;
    uint64_t ticks = 0u;
    kpi_nanoseconds_to_absolutetime(calc::frames_to_nanoseconds(e.loops * kRingFrames + e.seen, kRateHz),
                                    &ticks);
    const uint64_t now = kpi_mach_absolute_time();
    e.begun = now > ticks ? now - ticks : 0u;
    __atomic_store_n(&e.real, false, __ATOMIC_RELEASE);
    if (e.input) silence(e, 0u, kRingFrames);
    klog("[MT6893-AUDIO] %s: failed at %u of %u frames, off until the next start\n", e.name, e.seen,
         kRingFrames);
}

/* What passes the chip, in 24 bits. Samples above the volume's gain cannot come from this driver, nor more after the gain field than the
 * chip's filter makes of them: then the sound ends. */
bool watch_chip(engine &e) noexcept {
    Reading r = {};
    const uint32_t most = e.loudest.tick();
    if (!hw::monitors(r)) return true; /* the tick says why */
    const int32_t now[3] = {static_cast<int32_t>(r.left) >> 8, static_cast<int32_t>(r.right) >> 8,
                            static_cast<int32_t>(r.out << 4) >> 4};
    for (uint32_t i = 0u; i < 3u; ++i) {
        const uint32_t size = static_cast<uint32_t>(now[i] < 0 ? -now[i] : now[i]);
        if (size > e.chip[i]) e.chip[i] = size;
    }
    if (!louder_than(r, most, kRoomFilter)) return true;
    klog("[MT6893-AUDIO] louder than %u: %x %x %x\n", most, r.left, r.right, r.out);
    hw::stop(stream_of(e));
    keep_time_without(e);
    return false;
}

void tick_real(engine &e) noexcept {
    if (g_stall_ms != 0u && !e.input && e.loops == 8u) {
        klog("[MT6893-AUDIO] TEST: standing still for %u ms\n", g_stall_ms);
        const uint32_t ms = g_stall_ms;
        g_stall_ms = 0u;
        kpi_IOSleep(ms);
    }
    uint32_t bytes = 0u;
    const uint32_t start = __atomic_load_n(&e.starts, __ATOMIC_ACQUIRE);
    const uint64_t now = kpi_mach_absolute_time();
    const bool known = hw::position(stream_of(e), bytes);
    if (known) {
        const uint32_t at = bytes / kFrameBytes, before = e.seen;
        if (!e.input)
            e.cleared = clear_played(
                e.cleared, at, [&e](uint32_t first, uint32_t count) noexcept { silence(e, first, count); });
        if (at < before) {
            uint64_t stamp = 0u;
            const uint64_t ns = e.clock.next(nanoseconds(now) - calc::frames_to_nanoseconds(at, kRateHz));
            kpi_nanoseconds_to_absolutetime(ns, &stamp);
            stamp = calc::clamp_wrap_timestamp(e.last_stamp, now, stamp);
            e.last_stamp = stamp;
            kpi_IOAudioEngine_takeTimeStamp(e.object, true, &stamp);
            __atomic_store_n(&e.loops, e.loops + 1u, __ATOMIC_RELEASE);
        }
        __atomic_store_n(&e.seen, at, __ATOMIC_RELEASE);
        if (at < before && e.loops % 4u == 0u) publish(e);
    }
    if (!e.input && !watch_chip(e)) return;
    /* A stop fades the sound out, about 60 ms, and this waits for it. Then nothing has failed: engine_stop() has done it all. */
    bool stopped = false;
    if (!hw::tick(stream_of(e), &stopped)) {
        if (!stopped ||
            (__atomic_load_n(&e.active, __ATOMIC_ACQUIRE) &&
             __atomic_load_n(&e.starts, __ATOMIC_ACQUIRE) == start)) /* a halt, not a new stream */
            keep_time_without(e);
    } else if (!e.input)
        watch_output(e, hw::headphones(), hw::audible());
}

/* Report the loops that have ended since the last tick. */
void tick(engine &e) noexcept {
    if (e.real) return tick_real(e);
    const uint64_t now = kpi_mach_absolute_time(), frames = frames_since_start(e, now);
    if (e.input && !g_real) simulate_input(e, frames);
    if (!e.input && !g_real)
        watch_output(e, g_sim_plug && nanoseconds(now) / 10000000000ull % 2u != 0u,
                     __atomic_load_n(&e.peak, __ATOMIC_RELAXED) != 0u);
    while (e.loops < frames / kRingFrames) {
        uint64_t stamp =
            calc::clamp_wrap_timestamp(e.last_stamp, now, time_of_frame(e, (e.loops + 1u) * kRingFrames));
        e.last_stamp = stamp;
        kpi_IOAudioEngine_takeTimeStamp(e.object, true, &stamp);
        __atomic_store_n(&e.loops, e.loops + 1u, __ATOMIC_RELEASE);
        if (e.loops % 4u == 0u) publish(e); /* once a second */
    }
}

void timer_fired(OSObject *owner, IOTimerEventSource *timer) noexcept {
    engine *e = engine_for(owner);
    if (!e) return;
    if (!__atomic_load_n(&e->active, __ATOMIC_ACQUIRE)) { /* only ever fires then to power the codec down */
        if (g_real && !e->input) hw::rest();
        return;
    }
    tick(*e);
    /* Stopped meanwhile: the timer is then for hw::rest(), much later. */
    if (__atomic_load_n(&e->active, __ATOMIC_ACQUIRE))
        (void)kpi_IOTimerEventSource_setTimeoutMS(timer, kTickMs);
}

IOReturn need_timer(engine &e) noexcept {
    if (e.timer) return kIOReturnSuccess;
    IOWorkLoop *loop = kpi_IOAudioEngine_getWorkLoop(e.object);
    if (!loop) return kNoResources;
    IOTimerEventSource *timer = kpi_IOTimerEventSource_create(0xFFu /* work loop priority */,
                                                              static_cast<OSObject *>(e.object), timer_fired);
    if (!timer) return kIOReturnNoMemory;
    if (kpi_IOWorkLoop_addEventSource(loop, reinterpret_cast<IOEventSource *>(timer)) != kIOReturnSuccess) {
        kpi_OSObject_release(object(timer));
        return kNoResources;
    }
    e.timer = timer;
    return kIOReturnSuccess;
}

void drop_timer(engine &e) noexcept {
    if (!e.timer) return;
    kpi_IOTimerEventSource_cancelTimeout(e.timer);
    if (IOWorkLoop *loop = kpi_IOAudioEngine_getWorkLoop(e.object))
        kpi_IOWorkLoop_removeEventSource(loop, reinterpret_cast<IOEventSource *>(e.timer));
    kpi_OSObject_release(object(e.timer));
    e.timer = nullptr;
}

IOReturn engine_start(void *self) noexcept {
    engine *e = engine_for(self);
    if (!e) return kIOReturnError;
    if (e->active) return kIOReturnBusy;
    if (const IOReturn rc = need_timer(*e); rc != kIOReturnSuccess) return rc;
    /* A clip from before the last stop may still be held up on another core, and write its samples after this. */
    const uint32_t ended = __atomic_load_n(&e->clips_ended, __ATOMIC_SEQ_CST);
    const uint32_t begun = __atomic_load_n(&e->clips_begun, __ATOMIC_SEQ_CST);
    silence(*e, 0u, kRingFrames);
    e->gain = 0u; /* every start fades in */
    for (HighPass &f : e->filter)
        f.reset();
    e->average.reset();
    e->notes = {};
    e->cleared = e->seen = 0u;
    if (g_real) {
        kpi_IOTimerEventSource_cancelTimeout(e->timer);
        const bool runs = hw::start(stream_of(*e), e->phys, kRingFrames * kFrameBytes);
        if (!runs) ++e->failures;
        __atomic_store_n(&e->real, runs, __ATOMIC_RELEASE);
    }
    if (e->real || !g_real) use_output(*e, g_real && hw::headphones());
    if (ended == begun && __atomic_load_n(&e->clips_begun, __ATOMIC_SEQ_CST) == begun)
        __atomic_store_n(&e->clipped, e->turn,
                         __ATOMIC_RELEASE); /* the ring is silent, and so is the start of the ramp */
    else if (g_real && !e->input)
        hw::stay_quiet(); /* until a clip with the new number has come */
    e->simulated = 0u;
    __atomic_store_n(&e->loops, 0u, __ATOMIC_RELEASE);
    if (e->input && !g_real) simulate_input(*e, 0u);
    e->begun = e->last_stamp = kpi_mach_absolute_time();
    if (uint32_t bytes = 0u;
        e->real && hw::position(stream_of(*e), bytes)) { /* it has been running for some milliseconds */
        uint64_t ticks = 0u;
        kpi_nanoseconds_to_absolutetime(calc::frames_to_nanoseconds(bytes / kFrameBytes, kRateHz), &ticks);
        e->begun = e->last_stamp = e->begun - ticks;
        e->cleared = e->seen = bytes / kFrameBytes;
        e->clock.begin(nanoseconds(e->begun));
    }
    uint64_t stamp = e->begun;
    kpi_IOAudioEngine_takeTimeStamp(self, false, &stamp);
    __atomic_store_n(&e->starts, e->starts + 1u, __ATOMIC_RELEASE);
    __atomic_store_n(&e->active, true, __ATOMIC_RELEASE);
    const IOReturn rc = kpi_IOTimerEventSource_setTimeoutMS(e->timer, kTickMs);
    if (rc != kIOReturnSuccess) __atomic_store_n(&e->active, false, __ATOMIC_RELEASE);
    publish(*e);
    return rc;
}

IOReturn engine_stop(void *self) noexcept {
    engine *e = engine_for(self);
    if (!e) return kIOReturnError;
    __atomic_store_n(&e->active, false, __ATOMIC_RELEASE);
    if (e->timer) kpi_IOTimerEventSource_cancelTimeout(e->timer);
    if (g_real) {
        __atomic_store_n(&e->real, false, __ATOMIC_RELEASE);
        hw::stop(stream_of(*e));
        if (e->timer && !e->input) (void)kpi_IOTimerEventSource_setTimeoutMS(e->timer, kRestMs);
    }
    publish(*e);
    return kIOReturnSuccess;
}

uint32_t engine_current_frame(void *self) noexcept {
    const engine *e = engine_for(self);
    if (!e || !__atomic_load_n(&e->active, __ATOMIC_ACQUIRE)) return 0u;
    if (__atomic_load_n(&e->real, __ATOMIC_ACQUIRE)) {
        const uint32_t seen = __atomic_load_n(&e->seen, __ATOMIC_ACQUIRE);
        uint32_t bytes = 0u;
        if (!hw::position(stream_of(*e), bytes)) return seen;
        const uint32_t at = bytes / kFrameBytes;
        return at < seen ? kRingFrames - 1u : at; /* the tick has not reported the wrap yet */
    }
    const uint64_t loops = __atomic_load_n(&e->loops, __ATOMIC_ACQUIRE);
    return frame_in_loop(frames_since_start(*e, kpi_mach_absolute_time()), loops);
}

bool engine_hi_res(void *) noexcept {
    return false;
}

/* CoreAudio's range must lie in the ring and have the one format there is. */
bool valid(engine &e, const void *from, const void *to, uint32_t first, uint32_t count,
           const _IOAudioStreamFormat *format, const IOAudioStream *stream) noexcept {
    const auto *f = reinterpret_cast<const stream_format *>(format);
    const bool good = from && to && f && stream == e.stream && first < kRingFrames &&
                      count <= kRingFrames - first && f->channels == e.channels &&
                      f->bit_depth == kSampleBits && f->bit_width == 32u;
    if (!good) __atomic_fetch_add(&e.bad, 1u, __ATOMIC_RELAXED);
    return good;
}

void count(engine &e, uint32_t frames, uint32_t peak) noexcept {
    __atomic_fetch_add(&e.calls, 1u, __ATOMIC_RELAXED);
    __atomic_fetch_add(&e.frames, frames, __ATOMIC_RELAXED);
    if (peak > __atomic_load_n(&e.peak, __ATOMIC_RELAXED)) __atomic_store_n(&e.peak, peak, __ATOMIC_RELAXED);
}

IOReturn engine_clip(void *self, const void *mix, void *ring, uint32_t first, uint32_t frames,
                     const _IOAudioStreamFormat *format, IOAudioStream *stream) noexcept {
    engine *e = engine_for(self);
    if (!e || e->input) return kIOReturnError;
    if (!valid(*e, mix, ring, first, frames, format, stream) || ring != e->ring) return kIOReturnBadArgument;
    __atomic_fetch_add(&e->clips_begun, 1u, __ATOMIC_SEQ_CST);
    const uint32_t turn = __atomic_load_n(&e->turn, __ATOMIC_SEQ_CST); /* before the volume */
    if (turn != __atomic_load_n(&e->clipped, __ATOMIC_RELAXED)) e->gain = 0u;
    const uint32_t volume = __atomic_load_n(&e->volume, __ATOMIC_ACQUIRE);
    const bool all =
        g_headphones ||
        (g_real && hw::headphones()); /* they can play the low tones, too, and need no care for their heat */
    const uint32_t factor = all ? AverageLimit::kFull : e->average.factor();
    const uint32_t wanted =
        volume & kMutedBit ? 0u : static_cast<uint32_t>(static_cast<uint64_t>(volume) * factor >> 16);
    const uint32_t from = e->gain, to = next_gain(from, wanted, frames, range().top),
                   most = from > to ? from : to;
    e->loudest.raise(most);
    uint64_t squares = 0u;
    uint32_t peak = 0u;
    int32_t *out = e->ring + first * e->channels;
    (void)calc::convert_mix(static_cast<const calc::mix_word *>(mix) + first * e->channels, frames,
                            e->channels, kSampleBits, from, to, frames, e->rng,
                            [&](uint32_t, const int32_t *in) noexcept {
                                for (uint32_t c = 0u; c < e->channels; ++c) {
                                    const int32_t high = e->filter[c].step(in[c]);
                                    const int32_t s = limit_sample(all ? in[c] : high, most);
                                    squares += static_cast<uint64_t>(static_cast<int64_t>(s) * s);
                                    const uint32_t size = static_cast<uint32_t>(s < 0 ? -s : s);
                                    if (size > peak) peak = size;
                                    *out++ = s * (1 << (32u - kSampleBits));
                                }
                            });
    if (g_real) cpu_cache_clean_inv(e->ring + first * e->channels, frames * kFrameBytes);
    if (!all) e->average.add(squares, frames * e->channels, frames, g_cap);
    e->gain = to;
    __atomic_store_n(&e->clipped, turn, __ATOMIC_RELEASE); /* its samples are in the ring */
    __atomic_fetch_add(&e->clips_ended, 1u, __ATOMIC_SEQ_CST);
    count(*e, frames, peak);
    return kIOReturnSuccess;
}

/* The destination starts with the first frame asked for, unlike the mix buffer above. */
IOReturn engine_convert_input(void *self, const void *ring, void *out, uint32_t first, uint32_t frames,
                              const _IOAudioStreamFormat *format, IOAudioStream *stream) noexcept {
    engine *e = engine_for(self);
    if (!e || !e->input) return kIOReturnError;
    if (!valid(*e, ring, out, first, frames, format, stream) || ring != e->ring) return kIOReturnBadArgument;
    const uint32_t step = ring_channels(*e);
    const uint64_t age = frames_since_start(*e, kpi_mach_absolute_time());
    const int32_t *from = e->ring + first * step;
    if (!g_real)
        simulate_input(*e, age);
    else /* the hardware has written behind the cache's back. Nobody else writes here, so nothing can be written back. */
        cpu_cache_clean_inv(const_cast<int32_t *>(from), frames * kFrameBytes);
    auto *to = static_cast<calc::mix_word *>(out);
    uint32_t peak = 0u;
    for (uint32_t i = 0u; i < frames; ++i) {
        uint64_t frame = 0u;
        const bool sound = !g_real || settled(age, first + i);
        if (g_real && sound && recorded_at(age, first + i, frame)) e->notes.add(from[i * step], frame);
        const int32_t s = !g_real ? from[i] : sound ? louder(from[i * step]) : 0;
        const uint32_t size = static_cast<uint32_t>((s < 0 ? -(s + 1) : s) >> (32u - kSampleBits));
        if (size > peak) peak = size;
        to[i] = float_bits(s);
    }
    count(*e, frames, peak);
    return kIOReturnSuccess;
}

/* One format and one rate: everything else has been refused by IOAudioFamily. */
IOReturn engine_format(void *self, IOAudioStream *, const _IOAudioStreamFormat *format,
                       const _IOAudioSampleRate *rate) noexcept {
    const engine *e = engine_for(self);
    const auto *f = reinterpret_cast<const stream_format *>(format);
    const auto *r = reinterpret_cast<const sample_rate *>(rate);
    const bool same = e && (!f || (f->channels == e->channels && f->bit_depth == kSampleBits)) &&
                      (!r || (r->whole == kRateHz && r->fraction == 0u));
    return same ? kIOReturnSuccess : kIOReturnUnsupported;
}

IOReturn engine_format_extended(void *self, IOAudioStream *stream, const _IOAudioStreamFormat *format,
                                const void *, const _IOAudioSampleRate *rate) noexcept {
    return engine_format(self, stream, format, rate);
}

IOReturn volume_changed(OSObject *target, IOAudioControl *, int32_t, int32_t value) noexcept {
    engine *e = engine_for(target);
    if (!e || value < 0 || value > static_cast<int32_t>(range().steps)) return kIOReturnBadArgument;
    const uint32_t muted = __atomic_load_n(&e->volume, __ATOMIC_RELAXED) & kMutedBit;
    uint32_t gain = output_gain(range(), value, false, g_cap);
    bool good = false;
    if (g_headphones) {
        good = allowed(range(), gain, __atomic_load_n(&e->peak, __ATOMIC_RELAXED) != 0u);
    } else {
        const bool runs = __atomic_load_n(&e->active, __ATOMIC_ACQUIRE) &&
                          (!g_real || __atomic_load_n(&e->real, __ATOMIC_ACQUIRE));
        const bool sure = runs && (!g_real || (e->volumes.headphones()
                                                   ? hw::headphones() && hw::plug() == jack::State::Plugged
                                                   : !hw::headphones()));
        const uint32_t v = static_cast<uint32_t>(value);
        if (runs) {
            good = e->volumes.take(v, sure);
        } else {
            const jack::State now = g_real ? hw::glance_at_jack() : jack::State::Unknown;
            good = e->volumes.take_idle(v, now == jack::State::Empty     ? Volumes::Jack::Empty
                                           : now == jack::State::Plugged ? Volumes::Jack::Plugged
                                                                         : Volumes::Jack::Unclear);
        }
        gain = e->volumes.gain();
        if (!good) show_volume(*e, e->volumes.headphones(), false); /* what it is instead */
    }
    if (!good) {
        klog("[MT6893-AUDIO] volume %d refused, too loud for now\n", value);
        return kNotPermitted; /* the control keeps its value, and macOS shows that */
    }
    __atomic_store_n(&e->volume, gain | muted, __ATOMIC_RELEASE);
    publish(*e);
    return kIOReturnSuccess;
}

IOReturn mute_changed(OSObject *target, IOAudioControl *, int32_t, int32_t value) noexcept {
    engine *e = engine_for(target);
    if (!e) return kIOReturnBadArgument;
    const uint32_t gain = __atomic_load_n(&e->volume, __ATOMIC_RELAXED) & ~kMutedBit;
    __atomic_store_n(&e->volume, gain | (value ? kMutedBit : 0u), __ATOMIC_RELEASE);
    publish(*e);
    return kIOReturnSuccess;
}

/* Without the controls the output stays silent, since only they raise the gain. */
bool add_control(engine &e, IOAudioControl *control,
                 IOReturn (*changed)(OSObject *, IOAudioControl *, int32_t, int32_t)) noexcept {
    if (!control) return false;
    kpi_IOAudioControl_setValueChangeHandler(control, changed, static_cast<OSObject *>(e.object));
    const IOReturn rc = kpi_IOAudioEngine_addDefaultAudioControl(e.object, control);
    kpi_OSObject_release(object(control));
    return rc == kIOReturnSuccess;
}

/* The DMA reads the ring at one physical address. It stays wired until engine_free(). */
bool physical_ring(engine &e, uint32_t bytes) noexcept {
    auto *memory = reinterpret_cast<IOMemoryDescriptor *>(e.ring_memory);
    if (kpi_IOGeneralMemoryDescriptor_prepare(memory, kIODirectionInOut) != kIOReturnSuccess) return false;
    uint64_t length = 0u;
    e.phys = kpi_IOGeneralMemoryDescriptor_getPhysicalSegment(memory, 0u, &length, 0u);
    if (e.phys != 0u && length >= bytes && usable_ring(e.phys, bytes)) return true;
    klog("[MT6893-AUDIO] the ring at %#llx is in pieces or lies across 4 GB\n", e.phys);
    kpi_IOGeneralMemoryDescriptor_complete(memory, kIODirectionInOut);
    e.phys = 0u;
    return false;
}

bool engine_init_hardware(void *self, IOService *provider) noexcept {
    engine *e = engine_for(self);
    if (!e || !kpi_IOAudioEngine_initHardware(self, provider)) return false;
    const sample_rate rate = {kRateHz, 0u};
    const auto *kpi_rate = reinterpret_cast<const _IOAudioSampleRate *>(&rate);
    kpi_IOAudioEngine_setDescription(self, e->name);
    kpi_IOAudioEngine_setSampleRate(self, kpi_rate);
    kpi_IOAudioEngine_setNumSampleFramesPerBuffer(self, kRingFrames);
    kpi_IOAudioEngine_setSampleOffset(self, kOffsetFrames);

    const uint32_t bytes = kRingFrames * ring_channels(*e) * static_cast<uint32_t>(sizeof(int32_t));
    /* A piece that the hardware cannot use is kept until there is a better one, so that it does not come again. */
    IOBufferMemoryDescriptor *bad[3] = {};
    uint32_t tries = 0u;
    for (;; ++tries) {
        e->ring_memory = kpi_IOBufferMemoryDescriptor_withOptions(
            kIODirectionInOut | (g_real ? kPhysicallyContiguous : 0u), bytes, 0x4000u);
        if (!e->ring_memory || !g_real || physical_ring(*e, bytes) || tries == 3u) break;
        bad[tries] = e->ring_memory;
    }
    for (IOBufferMemoryDescriptor *b : bad)
        if (b) kpi_OSObject_release(object(b));
    if (!e->ring_memory || (g_real && e->phys == 0u)) return false;
    e->ring = static_cast<int32_t *>(kpi_IOBufferMemoryDescriptor_getBytesNoCopy(e->ring_memory));
    if (!e->ring) return false;
    mem_zero(e->ring, bytes);

    e->stream = kpi_IOAudioStream_alloc(&kpi_gMetaClass_IOAudioStream);
    if (!e->stream || !kpi_IOAudioStream_initWithAudioEngine(e->stream, static_cast<IOAudioEngine *>(self),
                                                             e->input ? 1u : 0u, 1u, e->name, nullptr))
        return false;
    const stream_format layout = format_of(e->channels);
    const auto *kpi_format = reinterpret_cast<const _IOAudioStreamFormat *>(&layout);
    kpi_IOAudioStream_setSampleBuffer(e->stream, e->ring, bytes);
    kpi_IOAudioStream_addAvailableFormat(e->stream, kpi_format, kpi_rate, kpi_rate, nullptr, 0u);
    (void)kpi_IOAudioStream_setFormat(e->stream, kpi_format, false);
    (void)kpi_IORegistryEntry_setPropU64(e->stream, "IOAudioStreamTerminalType", e->terminal, 32u);
    if (kpi_IOAudioEngine_addAudioStream(self, e->stream) != kIOReturnSuccess) return false;

    if (!e->input) {
        e->rng = calc::kDitherSeed;
        const Range &r = range();
        e->volumes.begin(g_loud, g_cap);
        e->volume = g_headphones ? output_gain(r, r.start, false, g_cap) : e->volumes.gain();
        IOAudioControl *const control = kpi_IOAudioLevelControl_createVolumeControl(
            static_cast<int32_t>(r.start), 0, r.steps, r.min_db(), r.max_db, 0u, "All", 0u, kUsageOutput);
        const bool volume = add_control(*e, control, volume_changed);
        if (volume) e->control = control;
        if (!volume ||
            !add_control(*e, kpi_IOAudioToggleControl_createMuteControl(false, 0u, "All", 1u, kUsageOutput),
                         mute_changed))
            klog("[MT6893-AUDIO] a control is missing\n");
    }
    publish(*e);
    return true;
}

void engine_provider_stop(void *self, IOService *provider) noexcept {
    if (engine *e = engine_for(self)) drop_timer(*e);
    kpi_IOAudioEngine_stop(self, provider);
}

void engine_free(void *self) noexcept {
    engine *e = engine_for(self);
    if (e) drop_timer(*e);
    kpi_IOAudioEngine_free(self); /* releases the stream, which refers to the ring */
    if (!e) return;
    if (g_real) { /* no DMA in memory that is about to go */
        hw::stop(stream_of(*e));
        if (!e->input) hw::rest();
    }
    if (e->phys != 0u)
        kpi_IOGeneralMemoryDescriptor_complete(reinterpret_cast<IOMemoryDescriptor *>(e->ring_memory),
                                               kIODirectionInOut);
    e->phys = 0u;
    if (e->ring_memory) kpi_OSObject_release(object(e->ring_memory));
    e->ring_memory = nullptr;
    e->ring = nullptr;
    e->control = nullptr;
    e->object = nullptr;
}

void engine_delete(void *self) noexcept {
    kpi_IOAudioEngine_dtor(self);
    kpi_IOFreeData(self, kEngineBytes);
}

const OSMetaClass *engine_meta(void *) noexcept {
    return g_engine_meta.as_meta();
}

/* The device. */

void *construct(uint32_t bytes, void (*constructor)(void *, const OSMetaClass *), CustomMetaClass &meta,
                const uint64_t *vtable) noexcept {
    void *self = kpi_IOMallocData(bytes);
    if (!self) return nullptr;
    mem_zero(self, bytes);
    constructor(self, meta.as_meta());
    install_vptr(self, vtable);
    kpi_OSMetaClass_instanceConstructed(meta.as_meta());
    return self;
}

bool device_init_hardware(void *self, IOService *provider) noexcept {
    if (!kpi_IOAudioDevice_initHardware(self, provider)) return false;
    kpi_IOAudioDevice_setDeviceName(self, "Retroid Pocket 4 Pro");
    kpi_IOAudioDevice_setManufacturerName(self, "Retroid");
    kpi_IOAudioDevice_setDeviceModelName(self, "MT6893");
    kpi_IOAudioDevice_setDeviceTransportType(self, kTransportBuiltIn);
    for (engine &e : g_engines) {
        if (g_real && e.input && !hw::has_microphone()) continue;
        e.object = construct(kEngineBytes, kpi_IOAudioEngine_ctor, g_engine_meta, g_engine_vtable);
        if (!e.object) return false;
        /* init first: activating an engine without its registry table panics */
        const bool good = kpi_IOAudioEngine_init(e.object, nullptr) &&
                          kpi_IOAudioDevice_activateAudioEngine(
                              self, static_cast<IOAudioEngine *>(e.object)) == kIOReturnSuccess;
        kpi_OSObject_release(object(e.object)); /* the device holds it now */
        if (!good) {
            klog("[MT6893-AUDIO] %s: no engine\n", e.name);
            return false;
        }
    }
    return true;
}

void device_delete(void *self) noexcept {
    kpi_IOAudioDevice_dtor(self);
    kpi_IOFreeData(self, kDeviceBytes);
}

const OSMetaClass *device_meta(void *) noexcept {
    return g_device_meta.as_meta();
}

OSObject *no_factory(const OSMetaClass *) noexcept {
    return nullptr;
}

bool make_classes() noexcept {
    if (kpi_OSKextLoadKextWithIdentifier("com.apple.iokit.IOAudioFamily") != 0) return false;
    if (kpi_OSMetaClass_getClassSize(&kpi_gMetaClass_IOAudioDevice) != kDeviceBytes ||
        kpi_OSMetaClass_getClassSize(&kpi_gMetaClass_IOAudioEngine) != kEngineBytes ||
        kpi_OSMetaClass_getClassSize(&kpi_gMetaClass_IOAudioStream) != kStreamBytes)
        return false;
    void *load = kpi_OSMetaClass_preModLoad("com.apple.iokit.IOAudioFamily");
    if (!load) return false;
    const bool good =
        g_device_meta.init("MalumMT6893AudioDevice", &kpi_gMetaClass_IOAudioDevice, kDeviceBytes,
                           no_factory) &&
        g_engine_meta.init("MalumMT6893AudioEngine", &kpi_gMetaClass_IOAudioEngine, kEngineBytes, no_factory);
    kpi_OSMetaClass_postModLoad(load);
    if (!good) return false;
    g_device_vtable = clone_vtable(kpi_vtable_IOAudioDevice, kpi::kVtableSlotsIOAudioDevice);
    g_engine_vtable = clone_vtable(kpi_vtable_IOAudioEngine, kpi::kVtableSlotsIOAudioEngine);
    if (!g_device_vtable || !g_engine_vtable) return false;
    set_vslot(g_device_vtable, kpi::kSlotDtorD0, device_delete);
    set_vslot(g_device_vtable, kpi::kSlotGetMetaClass, device_meta);
    set_vslot(g_device_vtable, kpi::kSlotAudioDeviceInitHardware, device_init_hardware);
    set_vslot(g_engine_vtable, kpi::kSlotDtorD0, engine_delete);
    set_vslot(g_engine_vtable, kpi::kSlotGetMetaClass, engine_meta);
    set_vslot(g_engine_vtable, kpi::kSlotFree, engine_free);
    set_vslot(g_engine_vtable, kpi::kSlotStop, engine_provider_stop);
    set_vslot(g_engine_vtable, kpi::kSlotAudioEngineInitHardware, engine_init_hardware);
    set_vslot(g_engine_vtable, kpi::kSlotAudioStartEngine, engine_start);
    set_vslot(g_engine_vtable, kpi::kSlotAudioStopEngine, engine_stop);
    set_vslot(g_engine_vtable, kpi::kSlotAudioCurrentFrame, engine_current_frame);
    set_vslot(g_engine_vtable, kpi::kSlotAudioHiRes, engine_hi_res);
    set_vslot(g_engine_vtable, kpi::kSlotAudioClip, engine_clip);
    set_vslot(g_engine_vtable, kpi::kSlotAudioConvertInput, engine_convert_input);
    set_vslot(g_engine_vtable, kpi::kSlotAudioFormat, engine_format);
    set_vslot(g_engine_vtable, kpi::kSlotAudioFormatExtended, engine_format_extended);
    return true;
}

} // namespace

void widen_rt_limits() noexcept {
    const rt_limits now = {__atomic_load_n(&kpi_min_rt_quantum, __ATOMIC_RELAXED),
                           __atomic_load_n(&kpi_max_rt_quantum, __ATOMIC_RELAXED)};
    const rt_limits then = wider(now);
    if (then.least != now.least) __atomic_store_n(&kpi_min_rt_quantum, then.least, __ATOMIC_RELAXED);
    if (then.most != now.most) __atomic_store_n(&kpi_max_rt_quantum, then.most, __ATOMIC_RELAXED);
    klog("[MT6893-AUDIO] real-time threads: %u to %u ticks, were %u to %u\n", then.least, then.most,
         now.least, now.most);
}

bool register_service() noexcept {
    uint32_t simulate = 0u, real = 0u, wanted = 0u;
    if (!kpi_PE_parse_boot_argn("malum_audio_sim", &simulate, sizeof(simulate))) simulate = 0u;
    if (!kpi_PE_parse_boot_argn("malum_audio", &real, sizeof(real))) real = 0u;
    if (real != 1u && simulate != 1u && simulate != 2u) return false;
    if (real == 1u) {
        if (!hw::open()) return false;
        g_real = true;
    }
    /* Not in one expression: the value would be copied before it is read. */
    const bool lower = kpi_PE_parse_boot_argn("malum_audio_cap", &wanted, sizeof(wanted)) != 0;
    if (g_real) {
        g_headphones = hw::headphones_only();
        g_loud = hw::loud();
    } else {
        uint32_t jack = 0u, loud = 0u;
        g_headphones = kpi_PE_parse_boot_argn("malum_audio_jack", &jack, sizeof(jack)) && jack == 3u;
        g_loud = kpi_PE_parse_boot_argn("malum_audio_loud", &loud, sizeof(loud)) && loud == 1u;
        g_sim_plug = simulate == 2u && !g_headphones;
    }
    if (!kpi_PE_parse_boot_argn("malum_audio_stall", &g_stall_ms, sizeof(g_stall_ms)) || g_stall_ms > 5000u)
        g_stall_ms = 0u;
    g_cap = output_cap(range(), wanted, lower);
    uint32_t number = 0u;
    if (kpi_PE_parse_boot_argn("malum_audio_test", &number, sizeof(number)) && number != 0u)
        /* In the speakers' test the gain field alone is the limit: both at 8000 is what nobody heard. */
        return test::start(number, g_real,
                           number == 8u && lower ? (wanted < 65536u ? wanted : 65536u)
                           : g_cap < kTestCap    ? g_cap
                                                 : kTestCap);
    if (!g_engines.make(g_headphones)) return false;
    IOService *resources = kpi_IOService_getResourceService();
    if (!resources || !make_classes()) {
        klog("[MT6893-AUDIO] IOAudioFamily does not fit\n");
        return false;
    }
    g_device = construct(kDeviceBytes, kpi_IOAudioDevice_ctor, g_device_meta, g_device_vtable);
    if (!g_device) return false;
    auto *service = static_cast<IOService *>(g_device);
    bool attached = false, good = false;
    if (kpi_IOAudioDevice_init(g_device, nullptr) && kpi_IOService_attach(service, resources)) {
        attached = true;
        kpi_IORegistryEntry_setName(g_device, "MalumMT6893AudioDevice", kpi_gIOServicePlane);
        good = kpi_IOAudioDevice_start(g_device, resources);
    }
    if (!good) {
        klog("[MT6893-AUDIO] the audio device did not start\n");
        if (attached) kpi_IOService_detach(service, resources);
        kpi_OSObject_release(object(g_device));
        g_device = nullptr;
        return false;
    }
    widen_rt_limits();
    kpi_IOService_registerService(service, 0u);
    klog("[MT6893-AUDIO] %s, output limit %u of 65536%s\n",
         !g_real ? g_headphones ? "simulated headphones and microphone" : "simulated speakers and microphone"
         : hw::headphones_only()
             ? hw::has_microphone() ? "headphones and microphone" : "headphones, no microphone"
         : hw::has_microphone() ? "speakers and microphone"
                                : "speakers, no microphone",
         g_cap,
         !g_loud        ? ""
         : g_headphones ? ", as loud as in Android"
                        : ", headphones as loud as in Android");
    return true;
}

bool quiesce(uint32_t wait_ms) noexcept {
    return hw::quiesce(wait_ms);
}

} // namespace malum::mt6893_audio

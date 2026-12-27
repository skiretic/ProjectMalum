/* Host test of the hands-on audio test: plays every script against a front end that reads the ring at its own pace, on a
 * machine whose console is slow, and looks at each sample that comes out. */
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <tuple>
#include <vector>

#include "mt6893_audio_steps.hpp"
#include "mt6893_guide_proto.hpp"

using namespace malum::mt6893_audio;
using namespace malum::mt6893_audio::test;

#define CHECK(cond)                                                                                          \
    do {                                                                                                     \
        if (!(cond)) {                                                                                       \
            std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);                             \
            std::exit(1);                                                                                    \
        }                                                                                                    \
    } while (0)

struct Model {
    std::vector<int32_t> rings[2] = {std::vector<int32_t>(2u * kRingFrames),
                                     std::vector<int32_t>(2u * kRingFrames)};
    uint64_t us = 1000000u, moved[2] = {};
    uint64_t read = 0u;  /* frames since the start */
    uint64_t click = 0u; /* so many full-scale frames when the microphone goes on */
    bool on[2] = {}, quiet = false, late = false, dead = false, held = false;
    bool obeys = true; /* the user */
    const char *refuses = "";
    uint32_t show_ms = 400u, say_ms = 25u, starts = 0u, rests = 0u, sleeps = 0u;
    int fail_at = -1; /* step in which the stream dies */
    jack::State now = kEmpty, next = kEmpty;
    uint64_t asked = 0u;
    int number = 0; /* of the step */
    struct Heard {
        int32_t left, right;
        int step;
    };
    std::vector<Heard> heard;
    Guard guard;
    uint32_t beat = 0u;
    bool sounds = false, muted = false, guarded = true;
    std::string log;

    void watch() {
        if (guarded && guard.hangs(beat, sounds, us)) muted = true;
    }
    void pass(uint64_t us_more) {
        us += us_more;
        for (int r = 0; r < 2; ++r) {
            if (!on[r]) continue;
            while (moved[r] + 1000000u / 48000u < us) { /* 20 us steps, a little fast: no matter */
                moved[r] += 1000000u / 48000u + (read % 6u != 0u);
                const uint32_t at = static_cast<uint32_t>(read % kRingFrames);
                if (r == 0)
                    heard.push_back(
                        {muted ? 0 : rings[0][2u * at], muted ? 0 : rings[0][2u * at + 1u], number});
                else
                    rings[1][2u * at] = read < click ? 1 << 30 : tone(read) / (number == 2 ? 1 : 100),
                                  rings[1][2u * at + 1u] = 12345678;
                ++read;
            }
        }
    }
    int32_t *ring(bool record) { return rings[record].data(); }
    void wrote(uint32_t first, uint32_t count) { CHECK(first + count <= kRingFrames); }
    void will_read(uint32_t first, uint32_t count) { CHECK(first + count <= kRingFrames); }
    bool start(bool record) {
        CHECK(!on[record] && !dead);
        for (const int32_t v : rings[record])
            CHECK(v == 0);
        on[record] = true;
        read = 0u;
        moved[record] = us;
        ++starts;
        pass(60000u);
        return true;
    }
    bool tick(bool record) {
        CHECK(on[record]);
        return number != fail_at;
    }
    void stop(bool record) { on[record] = false; }
    void rest() {
        CHECK(!on[0] && !on[1]);
        ++rests;
    }
    bool quiesce() {
        dead = true;
        on[0] = on[1] = false;
        return !held;
    }
    bool position(bool record, uint32_t &frame) {
        frame = static_cast<uint32_t>(read % kRingFrames);
        return on[record];
    }
    /* The detection: Deaf misses the plugs that go in after the first, until it is set up again. Dead: also then. */
    enum class Hears { All, Deaf, Dead } hears = Hears::All;
    uint32_t set_ups = 0u, plugs = 0u;
    bool set_up_jack() {
        CHECK(!sounds);
        ++set_ups;
        pass(300000u);
        if (us - asked > 1500000u && hears != Hears::Dead) now = next;
        return true;
    }
    bool look() {
        CHECK(!on[0] && !on[1]);
        return true;
    }
    jack::State plug() {
        if (us - asked <= 1500000u || now == next) return now;
        if (next == kPlugged && plugs != 0u && hears != Hears::All) return now;
        plugs += next == kPlugged;
        return now = next;
    }
    uint64_t now_us() { return us; }
    void alive(bool now_sounds) {
        ++beat;
        sounds = now_sounds;
    }
    bool silenced() const { return muted; }
    void sleep_ms(uint32_t ms) {
        if (guarded)
            for (; ms > 100u; ms -= 100u) {
                pass(100000u);
                watch();
            }
        watch();
        pass(ms * 1000u + (late && ++sleeps % 100u == 0u ? 300000u : 0u));
    }
    void show(const char *big, const char *big2) {
        char row[malum::mt6893_guide::kBannerColumns + 1u];
        CHECK(malum::mt6893_guide::banner_row(big, 0u, row) &&
              malum::mt6893_guide::banner_row(big2, 0u, row));
        for (const char *text : {big, big2})
            for (const char *c = text; *c; ++c)
                CHECK(*c == ' ' || (*c >= 'A' && *c <= 'Z'));
        if (std::strcmp(big, "DONE") != 0) ++number;
        if (const jack::State wanted = asked_for(big, big2);
            obeys && wanted != jack::State::Unknown && std::strcmp(big, refuses) != 0)
            next = wanted;
        asked = us;
        pass(show_ms * 1000u);
    }
    template <typename... Args> void say(const char *format, Args... args) {
        char line[300];
        if constexpr (sizeof...(args) == 0)
            std::snprintf(line, sizeof(line), "%s", format);
        else
            std::snprintf(line, sizeof(line), format, args...);
        log += line;
        pass(say_ms * 1000u);
    }
    bool logged(const char *text) const { return log.find(text) != std::string::npos; }
};

static void play(Model &m, uint32_t test, uint32_t cap = 2000u) {
    Runner<Model> runner(m, cap);
    runner.run(kScripts[test - 1u]);
    CHECK(!m.on[0] && !m.on[1]);
}

/* What came out while a step ran: loudest sample of each side, and how long there was sound. */
struct Sound {
    int64_t left = 0, right = 0, jump = 0;
    uint32_t frames = 0u;
};
static Sound sound_of(const Model &m, int step) {
    Sound s;
    const Model::Heard *before = nullptr;
    for (const Model::Heard &h : m.heard) {
        if (h.step == step) {
            s.left = std::max<int64_t>(s.left, std::llabs(h.left));
            s.right = std::max<int64_t>(s.right, std::llabs(h.right));
            s.frames += h.left != 0 || h.right != 0;
            if (before)
                s.jump = std::max<int64_t>({s.jump, std::llabs(int64_t{h.left} - before->left),
                                            std::llabs(int64_t{h.right} - before->right)});
        }
        before = &h;
    }
    return s;
}

static void scripts() {
    CHECK(kTests == 8u);
    for (const Script &s : kScripts) {
        CHECK(s.count <= 32u);
        for (uint32_t i = 0; i < s.count; ++i) {
            CHECK(s.steps[i].level <= 16u && s.steps[i].seconds != 0u);
            CHECK(s.steps[i].what != Do::Cut || i + 1u == s.count);
            CHECK(s.steps[i].what != Do::Hang || i + 1u == s.count || s.steps[i + 1u].what == Do::Look);
            CHECK(s.steps[i].what != Do::Look || s.steps[i - 1u].what == Do::Look ||
                  s.steps[i - 1u].what == Do::Hang);
        }
    }
    for (uint32_t gain = 0; gain <= 9000u; gain += 500u)
        for (uint64_t f = 0; f < 200; ++f) {
            const int64_t top = int64_t{std::min(gain, 2000u)} << 15;
            const int64_t v = word(f, gain, 2000u, false);
            CHECK(std::llabs(v) <= top && (v & 0xFF) == 0);
            CHECK((word(f, gain, 2000u, true) & 0xFFFFFF) == 0 &&
                  std::llabs(word(f, gain, 2000u, true)) <= top);
        }
    CHECK(word(25u, 2000u, 2000u, false) > 60000000 && word(25u, 2000u, 2000u, true) == 3 << 24);
}

static void every_sample(uint32_t cap) {
    constexpr uint32_t kSounding[] = {3u, 4u, 7u, 8u};
    for (const uint32_t test : kSounding) {
        Model m;
        play(m, test, cap);
        const Script &s = kScripts[test - 1u];
        CHECK(m.logged("steps ok") && !m.logged("NOT OK") && !m.logged("MISSED"));
        for (uint32_t i = 0; i < s.count; ++i) {
            const Step &step = s.steps[i];
            const Sound heard = sound_of(m, static_cast<int>(i) + 1);
            const int64_t top = (int64_t{cap} * step.level / 16) << 15;
            if (step.level == 0u) {
                CHECK(heard.frames == 0u);
                continue;
            }
            CHECK(heard.left <= top && heard.right <= top);
            CHECK((heard.left > top * 7 / 10) == ((step.side & kLeft) != 0) &&
                  (heard.right > top * 7 / 10) == ((step.side & kRight) != 0));
            CHECK((heard.left == 0) == ((step.side & kLeft) == 0) &&
                  (heard.right == 0) == ((step.side & kRight) == 0));
            /* No click: a step of the sine at most, or of the coarse one. */
            if (step.what != Do::Hang) /* the guard cuts it off */
                CHECK(heard.jump <= (step.what == Do::Coarse ? 1 << 24 : top / 10));
            if (step.what == Do::Play)
                CHECK(heard.frames > step.seconds * 47000u && heard.frames < step.seconds * 48600u + 7200u);
        }
        CHECK(m.dead != (test == 7u) && m.muted == (test == 7u));
    }
}

static void jack_steps() {
    for (const uint32_t test : {1u, 2u}) {
        Model m;
        m.now = m.next = test == 2u ? kPlugged : kEmpty;
        play(m, test);
        CHECK(!m.logged("NOT OK") && m.logged(test == 1u ? "12 of 12 steps ok" : "5 of 5 steps ok"));
        for (const Model::Heard &h : m.heard)
            CHECK(h.left == 0 && h.right == 0);
        CHECK(m.starts == 1u && m.rests == 1u && m.us < 150000000u);
        /* Nobody does it, or the detection sees nothing. */
        Model lazy;
        lazy.obeys = false;
        lazy.now = lazy.next = test == 2u ? kPlugged : kEmpty;
        play(lazy, test);
        CHECK(lazy.logged("MISSED, the jack should be plugged") == (test == 1u) && lazy.logged("NOT OK"));
        CHECK(lazy.logged(test == 1u ? "2 of 12 steps ok" : "1 of 5 steps ok") && lazy.us < 330000000u);
        CHECK(lazy.logged("NO CHANGE SEEN"));
    }
    Model odd; /* a start with a plug in that is not seen */
    play(odd, 2u);
    CHECK(odd.logged("step 1, LEAVE IT IN : NOT OK"));
    Model on_speakers;
    on_speakers.now = on_speakers.next = jack::State::Unknown;
    on_speakers.obeys = false;
    play(on_speakers, 4u);
    CHECK(on_speakers.logged("the jack should be empty") && on_speakers.logged("not clear"));
}

/* The runs in one go stop where something was not right, and where nobody says that it was. */
static void in_one_go() {
    const auto steps = [](uint32_t test, const char *big) {
        for (uint32_t i = 0;; ++i)
            if (!std::strcmp(kScripts[test - 1u].steps[i].big, big)) return static_cast<int>(i) + 1;
    };
    for (const auto &[test, refuses, last] : {std::tuple{7u, "ALL CLEAN", 9},
                                              {7u, "TAKE THEM OFF", 17},
                                              {8u, "ALL CLEAN", 8},
                                              {8u, "IF THEY WERE", 10}}) {
        Model m;
        m.refuses = refuses;
        play(m, test, test == 8u ? 8000u : 2000u);
        CHECK(steps(test, refuses) == last && m.number - 1 == last); /* and the word STOPPED */
        CHECK(m.logged("AUDIO TEST: STOPPED") && !m.dead && !m.muted);
        for (const Model::Heard &h : m.heard)
            CHECK(test == 7u || std::abs(h.left) <= 2000 << 15);
    }
    Model nobody; /* no headphones at all: not one tone */
    nobody.refuses = "PLUG IN";
    play(nobody, 7u);
    CHECK(nobody.logged("step 1, PLUG IN NOT ON EARS: NOT OK") && nobody.logged("STOPPED"));
    for (const Model::Heard &h : nobody.heard)
        CHECK(h.left == 0 && h.right == 0);
    CHECK(!nobody.muted && nobody.number - 1 == 1);
    /* As on the handheld: plugs are missed until a set-up. Every sound comes, and the end tells it. */
    Model deaf;
    deaf.hears = Model::Hears::Deaf;
    play(deaf, 7u);
    CHECK(deaf.muted && deaf.number == 26 - 1 && deaf.logged("seen only after a new set-up"));
    CHECK(deaf.logged("22 of 25 steps ok") && deaf.logged("step 21, PLUG IN ONE: NOT OK") &&
          deaf.logged("step 25, PLUG IN THREE: NOT OK") && !deaf.logged("MISSED"));
    for (uint32_t i = 0; i < kScripts[6].count; ++i)
        CHECK((sound_of(deaf, static_cast<int>(i) + 1).frames != 0u) == (kScripts[6].steps[i].level != 0u));
    Model dead; /* and nothing helps: the second part does not start */
    dead.hears = Model::Hears::Dead;
    play(dead, 7u);
    CHECK(dead.logged("STOPPED, something before PLUG IN NOT ON EARS"));
    CHECK(!dead.muted && dead.us < 300000000u);
    Model good; /* how long it takes somebody who needs two seconds each time */
    play(good, 7u);
    CHECK(good.logged("25 of 25 steps ok") && good.set_ups == 0u && good.us < 110000000u);
    /* The guard does nothing: no step after that. */
    Model alone;
    alone.guarded = false;
    play(alone, 7u);
    CHECK(alone.logged("DID NOTHING") && alone.logged("STOPPED, something before PULL OUT ONE"));
}

static void hang() {
    Model m;
    play(m, 6u);
    CHECK(m.logged("2 of 2 steps ok") && m.muted);
    const Sound tone = sound_of(m, 2);
    CHECK(tone.left > 60000000 && tone.frames > 85000u &&
          tone.frames < 105000u); /* one second and one more */
    Model alone;
    alone.guarded = false;
    play(alone, 6u);
    CHECK(alone.logged("DID NOTHING") && sound_of(alone, 2).frames > 5u * 47000u);
    for (uint32_t test = 1; test <= 5u; ++test) { /* it never fires in a test that runs */
        Model good;
        good.now = good.next = test == 2u ? kPlugged : kEmpty;
        good.show_ms = 2500u;
        play(good, test);
        CHECK(!good.muted && !good.logged("NOT OK"));
    }
}

static void errors() {
    for (int step = 1; step <= 5; ++step) { /* the stream fails: nothing more is played */
        Model m;
        m.fail_at = step;
        play(m, 4u);
        CHECK(m.logged("THE STREAM HAS FAILED") && m.number == step && m.rests == 1u);
    }
    Model held; /* the stop does not get its turn */
    held.held = true;
    play(held, 4u);
    CHECK(held.logged("NOT CUT") && held.logged("TONE STOPS THEN SILENCE: NOT OK"));
    Model slow; /* the thread is away for longer than it writes ahead: that is counted */
    slow.late = true;
    play(slow, 3u);
    CHECK(slow.logged("NOT OK"));
}

static void microphone() {
    Model m;
    play(m, 5u);
    CHECK(m.logged("3 of 3 steps ok") && m.heard.empty());
    /* -20 dBFS and 12 dB more, and a hundredth of it */
    CHECK(m.logged("peak 3355444, ") && m.logged("peak 33555, "));
    CHECK(m.logged("until 0 ms after the start"));
    Model clicks;
    clicks.click = 48u * 230u; /* the test starts to look some 60 ms after the start */
    play(clicks, 5u);
    CHECK(clicks.logged("range until 1") && !clicks.logged("until 0 ms") && clicks.logged("peak 8388607, "));
}

int main() {
    scripts();
    every_sample(2000u);
    every_sample(8000u);
    jack_steps();
    errors();
    microphone();
    in_one_go();
    hang();
    std::puts("mt6893 audio steps: ok");
}

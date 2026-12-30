// SPDX-License-Identifier: MIT
/* The audio driver and the amplifiers' lock against the model of mt6893_safety_driver.cpp, which includes this. */
#pragma once

/* Made-up settings of the amplifiers, which count as the known ones from then on. */
static void make_up(uint8_t (&settings)[mt6893_i2c::kTuningBytes]) {
    for (uint32_t i = 0u; i < sizeof(settings); ++i)
        settings[i] = static_cast<uint8_t>(i % 2u == 0u ? 0x60u + i / 4u : i);
    settings[mt6893_i2c::kTuningBytes - 4u] = 1u;
    settings[mt6893_i2c::kTuningBytes - 3u] = mt6893_i2c::kAmplifierOn;
    mt6893_i2c::kTuningHash = mt6893_i2c::tuning_hash(settings);
}

static size_t notes_told(const std::string &log) {
    size_t n = 0;
    for (size_t at = 0; (at = log.find("AUDIO TEST JACK:", at)) != std::string::npos; ++at)
        ++n;
    return n;
}

static void fresh_audio(const char *args, const std::string &property) {
    namespace hw = mt6893_audio::hw;
    model::reset(args);
    model::g_audio = true;
    model::reg(0x10006000u + 0x16Cu) = model::reg(0x10006000u + 0x170u) = 1u << 21;
    model::reg(0x10006000u + 0x354u) = 0xDu;
    hw::g_kernel.have_tuning = hw::g_kernel.muted = false;
    hw::g_kernel.notes = nullptr;
    std::construct_at(&hw::g_front, hw::g_kernel);
    std::construct_at(&hw::g_path, hw::g_kernel, hw::g_front);
    std::construct_at(&hw::g_recording, hw::g_kernel, hw::g_front);
    hw::g_kernel.jack = mt6893_audio::jack::Mode::Follow;
    hw::g_kernel.word = mt6893_audio::kDl1Word32;
    hw::g_kernel.other_word = hw::g_kernel.louder = hw::g_kernel.speaker_test = hw::g_kernel.at_desktop =
        false;
    mt6893_i2c::g_held = false;
    hw::g_kernel.field_wall = mt6893_audio::kGainFieldMax;
    mt6893_pmic::g_loud_headphones = mt6893_pmic::g_loud_speakers = false;
    model::g_jack = mt6893_audio::jack::SimChip();
    hw::g_taken = 0u;
    hw::g_open = hw::g_microphone = hw::g_ended = false;
    hw::g_rings[0] = hw::g_rings[1] = {};
    g_tuning_property = &property;
    CHECK(!model::run(1u));
}

/* mt6893_audio_hw.cpp on the real drivers of both buses. mt6893_audio_path_test.cpp has the rest. */
static void audio_driver() {
    namespace hw = mt6893_audio::hw;
    uint8_t settings[mt6893_i2c::kTuningBytes];
    make_up(settings);
    const std::string property(reinterpret_cast<const char *>(settings), sizeof(settings));
    const uint32_t left = 7u << 16 | 0x58u << 8 | 1u, right = 7u << 16 | 0x5Au << 8 | 1u;
    const auto fresh = [&](const char *args = "") { fresh_audio(args, property); };
    const auto off = [&] { return model::g_chip[left] == 0u && model::g_chip[right] == 0u; };
    constexpr uint32_t kRing = 98304u;
    constexpr uint64_t kPhys = 0x150000000ull, kPhysIn = 0x150100000ull;
    constexpr auto kOut = hw::Stream::Speakers, kIn = hw::Stream::Microphone;
    uint32_t at = 0u;

    /* Nobody calls tick() any more, and the ring plays on: the watching thread ends that, once a second. */
    fresh();
    CHECK(hw::open() && hw::start(kOut, kPhys, kRing));
    for (int i = 0; i < 20; ++i) {
        kpi_IOSleep(10u);
        CHECK(hw::tick(kOut));
    }
    CHECK(model::reg(model::kAfe + 0x10Cu) != 0u && !model::run(3u));
    CHECK(model::reg(model::kAfe + 0x10Cu) == 0u && logged("NOBODY LOOKS AFTER THE SOUND"));
    hw::stop(kOut);

    fresh();
    model::g_pmic[0x2588u] = 0x3AFFu;
    CHECK(hw::open() && !hw::position(kOut, at) && off());
    CHECK(logged("found: 2588=3aff 260c=0 ") && logged("26bc=ff") &&
          logged("found: domain 200000 200000 d,"));
    CHECK(hw::start(kOut, kPhys, kRing) && hw::position(kOut, at) && at < kRing);
    CHECK(model::g_chip[left] == 7u && model::g_chip[right] == 7u);
    for (int i = 0; i < 20; ++i) {
        kpi_IOSleep(10u);
        CHECK(hw::tick(kOut));
    }
    CHECK(model::reg(model::kAfe + 0x10Cu) == 63311u << 16 && model::g_pmic[0x260Cu] == (11u << 7 | 11u));
    hw::stop(kOut);
    CHECK(off() && !hw::position(kOut, at) && model::reg(model::kAfe + 0x10Cu) == 0u);
    hw::rest();
    CHECK(model::g_pmic[0x2588u] == 0x3000u);
    /* The microphone, alone and beside the speakers. */
    CHECK(hw::has_microphone() && logged("the pictures differ") && logged("phases 0 and 0, clock inverted"));
    CHECK(hw::start(kIn, kPhysIn, kRing) && hw::position(kIn, at) && !hw::position(kOut, at) && off());
    CHECK((model::g_pmic[0x2508u] & 0x77C7u) == 0x5443u);
    CHECK(hw::start(kOut, kPhys, kRing) && hw::position(kOut, at) && !off());
    for (int i = 0; i < 10; ++i) {
        kpi_IOSleep(10u);
        CHECK(hw::tick(kOut) && hw::tick(kIn));
    }
    hw::stop(kIn);
    bool stopped = false; /* a tick that comes too late: no failure, for either */
    CHECK(!hw::tick(kIn, &stopped) && stopped && hw::tick(kOut, &stopped) && !stopped);
    CHECK(!hw::position(kIn, at) && (model::g_pmic[0x2508u] & 0x1007u) == 0u && model::g_pmic[0x2526u] == 0u);
    kpi_IOSleep(10u);
    CHECK(hw::tick(kOut) && !hw::headphones() && !off());
    /* Headphones: the speakers are off with the next tick. */
    model::g_jack.plug(true);
    kpi_IOSleep(10u);
    CHECK(hw::tick(kOut) && hw::headphones() && off() && logged("headphones: the speakers are off"));
    hw::stop(kOut);
    CHECK(!logged("26ac="));
    fresh(
        "malum_audio_jack=2"); /* a test of the detection: the amplifiers stay off with an empty jack, too */
    CHECK(hw::open() && hw::start(kOut, kPhys, kRing) && off() && logged(" ms: 26bc=ff 26ac=1000 2334=0 "));
    for (int i = 0; i < 100; ++i) {
        kpi_IOSleep(10u);
        CHECK(hw::tick(kOut) && off());
    }
    hw::stop(kOut);
    /* The measured phases only for who asks. */
    fresh("malum_audio_phases=1");
    CHECK(hw::open() && logged("the pictures differ") && !logged("phases 0 and 0, clock"));
    fresh("malum_audio_phases=2");
    CHECK(hw::open() && logged("phases 0 and 0, clock inverted"));
    /* The louder permission switches the amplifiers off itself, whoever asks. */
    fresh("malum_audio_loud=1");
    CHECK(hw::open() && hw::start(kOut, kPhys, kRing) && !off());
    CHECK(hw::g_kernel.loud_plug(true) && off() && mt6893_i2c::amplifiers_forbidden());
    fresh();
    CHECK(hw::open());
    /* A halt while it plays and records: off for good, and no DMA. */
    model::g_jack.plug(false);
    CHECK(hw::start(kOut, kPhys, kRing) && hw::start(kIn, kPhysIn, kRing) && !off());
    mt6893_shutdown::stop_devices();
    CHECK(off() && !hw::position(kOut, at) && !hw::position(kIn, at) &&
          (model::reg(model::kAfe + 0x10u) & 0x80000010u) == 0u);
    CHECK(!hw::start(kOut, kPhys, kRing) && !hw::start(kIn, kPhysIn, kRing) && off());
    /* A panic: no thread runs any more, only this. Also in the middle of a tick on another core. */
    fresh();
    malum_mt6893_halt_restart(7u);
    CHECK(model::reg(model::kAfe + 0x10Cu) == 0u && hw::g_kernel.muted);
    fresh();
    CHECK(hw::open() && hw::start(kOut, kPhys, kRing) && hw::tick(kOut) && hw::tick(kOut));
    malum_mt6893_halt_restart(6u);
    CHECK(model::reg(model::kAfe + 0x10Cu) != 0u);
    malum_mt6893_halt_restart(7u);
    CHECK(model::reg(model::kAfe + 0x10Cu) == 0u);
    CHECK(!hw::tick(kOut) && model::reg(model::kAfe + 0x10Cu) == 0u && off());
    CHECK(!hw::start(kOut, kPhys, kRing) || (hw::tick(kOut), model::reg(model::kAfe + 0x10Cu) == 0u));
    /* An emergency, long before the halt: the next start fails. */
    fresh("malum_audio_word=1");
    CHECK(hw::open() && hw::start(kOut, kPhys, kRing) && (model::reg(model::kAfe + 0x4Cu) & 0x13u) == 0x11u);
    CHECK(safety::amplifiers_off(200u, true) && off());
    hw::stop(kOut);
    CHECK(!hw::start(kOut, kPhys, kRing) && off() && logged("an amplifier did not take its settings") &&
          logged("the left amplifier is silent: register 0x"));
    /* Headphones only: also without settings in the image, and if there are any, they are not taken. */
    for (const bool there : {false, true}) {
        fresh("malum_audio_jack=3");
        if (!there) g_tuning_property = nullptr;
        CHECK(hw::open() && hw::headphones_only() && !hw::g_kernel.have_tuning);
        CHECK(logged("headphones only: the amplifiers are locked off until the next boot") &&
              mt6893_i2c::amplifiers_forbidden());
        CHECK(hw::start(kOut, kPhys, kRing));
        for (int i = 0; i < 300; ++i) {
            kpi_IOSleep(10u);
            if (i == 100) model::g_jack.plug(true);
            if (i == 200) model::g_jack.plug(false);
            CHECK(hw::tick(kOut) && off() && hw::headphones());
            if (i == 99 || i == 299) CHECK(model::reg(model::kAfe + 0x10Cu) == 0u);
            if (i == 199) CHECK(model::reg(model::kAfe + 0x10Cu) >> 16 == 8000u);
        }
        hw::stop(kOut);
        const uint8_t on[2] = {1u, mt6893_i2c::kAmplifierOn};
        CHECK(!mt6893_i2c::Session(mt6893_i2c::Bus::I2c7, 10u).write(0x58u, on, 2u) && off());
    }
    /* As loud as in Android: only with that argument, only for headphones, not in a hands-on test, and after that no speaker goes on. */
    for (const char *args :
         {"malum_audio_jack=3 malum_audio_loud=1", "malum_audio_loud=1",
          "malum_audio_jack=2 malum_audio_loud=1", "malum_audio_jack=3 malum_audio_loud=1 malum_audio_test=9",
          "malum_audio_jack=3"}) {
        fresh(args);
        const bool loud = args == std::string("malum_audio_jack=3 malum_audio_loud=1"),
                   both = args ==
                          std::string("malum_audio_loud=1"); /* with speakers: only while the plug is in */
        CHECK(hw::open() && hw::loud() == (loud || both) &&
              mt6893_i2c::amplifiers_forbidden() == hw::headphones_only());
        CHECK(mt6893_pmic::Session(10u).update(0x260Cu, 0x0F9Fu, 9u << 7 | 9u) == loud);
        CHECK(!mt6893_pmic::Session(10u).update(0x260Cu, 0x0F9Fu, 8u << 7 | 8u));
        model::g_jack.plug(true);
        CHECK(hw::start(kOut, kPhys, kRing));
        for (int i = 0; i < 100; ++i) {
            kpi_IOSleep(10u);
            CHECK(hw::tick(kOut));
        }
        CHECK(model::reg(model::kAfe + 0x10Cu) >> 16 == (loud || both ? 63311u : 8000u) && off());
        CHECK(model::g_pmic[0x260Cu] == (loud || both ? 9u << 7 | 9u : 18u << 7 | 18u));
        malum_mt6893_halt_restart(7u); /* and a panic still ends it */
        CHECK(model::reg(model::kAfe + 0x10Cu) == 0u);
    }
    /* The speakers' own limits hold whatever that argument says: also in their first test, and while they really play. */
    for (const char *args : {"malum_audio_jack=1 malum_audio_loud=1 malum_audio_test=8 malum_audio_cap=8000",
                             "malum_audio_jack=1 malum_audio_test=8 malum_audio_cap=8000"}) {
        fresh(args);
        CHECK(hw::open() && !hw::loud() && hw::start(kOut, kPhys, kRing));
        CHECK(model::g_chip[left] == 7u && model::g_chip[right] == 7u);
        uint32_t most = 0u;
        for (int i = 0; i < 100; ++i) {
            kpi_IOSleep(10u);
            CHECK(hw::tick(kOut));
            most = std::max(most, model::reg(model::kAfe + 0x10Cu) >> 16);
        }
        CHECK(most == 8000u && model::g_pmic[0x260Cu] == (18u << 7 | 18u));
        CHECK(!mt6893_pmic::Session(10u).update(0x260Cu, 0x0F9Fu, 17u << 7 | 17u));
        model::g_jack.plug(true); /* the plug switches them off */
        for (int i = 0; i < 100; ++i) {
            kpi_IOSleep(10u);
            CHECK(hw::tick(kOut));
        }
        CHECK(off());
    }
    /* macOS with speakers and headphones: the level at the headphone buffer's output, from the registers and full-scale samples. While the
     * headphones have theirs, no amplifier can go on, whoever tries. */
    for (const bool loud : {false, true}) {
        fresh(loud ? "malum_audio_loud=1" : "");
        const auto level = [] {
            const uint32_t field = model::reg(model::kAfe + 0x10Cu) >> 16;
            return field == 0u ? -999.0
                               : 20.0 * std::log10(field / 65536.0) + 8.0 - (model::g_pmic[0x260Cu] & 31u);
        };
        const uint8_t none[2] = {1u, mt6893_i2c::kAmplifierOn};
        const auto play = [&](bool plugged, int ticks) {
            double most = -999.0;
            for (int i = 0; i < ticks; ++i) {
                kpi_IOSleep(10u);
                CHECK(hw::tick(kOut));
                if (!off()) CHECK(level() < -3.2 && !mt6893_i2c::amplifiers_forbidden());
                most = std::max(most, level());
                if (plugged)
                    CHECK(off() && !mt6893_i2c::Session(mt6893_i2c::Bus::I2c7, 10u).write(0x58u, none, 2u));
            }
            return most;
        };
        CHECK(hw::open());
        for (int round = 0; round < 3; ++round) {
            model::g_jack.plug(false);
            kpi_IOSleep(500u);
            CHECK(hw::start(kOut, kPhys, kRing) && !hw::headphones());
            CHECK(std::abs(play(false, 100) + 3.3) < 0.05 && !off());
            model::g_jack.plug(true);
            CHECK(std::abs(play(true, 100) - (loud ? -1.3 : -28.3)) < 0.05 && hw::headphones());
            CHECK(mt6893_i2c::amplifiers_forbidden() == loud);
            model::g_jack.plug(false);
            CHECK(std::abs(play(false, 200) - (loud ? -1.3 : -3.3)) < 0.05); /* first still the headphones' */
            CHECK(!off() && !hw::headphones() && std::abs(level() + 3.3) < 0.05);
            CHECK(!mt6893_i2c::amplifiers_forbidden() && model::g_pmic[0x260Cu] == (11u << 7 | 11u));
            CHECK(!mt6893_pmic::Session(10u).update(0x260Cu, 0x0F9Fu, 9u << 7 | 9u));
            model::g_jack.plug(true);
            (void)play(true, 100);
            hw::stop(kOut);
            if (round == 1) hw::rest();
        }
        /* A halt with headphones in: locked for good, whatever is given free afterwards. */
        mt6893_shutdown::stop_devices();
        CHECK(off() && mt6893_i2c::amplifiers_forbidden());
        (void)mt6893_pmic::end_loud_headphones();
        CHECK(mt6893_i2c::amplifiers_forbidden());
    }
    /* -3.3 dB is the speakers' most, whoever asks for more, without any malum_audio_cap: at the gain field, at the headphone buffer and for
     * an amplifier that is to go on beside a loud buffer. Also with a cap above full scale, and at every tick around a plug that goes out. */
    for (const char *args : {"", "malum_audio_loud=1", "malum_audio_loud=1 malum_audio_cap=4294967295"}) {
        fresh(args);
        const auto field = [] { return model::reg(model::kAfe + 0x10Cu) >> 16; };
        const auto buffer = [] { return model::g_pmic[0x260Cu]; };
        const auto refused = [&] {
            const uint32_t before = field();
            const uint16_t was = buffer();
            for (const uint32_t more : {63312u, 65535u})
                hw::g_kernel.write(mt6893_audio::Block::Afe, 0x10Cu, more << 16);
            CHECK(field() == before && before <= 63311u);
            if (!off()) { /* they are on: the buffer goes no higher, bit by bit or whole */
                for (uint32_t index = 0u; index < 11u; ++index)
                    for (const uint16_t mask :
                         {uint16_t{0x0F9Fu}, uint16_t{0xFFFFu}, uint16_t{0x1Fu}, uint16_t{0xF80u}})
                        CHECK(!mt6893_pmic::Session(10u).update(
                            0x260Cu, mask, static_cast<uint16_t>((index << 7 | index) & mask)));
                CHECK(buffer() == was && was == (11u << 7 | 11u));
            } else if ((was & 31u) <
                       11u) { /* the buffer is loud: they do not go on, and are not given free */
                const uint8_t on[2] = {1u, mt6893_i2c::kAmplifierOn};
                for (const uint8_t address : mt6893_i2c::kAmplifiers)
                    CHECK(!mt6893_i2c::Session(mt6893_i2c::Bus::I2c7, 10u).write(address, on, 2u));
                CHECK(off() && mt6893_i2c::amplifiers_forbidden());
            }
        };
        CHECK(hw::open() && hw::start(kOut, kPhys, kRing) && !off());
        for (int i = 0; i < 950; ++i) {
            if (i % 300 == 100) model::g_jack.plug(true);
            if (i % 300 == 200) model::g_jack.plug(false);
            kpi_IOSleep(10u);
            CHECK(hw::tick(kOut));
            if (i % 300 == 100) CHECK(off() && field() == 0u); /* the first look after the plug */
            refused();
        }
        CHECK(!off() && field() == 63311u && (buffer() & 31u) == 11u);
    }
    /* The bus is held by somebody for good: no waiting for ever, no sound. */
    fresh();
    CHECK(hw::open());
    mt6893_i2c::g_state.bus[2].taken = 1u;
    CHECK(!hw::start(kOut, kPhys, kRing) && off());
    /* The driver hangs in the middle: a halt does not. */
    fresh();
    CHECK(hw::open());
    hw::g_taken = 1u;
    const uint64_t start = model::g_now_us;
    CHECK(!hw::quiesce(1000u) && model::g_now_us - start < 1100000u);
    /* Other settings, none, another machine, no safety layer. */
    const std::string wrong(sizeof(settings), '\1'), little = "\1\7";
    for (const std::string *given : {&wrong, &little, static_cast<const std::string *>(nullptr)}) {
        fresh();
        g_tuning_property = given;
        CHECK(!hw::open() && !hw::start(kOut, kPhys, kRing) && off() && model::reg(model::kAfe) == 0u);
    }
    fresh();
    safety::g = {};
    CHECK(!hw::open() && logged("malum_safety= is needed") && model::reg(model::kAfe) == 0u);
    g_tuning_property = nullptr;
    mt6893_i2c::kTuningHash = 0u;
}

/* The hands-on test on the driver, with somebody who does what the panel says. */
static void audio_test() {
    namespace hw = mt6893_audio::hw;
    namespace test = mt6893_audio::test;
    uint8_t settings[mt6893_i2c::kTuningBytes];
    make_up(settings);
    const std::string property(reinterpret_cast<const char *>(settings), sizeof(settings));
    const uint32_t left = 7u << 16 | 0x58u << 8 | 1u, right = 7u << 16 | 0x5Au << 8 | 1u;
    constexpr const char *kJack = "malum_audio_jack=2";
    constexpr const char *kArgs[test::kTests] = {
        kJack, kJack, kJack, "malum_audio_test=4", "malum_audio_test=5", kJack, kJack, "malum_audio_test=8",
        kJack};
    using mt6893_audio::jack::SimChip;
    /* Every test, and those of the jack again on other chips. */
    for (uint32_t run = 0u; run < SimChip::kKinds * test::kTests; ++run) {
        const uint32_t number = run % test::kTests + 1u;
        constexpr SimChip::Kind kKinds[] = {SimChip::Kind::AsSeen, SimChip::Kind::NeedsSetUp,
                                            SimChip::Kind::AcknowledgeIsEnough, SimChip::Kind::Stuck,
                                            SimChip::Kind::Blind};
        const SimChip::Kind kind = kKinds[run / test::kTests];
        const bool stuck = kind != SimChip::Kind::AsSeen && kind != SimChip::Kind::AcknowledgeIsEnough;
        if (kind != SimChip::Kind::AsSeen && number != 1u && number != 2u && number != 4u && number < 7u)
            continue;
        if (stuck && number == 9u) continue; /* the listener's answer is a plug that is seen */
        const bool speakers = number == 4u || number == 8u, hangs = number == 6u || (number == 7u && !stuck);
        fresh_audio(kArgs[number - 1u], property);
        model::g_jack = SimChip(number == 2u, kind);
        CHECK(hw::open());
        uint32_t spoke = 0u, before = 0u;
        std::map<std::string, double> loudest;
        std::string text;
        uint64_t since = 0u;
        test::Guard watch;
        test::g_sounds = test::g_silenced = false;
        model::g_nap = [&] {
            const bool on = model::g_chip[left] != 0u || model::g_chip[right] != 0u;
            const uint32_t gain = model::reg(model::kAfe + 0x10Cu) >> 16;
            const size_t at = model::g_log.rfind("AUDIO TEST step ");
            const std::string now =
                at == std::string::npos ? "" : model::g_log.substr(at, model::g_log.find('\n', at) - at);
            if (now != text) text = now, since = model::g_now_us;
            const bool listens = now.find("IF YOU HEAR") != std::string::npos; /* two seconds */
            const auto wanted = listens && model::g_now_us - since < 2000000u
                                    ? mt6893_audio::jack::State::Unknown
                                    : test::asked_for(now.c_str(), "");
            if (wanted != mt6893_audio::jack::State::Unknown &&
                wanted != mt6893_audio::jack::State(model::g_jack.plugged()))
                model::g_jack.plug(wanted == mt6893_audio::jack::State::Plugged);
            CHECK(!on || (speakers && !model::g_jack.plugged()) || ++before < 5u);
            if (!on) before = 0u;
            spoke += on;
            CHECK(gain <= (number == 8u ? 32768u : 8000u) && (!test::g_silenced || gain == 0u));
            /* What the speakers get, from the three places that make it: the ring, the gain field and the headphone buffer. */
            const uint64_t start =
                uint64_t{model::reg(model::kAfe + 0x50u)} << 32 | model::reg(model::kAfe + 0x54u);
            if (on && number == 8u && start >= model::kRam) {
                const auto *const test_ring =
                    reinterpret_cast<const int32_t *>(model::g_ram + (start - model::kRam));
                int64_t peak = 0;
                for (uint32_t i = 0u; i < 2u * mt6893_audio::kRingFrames; ++i)
                    peak = std::max(peak, std::abs(int64_t{test_ring[i]}));
                const double level = peak == 0 || gain == 0u ? -999.0
                                                             : 20 * std::log10(peak / 2147483648.0) +
                                                                   20 * std::log10(gain / 65536.0) + 8.0 -
                                                                   (model::g_pmic[0x260Cu] & 31u);
                const std::string name = now.substr(now.find(": ") + 2u);
                loudest[name] = std::max(loudest.count(name) ? loudest[name] : -999.0, level);
                const bool agreed = model::g_log.find("LOUDER NOW") != std::string::npos;
                CHECK(number != 8u || level < (agreed ? -16.0 : -22.2));
            }
            if (!test::g_silenced) (void)test::guard_turn(watch);
        };
        test::g_test = number, test::g_real = true,
        test::g_cap = number == 8u   ? 65536u
                      : number == 9u ? 8000u
                                     : 2000u;
        test::run<test::Real>();
        model::g_nap = nullptr;
        CHECK(logged("steps ok") && (model::g_log.find("NOT OK") == std::string::npos) != stuck);
        CHECK((model::g_log.find("the plug detection is stuck") != std::string::npos) == stuck);
        CHECK((model::g_log.find("is set up again") != std::string::npos) ==
              (number != 5u && number != 3u && number != 6u));
        CHECK(model::g_log.find("seen only after") == std::string::npos);
        CHECK(!stuck || number != 1u || logged("3 of 12 steps ok"));
        if (number == 8u && !stuck) {
            const auto near = [&](const char *step, double db) { return std::abs(loudest[step] - db) < 0.1; };
            CHECK(near("TONE A ", -34.3) && near("TONE B ", -28.3) && near("TONE C ", -22.25) &&
                  near("TONE D ", -16.0) && near("LEFT ", -22.25));
            CHECK(logged("20 of 20 steps ok") && logged("AUDIO TEST AMPLIFIER 1, step 12"));
        }
        CHECK(stuck || number != 7u || logged("25 of 25 steps ok"));
        CHECK(stuck || number != 9u ||
              (logged("18 of 18 steps ok") && logged("HEARD at 2000 of 65536") &&
               logged("that was the other word setting: the front end reads something else") &&
               logged("AUDIO TEST REGISTER: codec 2588 = 3aff, in Linux 3aff") &&
               logged("AUDIO TEST REGISTER: the ring starts at ") &&
               logged("AUDIO TEST REGISTER: front end 10c = 1f400000, in Linux")));
        /* The end of the log alone tells what the detection did: the middle is lost on the device. */
        const std::string end = model::g_log.substr(model::g_log.rfind("steps ok"));
        const auto told = [&](const char *what) { return end.find(what) != std::string::npos; };
        CHECK(end.size() < 6000u && notes_told(end) < mt6893_audio::jack::Notes::kMost &&
              !hw::g_kernel.notes);
        if (number == 7u)
            CHECK(told("step 1: 26bc=2001, repairs 0") && told("step 9: 26bc=2003, repairs 0") &&
                  told("step 25: 26bc=2001, repairs 0") == !stuck);
        CHECK(test::g_silenced == hangs && hw::g_kernel.muted == hangs);
        CHECK((model::g_log.find("AUDIO TEST: STOPPED") != std::string::npos) == (stuck && number >= 7u));
        CHECK((spoke != 0u) == speakers && model::g_chip[left] == 0u && model::g_chip[right] == 0u);
        CHECK(model::reg(model::kAfe + 0x10Cu) == 0u && (model::g_pmic[0x2588u] & 0x4FFFu) == 0u);
    }
    g_tuning_property = nullptr;
    mt6893_i2c::kTuningHash = 0u;
}

/* Audio switches them on, and the safety layer has the last word. */
static void audio_lock() {
    uint8_t settings[mt6893_i2c::kTuningBytes];
    make_up(settings);
    const uint8_t on[2] = {1u, mt6893_i2c::kAmplifierOn}, off[2] = {1u, 0u},
                  setting[2] = {settings[0], settings[1]};
    const uint32_t left = 7u << 16 | 0x58u << 8 | 1u, right = 7u << 16 | 0x5Au << 8 | 1u;
    const auto write = [](const uint8_t *data) {
        mt6893_i2c::Session bus(mt6893_i2c::Bus::I2c7, 10u);
        return bus.write(0x58u, data, 2u);
    };
    const auto load = [&] {
        bool good = true;
        for (uint32_t i = 0u; i + 2u < mt6893_i2c::kTuningPairs; ++i)
            good = write(settings + 2u * i) && good;
        return good;
    };
    const auto ready = [&] {
        model::reset();
        model::g_audio = true;
        CHECK(!safety::amplifiers_confirmed());
        CHECK(!model::run(1u) && safety::amplifiers_confirmed() && !mt6893_i2c::amplifiers_forbidden());
        CHECK(!write(on) && !write(setting)); /* no settings yet */
        CHECK(!mt6893_i2c::set_amplifier_tuning(settings, sizeof(settings) - 2u));
        settings[7] ^= 1u;
        CHECK(!mt6893_i2c::set_amplifier_tuning(settings, sizeof(settings)));
        settings[7] ^= 1u;
        CHECK(mt6893_i2c::set_amplifier_tuning(settings, sizeof(settings)));
        CHECK(!mt6893_i2c::set_amplifier_tuning(settings, sizeof(settings))); /* once */
        CHECK(write(setting) && !write(on));                                  /* not with a part of them */
        CHECK(load() && write(on) && model::g_chip[left] == mt6893_i2c::kAmplifierOn);
    };
    const auto locked = [&] {
        CHECK(mt6893_i2c::amplifiers_forbidden() && !write(on) && !write(setting) && write(off));
        CHECK(logged("the amplifiers are locked off") && model::g_chip[left] == 0u);
    };
    ready(); /* the watching thread leaves them alone */
    CHECK(!model::run(600u) && model::g_chip[left] == mt6893_i2c::kAmplifierOn);
    /* An error of the audio driver: off, and allowed again. */
    CHECK(safety::amplifiers_off(200u, false) && model::g_chip[left] == 0u);
    CHECK(safety::amplifiers_confirmed() && !write(on) && load() &&
          write(on)); /* the settings went with it */
    /* It does not go off: nobody may switch it on, and the watching thread tries until it does. */
    model::g_no_ack = true;
    CHECK(!safety::amplifiers_off(200u, false) && !safety::amplifiers_confirmed());
    model::g_no_ack = false;
    CHECK(model::g_chip[left] == mt6893_i2c::kAmplifierOn && !model::run(60u));
    CHECK(model::g_chip[left] == 0u && safety::amplifiers_confirmed());
    CHECK(safety::amplifiers_off(200u, true));
    locked();
    /* The lock counts even if the bus is held just then. */
    ready();
    {
        mt6893_i2c::Session bus(mt6893_i2c::Bus::I2c7, 10u);
        CHECK(!safety::amplifiers_off(5u, true) && !bus.write(0x5Au, on, 2u) && bus.write(0x5Au, off, 2u));
    }
    locked();
    /* An emergency: at once, not when the orderly stop gets there. */
    ready();
    model::g_reboot_hangs = true;
    mt6893_shutdown::power_off("test", 60000u, true);
    CHECK(model::g_chip[left] == 0u && model::g_chip[right] == 0u && model::g_halts == 0u);
    locked();
    /* A normal halt. */
    ready();
    mt6893_shutdown::stop_devices();
    locked();
    /* malum_safety=2 only says what it would do. */
    model::reset("malum_safety=2");
    model::g_soc_mc = 120000;
    CHECK(!model::run(100u) && !mt6893_i2c::amplifiers_forbidden());
    /* Without the safety layer nothing is ever confirmed. */
    model::reset();
    g_node = "";
    CHECK(!model::run(10u) && safety::amplifiers_off(1u, false) && !safety::amplifiers_confirmed());
    mt6893_i2c::kTuningHash = 0u;
}

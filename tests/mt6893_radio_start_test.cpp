// SPDX-License-Identifier: MIT
/* Host test of the MT6893's cold start: power, firmware files, calibration, loading, failures, power-off.
 * With a directory as argument also parses the real files of a device; it prints no contents. */
#include <fstream>
#include <iterator>
#include <memory>

#include "mt6893_radio_files_model.hpp"
#include "mt6893_wifi_coldtest.hpp"

using namespace malum::mt6893_wifi;
using namespace malum::mt6893_radio;
using namespace model;

#define CHECK(cond)                                                                                          \
    do {                                                                                                     \
        if (!(cond)) {                                                                                       \
            std::fprintf(stderr, "FAIL %s:%d: %s\n%s", __FILE__, __LINE__, #cond, text.c_str());             \
            return 1;                                                                                        \
        }                                                                                                    \
    } while (0)

static const std::string text;
#define CHECK2(m, cond)                                                                                      \
    do {                                                                                                     \
        const std::string &text = (m).chip.text;                                                             \
        CHECK(cond);                                                                                         \
    } while (0)


static int formats() {
    CHECK(crc32({reinterpret_cast<const uint8_t *>("123456789"), 9}) == 0xCBF43926u);
    const Buffer good = good_package();
    Package p;
    WifiFiles files;
    CHECK(p.open(view(good)) && !files.open(p));
    CHECK(files.mcu_rom.offset == 0x230000 && files.mcu_rom.body.count == 1001 && files.patch.count == 5698);
    CHECK(files.main.count == 5 && files.main.regions[4].address == 0x3C1800 && files.main.regions[4].to_memory);
    CHECK(files.data.front_end().count == 3 * 3 + 57 + 58 + 59 && files.data.front_end().data[0] == 7);
    for (size_t n = 0; n < good.size(); n += n < 200 ? 1 : 997) { /* cut and flipped */
        Buffer b(good.begin(), good.begin() + static_cast<long>(n));
        b.shrink_to_fit();
        CHECK(!p.open(view(b)));
        b = good;
        b[n] ^= 0x10;
        CHECK(!p.open(view(b)) || (n >= 16 && n < 96 && n % 16 < 4)); /* a changed kind is just another file */
    }
    MemoryImage image;
    CHECK(parse_memory_image(view(rom(0xF0100011, 100, 1)), image) && image.offset == 0x100000);
    CHECK(!parse_memory_image(view(rom(0xF0440000, 0x10001, 1)), image));
    CHECK(!parse_memory_image(view(rom(0x80230000, 100, 1)), image) && !parse_memory_image(view(Buffer(48)), image));
    MainFirmware m;
    CHECK(!parse_main(view(main_file({{0x00104000, 16, 0x01}})), m) && !parse_main(view(main_file({{0x00104000, 16, 0x08}})), m));
    CHECK(!parse_main(view(main_file({{0xF0440000, 0x20000, 0x80}})), m) && !parse_main(view(main_file({{0x18000000, 16, 0}})), m));
    CHECK(!parse_main(view(main_file({{0x00104000, 16, 0x40}})), m) && !parse_main(view(main_file({})), m));
    uint32_t x = 7;
    const Buffer main_good = main_file(kParts), data_good = device_data();
    for (unsigned i = 0; i < 20000; ++i) { /* noise where the numbers are; the sanitizer watches */
        x = x * 1664525u + 1013904223u;
        Buffer b(main_good.end() - 260, main_good.end());
        b[(x >> 4) % b.size()] = static_cast<uint8_t>(x >> 24);
        (void)parse_main(view(b), m);
        Buffer d = data_good;
        d[256 + (x >> 4) % (d.size() - 256)] = static_cast<uint8_t>(x >> 24);
        d.shrink_to_fit();
        DeviceData data;
        uint8_t out[kCalibrationMax];
        if (data.open(view(d))) (void)encode_calibration(out, data);
    }
    /* The answer to the calibration. The second byte of its magic number, 137, has been taken for the status once. */
    Buffer a{0xAA, 0x89, 0x67, 0x55, 1, 1, 20, 0, 1, 0, 16, 0, 0x81, 0, 0, 0, 0, 0, 0xD0, 0x8F, 4, 3, 2, 1, 40, 0, 0, 0};
    Calibrated c{};
    CHECK(decode_calibrated(view(a), c) && c.good() && c.address == 0x8FD00000 && c.bytes == 0x01020304 && c.temperature == 40);
    for (const uint8_t status : {1, 2, 3, 137}) {
        a[13] = status;
        CHECK(decode_calibrated(view(a), c) && c.status == status && c.good() == (status == 2));
    }
    for (size_t n = 0; n < a.size(); ++n) CHECK(!decode_calibrated({a.data(), static_cast<uint32_t>(n)}, c));
    for (const int at : {0, 1, 2, 3, 4, 8, 9, 10, 12}) { /* magic, count, tag, length, code */
        Buffer b = a;
        b[at] = static_cast<uint8_t>(at == 4 || at == 10 ? 0 : b[at] ^ 2);
        CHECK(!decode_calibrated(view(b), c));
    }
    Buffer v1 = patch();
    std::memset(&v1[24], 0xFF, 4);
    Bytes body;
    CHECK(!parse_patch(view(v1), body));
    return 0;
}

struct Machine {
    Buffer bytes = good_package();
    Package package;
    WifiFiles files;
    ColdChip chip;
    Power<ColdChip> power{chip};
    Mcu<ColdChip> mcu{chip};
    WifiStart<ColdChip> wifi{chip, power, mcu};
    Machine() {
        (void)package.open(view(bytes));
        (void)files.open(package);
        chip.capability = model::Chip::default_capability();
        chip.patch = files.patch;
        chip.expected.assign(files.main.regions, files.main.regions + files.main.count);
        chip.roms = {files.mcu_rom, files.rom};
    }
};

static int starts() {
    Machine m;
    const std::string &text = m.chip.text;
    uint8_t answer[256];
    for (unsigned i = 0; i < 20; ++i) {
        CHECK(m.wifi.start(m.files, i & 1) && !m.chip.bad && m.chip.starts == i + 1 && m.chip.calibrations == i + 1);
        CHECK(m.mcu.ask(Command::Capability, false, {nullptr, 0}, EventId::Capability, answer, sizeof(answer)) > 0);
        CHECK(m.chip.regs[0x18052834] == 8 && m.chip.regs[0x18052830] == 0 && m.chip.top[0x070] == 5);
        CHECK((m.chip.top[0x034] & 0xF000) == 0x6000 && m.chip.top[0x038] >> 23 == 5); /* the trim from the fuses */
        CHECK(m.chip.pmic_regs[kVcn13.voltage] == 0x400 && m.chip.pmic_regs[kVcn33b.voltage] == 0xD05 &&
              m.chip.pmic_regs[kVs2Voltage] == 0x35 && m.chip.permitted(kVcn33b));
        for (bool taken : m.chip.semaphore) CHECK(!taken);
        m.wifi.stop();
        CHECK(m.chip.all_off() && !m.chip.bad);
    }
    CHECK(text.find("calibration: status 0 after 10") != std::string::npos);
    m.wifi.stop(); /* twice is harmless */
    CHECK(!m.chip.bad);

    /* Both radios: the shared part goes last. */
    CHECK(m.power.switch_on(Radio::Bluetooth) && m.chip.regs[0x18005038] == 0x74E03F75 && !m.chip.permitted(kVcn33b));
    CHECK(m.wifi.start(m.files, false) && m.chip.regs[0x18005038] == 0x74E0FFF5 && m.chip.regs[0x18052834] == 9);
    m.wifi.stop();
    CHECK(m.chip.on && m.chip.regs[0x18005038] == 0x74E03F75 && m.chip.permitted(kVcn33a) && !m.chip.permitted(kVcn33b));
    CHECK(m.chip.asleep() && m.power.wake(Radio::Bluetooth) && !m.chip.asleep());
    m.power.release(Radio::Bluetooth);
    m.power.switch_off(Radio::Bluetooth);
    CHECK(m.chip.all_off() && !m.chip.bad);

    /* A chip that hangs: nothing inside it is touched, and the next start works. */
    CHECK(m.wifi.start(m.files, false));
    m.chip.bus_closes = false;
    m.wifi.abandon();
    CHECK(!m.chip.on && !m.chip.bad && text.find("bus did not close") != std::string::npos);
    CHECK(m.mcu.service(8) == 0 && !m.chip.bad);
    m.chip.bus_closes = true;
    m.power.force_off();
    CHECK(m.chip.all_off() && m.wifi.start(m.files, false) && !m.chip.bad);
    return 0;
}

/* The chip that does not hear the request for it. On the device this was the end of Wi-Fi until the next boot. */
static int ownership() {
    {
        Machine m; /* asleep it hears nothing: it is kept awake, and one request that is lost is no failure */
        m.chip.own_needs_wake = true;
        m.chip.lost_owns = 1;
        CHECK(m.wifi.start(m.files, false) && !m.chip.bad);
        CHECK(m.chip.text.find("after 2 requests") != std::string::npos && m.wifi.stop() && m.chip.all_off());
    }
    for (const bool bluetooth : {false, true}) {
        Machine m; /* two starts without an answer, then a good one; Bluetooth is not disturbed */
        if (bluetooth) CHECK(m.power.switch_on(Radio::Bluetooth));
        m.chip.gives_own = false;
        for (int i = 0; i < 2; ++i) {
            CHECK(!m.wifi.start(m.files, false) && !m.chip.bad && m.power.on() == bluetooth && m.chip.all_off() == !bluetooth);
        }
        m.chip.gives_own = true;
        const auto off = m.chip.now;
        CHECK(m.wifi.start(m.files, false) && !m.chip.bad && (bluetooth || m.chip.now - off > 500000));
        m.wifi.stop();
        m.power.switch_off(Radio::Bluetooth);
        CHECK(m.chip.all_off() && !m.chip.bad);
    }
    return 0;
}

static int failures() {
    const auto fails = [](auto change, const char *message) {
        Machine m;
        const std::string &text = m.chip.text;
        change(m);
        const auto began = m.chip.now;
        CHECK(!m.wifi.start(m.files, true) && text.find(message) != std::string::npos);
        CHECK(m.chip.now - began < 9000000); /* Bluetooth waits 30 s for three of them */
        CHECK(!m.chip.bad && !m.wifi.running() && !m.power.on() && (!m.chip.pmic || m.chip.all_off()));
        return 0;
    };
#define FAILS(change, message)                                                                               \
    if (fails([](Machine & m) { change; }, message)) return 1
    FAILS(m.chip.pmic = false, "does not answer");
    FAILS(m.chip.regs[kRailMode] = 0, "does not follow the clock request");
    FAILS(m.chip.power_good = false, "first power switch");
    FAILS(m.chip.bus_opens = false, "bus, receive side");
    FAILS(m.chip.id_good = false, "conn_infra's id");
    FAILS(m.chip.radio_good = false, "unknown radio chip");
    FAILS(m.chip.top[0x02C] = 0x66358A10, "unknown radio chip");
    FAILS(m.chip.stuck_semaphore = 11, "semaphore 11");
    FAILS(m.chip.stuck_semaphore = 19, "semaphore 19");
    FAILS(m.chip.stuck_semaphore = 20, "bus clocks");
    FAILS(m.chip.idle_loop = false, "idle loop");
    FAILS(m.chip.gives_own = false, "ownership");
    FAILS(m.chip.window_works = false, "patch, read back");
    FAILS(m.chip.answers = false, "patch refused");
    FAILS(m.chip.patch_status = 3, "patch refused");
    FAILS(m.chip.calibration_status = 1, "calibration");
    FAILS(m.chip.calibration_status = 3, "calibration: status 3");
    FAILS(m.chip.calibration_magic ^= 1, "answer of another form");
    FAILS(m.chip.firmware_status = 1, "firmware refused");
    FAILS(m.chip.firmware_starts = false, "firmware not ready");
    FAILS(m.chip.voltage_sticks = false, "keeps the voltage code");
    /* What is not as expected is not touched at all. */
    for (int i = 0; i < 4; ++i) {
        Machine m;
        if (i < 2) m.chip.pmic_regs[kVs2Voltage] = i ? 0x36 : 0x2B;
        if (i >= 2) m.chip.pmic_regs[i == 2 ? kVcn33a.control : kVcn33b.control] = 1;
        const auto before = m.chip.pmic_regs;
        CHECK(!m.wifi.start(m.files, true) && m.chip.text.find("not touched") != std::string::npos && !m.chip.bad);
        for (const auto &[reg, value] : before) CHECK(m.chip.pmic_regs[reg] == value);
    }
    {
        Machine m; /* a power chip that is busy for a moment */
        m.chip.pmic_regs[kVs2Voltage] = 0x2C;
        m.chip.lost_writes = 2;
        CHECK(m.wifi.start(m.files, true) && m.wifi.stop() && m.chip.all_off() && !m.chip.bad);
        /* One that is gone when it is time to switch off: said, not hidden, and tried again before the next start. */
        CHECK(m.wifi.start(m.files, true));
        m.chip.dead_after = 0;
        CHECK(!m.wifi.stop() && m.chip.text.find("does not take") != std::string::npos && !m.wifi.start(m.files, true));
        CHECK(m.chip.text.find("did not go off the last time") != std::string::npos && !m.chip.bad);
        m.chip.dead_after = -1;
        CHECK(m.wifi.start(m.files, true) && m.wifi.stop() && m.chip.all_off() && !m.chip.bad);
    }
    {
        Machine m; /* Linux had switched it off, which leaves the permission of VCN33 at 3.5 V */
        m.chip.pmic_regs[kVcn33a.enable_set] = 0x8060;
        m.chip.pmic_regs[kVcn33b.enable_set] = 0x8040;
        CHECK(m.wifi.start(m.files, true) && m.wifi.stop() && m.chip.all_off() && !m.chip.bad);
    }
    {
        Machine m; /* conn_infra keeps its power */
        CHECK(m.wifi.start(m.files, true));
        m.chip.powers_down = false;
        CHECK(!m.wifi.stop() && m.chip.text.find("STAYS ON") != std::string::npos && !m.chip.bad);
    }
    {
        Machine m; /* somebody closed the gates: nothing inside is touched any more */
        CHECK(m.wifi.start(m.files, true));
        m.chip.regs[kBusSleepTx] |= 1u << 13;
        m.chip.power_changed();
        CHECK(!m.power.wake(Radio::Wifi) && !m.mcu.rings().stop() && m.wifi.stop() && !m.chip.bad && m.chip.all_off());
    }
    /* The table of rails and the list of the power chip's writes are about the same registers. */
    const auto listed = malum::mt6893_pmic::radio_write;
    for (const Rail &r : {kVcn18, kVcn13, kVcn33a, kVcn33b}) {
        const bool common = r.control == kVcn18.control || r.control == kVcn13.control;
        const uint16_t bits = common ? kCommonBits : r.control == kVcn33a.control ? kRailABits : kRailBBits;
        CHECK(listed(r.control, 2, common ? 2 : 0) && listed(r.enable_set, 0xFFFF, bits) && listed(static_cast<uint16_t>(r.mode_set + 2), 0xFFFF, bits));
        CHECK(listed(r.control, 1, 0) == common && listed(static_cast<uint16_t>(r.enable_set + 2), 0xFFFF, bits) == !common);
        CHECK(!r.voltage || listed(r.voltage, r.voltage_mask, r.voltage_code));
        CHECK(!listed(r.state, 1, 1) && !listed(kVs2Voltage, kVs2Mask, 0x35));
    }
    return 0;
}

/* Which address the station gets: the device's data first, then the firmware's, and none is an error. */
static int address() {
    const uint8_t file[6] = {2, 0x11, 0x22, 0x33, 0x44, 0x55}, firmware[6] = {0x02, 0xAA, 0xBB, 0xCC, 0xDD, 0xEE};
    for (const uint8_t first : {uint8_t{2}, uint8_t{0}, uint8_t{3}}) /* good, none, not a station's */
        for (const bool told : {false, true}) {
            Machine m;
            Buffer data = model::device_data();
            if (first == 2) data[4] = 2;
            else std::memset(&data[4], first, 6);
            CHECK2(m, m.files.data.open(view(data)));
            m.chip.capability = model::Chip::default_capability(told);
            m.chip.on_air.push_back(model::Chip::air(6, 120, model::Chip::beacon({2, 3, 4, 5, 6, 7}, 6)));
            auto test = std::make_unique<ColdTest<ColdChip>>(m.chip);
            m.chip.left_by_linux();
            const bool ok = test->run(m.files, 1);
            CHECK2(m, ok == (first == 2 || told) && m.chip.all_off() && !m.chip.bad);
            if (ok) CHECK2(m, !std::memcmp(m.chip.station, first == 2 ? file : firmware, 6));
            else CHECK2(m, m.chip.text.find("station address: NONE") != std::string::npos);
            CHECK2(m, m.chip.text.find("AA:BB") == std::string::npos);
        }
    return 0;
}

static int cold_test() {
    for (const bool linux : {false, true}) {
        Machine m;
        const std::string &text = m.chip.text;
        if (linux) m.chip.left_by_linux();
        const uint8_t bssid[6] = {2, 3, 4, 5, 6, 7};
        m.chip.on_air.push_back(model::Chip::air(6, 120, model::Chip::beacon(bssid, 6)));
        auto test = std::make_unique<ColdTest<ColdChip>>(m.chip);
        CHECK(test->run(m.files, 3) && !m.chip.bad && m.chip.all_off());
        CHECK(text.find("rail states: VCN13 0 VCN18 0 VCN33 0 0") != std::string::npos);
        CHECK(m.chip.starts == 3 && m.chip.data_parts == 3 * 12 && m.chip.channel_lists == 6 && m.chip.power_tables == 6);
        CHECK(text.find("PASSED, 3 of 3 cold starts") != std::string::npos);
    }
    for (const bool form : {false, true}) { /* the calibration is not good: the test listens all the same, and has failed */
        Machine b;
        const std::string &text = b.chip.text;
        b.chip.on_air.push_back(model::Chip::air(6, 120, model::Chip::beacon({2, 3, 4, 5, 6, 7}, 6)));
        if (form) b.chip.calibration_magic = 0;
        else b.chip.calibration_status = 1;
        auto test = std::make_unique<ColdTest<ColdChip>>(b.chip);
        CHECK(!test->run(b.files, 2) && b.chip.starts == 1 && b.chip.all_off() && !b.chip.bad);
        CHECK(text.find("NOT GOOD") != std::string::npos && text.find("Wi-Fi firmware runs after") != std::string::npos);
        CHECK(text.find("1 beacons") != std::string::npos && text.find("FAILED, 0 of 2") != std::string::npos);
        size_t copies = 0;
        for (size_t at = 0; (at = text.find("answer +0: ", at)) != std::string::npos; ++at) ++copies;
        CHECK(copies == 3);
    }
    Machine m; /* fails in the second round and stays off */
    const std::string &text = m.chip.text;
    m.chip.on_air.push_back(model::Chip::air(6, 120, model::Chip::beacon({2, 3, 4, 5, 6, 7}, 6)));
    m.chip.fail_start = 2;
    auto test = std::make_unique<ColdTest<ColdChip>>(m.chip);
    CHECK(!test->run(m.files, 3) && !m.chip.bad && m.chip.all_off() && text.find("FAILED, 1 of 3") != std::string::npos);
    Machine n; /* does not go off after the first round */
    n.chip.on_air.push_back(model::Chip::air(6, 120, model::Chip::beacon({2, 3, 4, 5, 6, 7}, 6)));
    n.chip.fail_off = 1;
    auto stuck = std::make_unique<ColdTest<ColdChip>>(n.chip);
    CHECK(!stuck->run(n.files, 3) && n.chip.starts == 1 && !n.chip.bad);
    CHECK(n.chip.text.find("no further round") != std::string::npos && n.chip.text.find("cold start 2") == std::string::npos);
    return 0;
}

static int countries() {
    uint8_t list[kChannelListBytes], power[kPowerBytes];
    encode_channels(list, country_rules("US"), false);
    const uint8_t us[] = {0x53, 0x55, 0, 0, 81, 1, 1, 1, 11, 0, 0, 0, 115, 2, 4, 36, 4, 0, 0, 0, 118, 2, 4, 52, 4, 0, 0, 0,
                          121, 2, 4, 100, 12, 0, 0, 0, 125, 2, 4, 149, 5, 0, 0, 0};
    CHECK(!std::memcmp(list, us, sizeof(us)) && !list[52]);
    encode_channels(list, country_rules("US"), true);
    CHECK(list[2] == 1 && list[8] == 0 && list[16] == 0 && list[24] == 4 && list[32] == 12 && list[40] == 0);
    const Country fr = country_rules("FR"), unknown = country_rules("XX");
    CHECK(fr.code[0] == 'F' && find_range(fr, 1, 13) && !find_range(fr, 1, 14) && !find_range(fr, 2, 144));
    CHECK(unknown.code[0] == '0' && find_range(unknown, 2, 36)->listen_only && find_range(fr, 2, 140)->radar);
    CHECK(!find_range(fr, 2, 38) && !find_range(fr, 2, 1) && !find_range(country_rules("JP"), 2, 149));
    for (const PowerTable table : {PowerTable::Legacy, PowerTable::Ax}) {
        encode_power(power, fr, table);
        const unsigned size = table == PowerTable::Legacy ? 15 : 24;
        CHECK(power[0] == 'R' && power[1] == 'F' && power[3] == 61 && power[8] == 1 && power[8 + 60 * size] == 165);
        CHECK(power[8 + 14 * size] == 36 && power[8 + 14 * size + 1] == kLoud && power[8 + 60 * size + 1] == kQuiet);
        CHECK(power[8 + 14 * size + size - 1] == 0);
        for (unsigned i = 0; i < 61; ++i) CHECK(power[8 + i * size + 1] <= kLoud && power[8 + i * size + 1] >= kQuiet);
    }
    return 0;
}

static int real_files(const std::string &directory) {
    const std::pair<File, const char *> names[] = {{File::WifiMcuRom, "soc3_0_ram_wmmcu_1a_1_hdr.bin"},
                                                   {File::WifiRom, "soc3_0_ram_wifi_1a_1_hdr.bin"},
                                                   {File::WifiPatch, "soc3_0_patch_wmmcu_1a_1_hdr.bin"},
                                                   {File::WifiMain, "WIFI_RAM_CODE_soc3_0_1a_1.bin"},
                                                   {File::BluetoothMcu, "soc3_0_ram_mcu_1a_1_hdr.bin"},
                                                   {File::BluetoothMain, "soc3_0_ram_bt_1a_1_hdr.bin"},
                                                   {File::WifiData, "WIFI"}};
    std::vector<std::pair<File, Buffer>> files;
    for (const auto &[kind, name] : names) {
        std::ifstream f(directory + "/" + name, std::ios::binary);
        files.emplace_back(kind, Buffer(std::istreambuf_iterator<char>(f), {}));
    }
    Machine m;
    const std::string &text = m.chip.text;
    m.bytes = package(files);
    CHECK(m.package.open(view(m.bytes)));
    const char *const wrong = m.files.open(m.package);
    if (wrong) std::fprintf(stderr, "%s\n", wrong);
    CHECK(!wrong && m.files.mcu_rom.offset == 0x230000 && m.files.rom.offset == 0x2B0000 && m.files.patch.count == 5696);
    CHECK(m.files.main.count == 5 && m.files.main.regions[1].address == 0x201C00 && m.files.main.regions[3].address == 0x31E000);
    MemoryImage image;
    CHECK(parse_memory_image(m.package.find(File::BluetoothMcu), image) && image.offset == 0 && image.body.count == 165328);
    CHECK(parse_memory_image(m.package.find(File::BluetoothMain), image) && image.offset == 0x100000 && image.body.count == 671768);
    m.chip.patch = m.files.patch;
    m.chip.expected.assign(m.files.main.regions, m.files.main.regions + m.files.main.count);
    m.chip.roms = {m.files.mcu_rom, m.files.rom};
    CHECK(m.wifi.start(m.files, false) && !m.chip.bad);
    std::printf("real files: parsed and loaded into the model\n");
    return 0;
}

/* A package made by pack.py. */
static int packed(const std::string &path) {
    std::ifstream f(path, std::ios::binary);
    const Buffer b(std::istreambuf_iterator<char>(f), {});
    Package p;
    CHECK(p.open(view(b)));
    for (uint32_t kind = 1; kind <= 8; ++kind) {
        const Bytes file = p.find(static_cast<File>(kind));
        CHECK(kind == 7 ? file.count == 0 : file.count == kind * 5 && file.data[0] == kind);
    }
    return 0;
}

int main(int argc, char **argv) {
    if (argc == 3) return packed(argv[2]);
    return formats() || starts() || ownership() || failures() || address() || cold_test() || countries() || (argc > 1 && real_files(argv[1]));
}

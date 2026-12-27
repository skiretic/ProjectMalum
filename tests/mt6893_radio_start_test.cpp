/* Host test of the MT6893's cold start: power, firmware files, calibration, loading, failures, power-off.
 * With a directory as argument also parses the real files of a device; it prints no contents. */
#include <fstream>
#include <iterator>
#include <memory>

#include "mt6893_connsys_cold_model.hpp"
#include "mt6893_wifi_coldtest.hpp"

using namespace malum::mt6893_wifi;
using namespace malum::mt6893_radio;
using model::Buffer;
using model::ColdChip;
using model::put32;

#define CHECK(cond)                                                                                          \
    do {                                                                                                     \
        if (!(cond)) {                                                                                       \
            std::fprintf(stderr, "FAIL %s:%d: %s\n%s", __FILE__, __LINE__, #cond, text.c_str());             \
            return 1;                                                                                        \
        }                                                                                                    \
    } while (0)

static Bytes view(const Buffer &b) { return {b.data(), static_cast<uint32_t>(b.size())}; }

/* Made-up files in the real formats. */
static Buffer filler(size_t n, uint8_t seed) {
    Buffer b(n);
    for (size_t i = 0; i < n; ++i) b[i] = static_cast<uint8_t>(seed + i * 7 + i / 251);
    return b;
}
static Buffer rom(uint32_t address, size_t n, uint8_t seed) {
    Buffer b(48);
    put32(b, 24, address);
    const Buffer body = filler(n, seed);
    b.insert(b.end(), body.begin(), body.end());
    return b;
}
static Buffer patch() {
    Buffer b(30);
    b[26] = 1;
    const Buffer body = filler(5698, 9);
    b.insert(b.end(), body.begin(), body.end());
    return b;
}
struct MainPart {
    uint32_t address, bytes;
    uint8_t features;
};
static Buffer main_file(const std::vector<MainPart> &parts) {
    Buffer b;
    for (const MainPart &p : parts) {
        const Buffer body = filler(p.bytes, static_cast<uint8_t>(p.address >> 12));
        b.insert(b.end(), body.begin(), body.end());
    }
    b.resize(b.size() + 0x6C, 'v');
    for (const MainPart &p : parts) {
        const size_t at = b.size();
        b.resize(at + 40);
        put32(b, at + 16, p.address);
        put32(b, at + 20, p.bytes);
        b[at + 24] = p.features;
    }
    b.resize(b.size() + 36);
    b[b.size() - 34] = static_cast<uint8_t>(parts.size());
    return b;
}
static const std::vector<MainPart> kParts = {{0x00104000, 0x1650, 0}, {0x00201C00, 0x1401, 0}, {0x00404000, 0x72E0, 0},
                                         {0xF031E000, 0x8000, 0x80}, {0xF03C1800, 0x3003, 0x80}};
static Buffer device_data() {
    Buffer b(256);
    const uint8_t address[6] = {2, 0x11, 0x22, 0x33, 0x44, 0x55};
    std::memcpy(&b[4], address, 6);
    for (uint8_t id = 0; id < 12; ++id) {
        const uint8_t n = id == 0 ? 3 : static_cast<uint8_t>(50 + id);
        b.push_back(id);
        b.push_back(n);
        b.push_back(0);
        b.insert(b.end(), n, id);
    }
    b.resize(b.size() + 100);
    return b;
}
static Buffer package(const std::vector<std::pair<File, Buffer>> &files) {
    Buffer b(16 + files.size() * 16);
    std::memcpy(&b[0], "MRADIO01", 8);
    put32(b, 8, static_cast<uint32_t>(files.size()));
    for (size_t i = 0; i < files.size(); ++i) {
        const size_t at = 16 + i * 16;
        put32(b, at, static_cast<uint32_t>(files[i].first));
        put32(b, at + 4, static_cast<uint32_t>(b.size()));
        put32(b, at + 8, static_cast<uint32_t>(files[i].second.size()));
        put32(b, at + 12, crc32(view(files[i].second)));
        b.insert(b.end(), files[i].second.begin(), files[i].second.end());
    }
    put32(b, 12, static_cast<uint32_t>(b.size()));
    return b;
}
static const std::string text;

static Buffer good_package() {
    return package({{File::WifiMcuRom, rom(0xF0230000, 1001, 1)},
                    {File::WifiRom, rom(0xF02B0000, 5000, 2)},
                    {File::WifiPatch, patch()},
                    {File::WifiMain, main_file(kParts)},
                    {File::WifiData, device_data()}});
}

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

static int failures() {
    const auto fails = [](auto change, const char *message) {
        Machine m;
        const std::string &text = m.chip.text;
        change(m);
        CHECK(!m.wifi.start(m.files, true) && text.find(message) != std::string::npos);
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
    /* Only our rails, only their values. Never the converter that feeds the processors. */
    std::map<uint32_t, unsigned> allowed;
    for (uint32_t reg = 0; reg < 0x10000; ++reg)
        for (uint16_t value : {0, 1, 2, 3, 0x35, 0x36, 0x40, 0x60, 0xF0, 0x400, 0x500, 0xD00, 0xF00, 0xFFFF})
            for (uint16_t mask : {1, 2, 3, 4, 0x7F, 0xF, 0xF00, 0xF0F, 0xFFFF})
                allowed[reg] += rail_write_allowed(static_cast<uint16_t>(reg), mask, value);
    std::erase_if(allowed, [](const auto &r) { return !r.second; });
    CHECK(allowed.size() == 17 && !allowed.count(0x18B4) && !allowed.count(0x2010) && !allowed.count(0x188E));
    CHECK(allowed[0x202E] == 1 && allowed[0x1F98] == 1 && allowed[0x1F9C] == 1 && !rail_write_allowed(0x1BE2, 1, 1));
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
    return formats() || starts() || failures() || cold_test() || countries() || (argc > 1 && real_files(argv[1]));
}

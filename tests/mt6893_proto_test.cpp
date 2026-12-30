// SPDX-License-Identifier: MIT
/* Host unit test of the MT6893 microSD and USB encodings: command words, clock divider, DMA descriptors, clock and
 * supply helpers, USB roles and the plan of periodic endpoints. The expected numbers are worked out by hand from the register layout, not taken from the code. */
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <initializer_list>

#include "mt6893_msdc_proto.hpp"
#include "mt6893_sd_power_proto.hpp"
#include "mt6893_usb_proto.hpp"
#include "mt6893_write_window.hpp"

#define CHECK(cond)                                                                                          \
    do {                                                                                                     \
        if (!(cond)) {                                                                                       \
            std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);                             \
            return 1;                                                                                        \
        }                                                                                                    \
    } while (0)

static int test_commands() {
    using namespace malum::mt6893_msdc;
    CHECK(encode_cmd(0u, RespType::None) == 0u);
    CHECK(encode_cmd(8u, RespType::R1) == 0x88u);
    CHECK(encode_cmd(2u, RespType::R2) == 0x102u);
    CHECK(encode_cmd(41u, RespType::R3) == 0x1A9u);
    CHECK(encode_cmd(7u, RespType::R1b) == 0x387u);
    CHECK(encode_cmd(12u, RespType::R1b) == 0x438Cu); /* bit 14: stop command */
    CHECK(encode_data_cmd(17u, false, 512u, 1u) == 0x02000891u);
    CHECK(encode_data_cmd(18u, false, 512u, 128u) == 0x02001092u);
    CHECK(encode_data_cmd(24u, true, 512u, 1u) == 0x02002898u);
    CHECK(encode_data_cmd(25u, true, 512u, 2u) == 0x02003099u);
    CHECK(encode_data_cmd(51u, false, 8u, 1u) == 0x000808B3u);
    CHECK(encode_data_cmd(17u, false, 0u, 1u) == 0u);
    CHECK(encode_data_cmd(17u, false, 4096u, 1u) == 0u); /* 12-bit field */
    CHECK(encode_data_cmd(17u, false, 512u, 0u) == 0u);
    CHECK(kPatch0 == 0x403C0446u);
    CHECK(patch1(true) == 0xFFFF4309u && patch1(false) == 0xFFFE4309u);
    CHECK(patch2(0x00008000u) == 0x1000000Eu && patch2(0x20000000u) == 0x3000000Eu);
    CHECK(!r1_write_finished(0x700u + 0x600u) && r1_write_finished(0x900u) && !r1_write_finished(0x800u));
    return 0;
}

static int test_clock() {
    using namespace malum::mt6893_msdc;
    CHECK(clock_div(182000000u, 400000u) == 114u && card_hz(182000000u, 114u) == 399122u);
    CHECK(clock_div(182000000u, 50000000u) == 1u && card_hz(182000000u, 1u) == 45500000u);
    CHECK(clock_div(200000000u, 50000000u) == 1u && clock_div(200000001u, 50000000u) == 2u);
    CHECK(clock_div(182000000u, 1u) == kCfgDivMax && clock_div(0u, 400000u) == kCfgDivMax);
    for (uint32_t hz = 100000u; hz < 60000000u; hz += 99991u)
        CHECK(card_hz(182000000u, clock_div(182000000u, hz)) <= hz);
    /* Linux's DDR50 setting (mode 2, divider 0) and the HS400 bit go, the other bits stay. */
    CHECK(cfg_with_div(0x00600093u, 114u) == 0x00007293u);
    CHECK((cfg_with_div(0x00007293u, 0u) | kCfgModeDdr) == 0x00200093u); /* DDR at source / 4 */
    CHECK(top_control(0u) == 0xA000u && top_control(21u) == 0xAA80u && top_cmd(21u) == 0xAA0u);
    CHECK(bus_us(65536u, 45500000u, 4u, false) == 2880u && bus_us(65536u, 45500000u, 4u, true) == 1440u);
    CHECK(bus_us(512u, 0u, 4u, true) == 0u);
    struct Window {
        uint32_t good, delay, steps;
        bool ok;
    };
    for (const Window &w : {Window{~0u, 10u, 32u, true},
                            {0u, 0u, 0u, false},
                            {0xFFu, 2u, 8u, true},
                            {0x7Fu, 2u, 7u, false},
                            {0xFF000000u, 28u, 8u, true},
                            {0x00FF0FFFu, 4u, 12u, true},
                            {0x3FFF000Fu, 23u, 14u, true},
                            {0x55555555u, 0u, 1u, false}}) {
        uint32_t delay = 99u, steps = 99u;
        CHECK(choose_delay(w.good, delay, steps) == w.ok && delay == w.delay && steps == w.steps);
    }
    CHECK(malum::mt6893_sd::pll_hz(84u << 14) == 2184000000ULL);
    CHECK(malum::mt6893_sd::pll_hz((2u << 24) | 0xEC4ECu) == 383999877ULL ||
          malum::mt6893_sd::pll_hz((2u << 24) | 0xEC4ECu) == 383999878ULL);
    CHECK(malum::mt6893_sd::pll_hz((84u << 14) | (1u << 24) | (1u << 31)) == 1092000000ULL);
    return 0;
}

static uint32_t sum16(const void *p) {
    uint8_t bytes[16];
    std::memcpy(bytes, p, sizeof(bytes));
    uint32_t sum = 0u;
    for (const uint8_t b : bytes)
        sum += b;
    return sum & 0xFFu;
}

static int test_descriptors() {
    using namespace malum::mt6893_msdc;
    DescriptorSet set;
    std::memset(&set, 0xAA, sizeof(set));
    /* Descriptors above 4 GiB, data above 8 GiB: the high address bits go into the info words. */
    CHECK(build_descriptors(set, 0x1C0004000ULL, 0x2F0010000ULL, 65536u));
    CHECK((set.first.info & 0xFFFF00FFu) == 0x11000003u);
    CHECK(set.first.next == 0xC0004040u && set.first.ptr == 0xC0004080u && set.first.length == 0u);
    CHECK((set.buffer.info & 0xFFFF00FFu) == 0x20000001u);
    CHECK(set.buffer.next == 0u && set.buffer.ptr == 0xF0010000u && set.buffer.length == 0x10000u);
    CHECK(sum16(&set.first) == 0xFFu && sum16(&set.buffer) == 0xFFu);
    CHECK(set.end.info == 0u && set.end.next == 0u && set.end.ptr == 0u);

    CHECK(!build_descriptors(set, 0x1C0004000ULL, 0x1C0010000ULL, 0u));
    CHECK(!build_descriptors(set, 0x1C0004000ULL, 0x1C0010000ULL, kMaxChunkBlocks * kBlockSize + 1u));
    CHECK(!build_descriptors(set, 0x1C0004004ULL, 0x1C0010000ULL, 512u));
    CHECK(!build_descriptors(set, 0x1C0004000ULL, 0x1C0010020ULL, 512u));
    CHECK(!build_descriptors(set, 0x1C0004000ULL, 0xFFFFFFE00ULL, 512u + 64u)); /* runs past 64 GiB */
    CHECK(!build_descriptors(set, 0x1000000000ULL, 0x1C0010000ULL, 512u));
    return 0;
}

static int test_checks() {
    using namespace malum::mt6893_msdc;
    const uint8_t digits[] = {'1', '2', '3', '4', '5', '6', '7', '8', '9'};
    CHECK(crc32(0u, digits, 9u) == 0xCBF43926u); /* the published check value */
    CHECK(crc32(crc32(0u, digits, 4u), digits + 4, 5u) == 0xCBF43926u);
    CHECK(!check_list("-v xmalum_sd_check=0:1 malum_sd_check2=0:1") && !check_list(nullptr));
    const char *list = check_list("-v malum_sd_check=0:34,990:10,991:10,0:1 rd=md0");
    uint64_t lba = 0u, count = 0u;
    CHECK(next_check(list, 1000u, lba, count) && lba == 0u && count == 34u);
    CHECK(next_check(list, 1000u, lba, count) && lba == 990u && count == 10u);
    CHECK(!next_check(list, 1000u, lba, count)); /* past the end of the card */
    for (const char *bad : {"", "5", "5:", ":5", "5:0", "1000:1", "x", " 0:1", "9999999999999:1"}) {
        list = bad;
        CHECK(!next_check(list, 1000u, lba, count));
    }
    list = "0:1 5:1";
    CHECK(next_check(list, 1000u, lba, count) && !next_check(list, 1000u, lba, count));
    return 0;
}

static int test_supplies_and_pins() {
    using namespace malum::mt6893_sd;
    const uint8_t digits[] = {'1', '2', '3', '4', '5', '6', '7', '8', '9'};
    CHECK(crc8(digits, sizeof(digits)) == 0xF4u); /* the published check value of CRC-8, polynomial 7 */
    uint8_t frame[kLdoWriteBytes];
    ldo_write_frame(kLdo3Voltage, kLdo3At3v3, frame);
    const uint8_t covered[] = {0xC8u, 0x09u, 0xD0u};
    CHECK(frame[0] == 0x09u && frame[1] == 0xD0u && frame[2] == crc8(covered, 3u) && frame[3] == 0u);
    const uint8_t reply_covered[] = {0xC9u, 0x0Bu, 0x44u};
    uint8_t reply[kLdoReadBytes] = {0x44u, crc8(reply_covered, 3u)};
    CHECK(ldo_read_valid(kLdo5Control, reply));
    CHECK(!ldo_read_valid(kLdo3Control, reply)); /* the CRC covers the register number */
    reply[0] ^= 1u;
    CHECK(!ldo_read_valid(kLdo5Control, reply));

    CHECK(gicd_disable_reg(kI2c5Interrupt) == 0x190u && gicd_bit(kI2c5Interrupt) == 0x00200000u);
    CHECK(pin_mode_reg(51u) == 0x360u && pin_mode_reg(56u) == 0x370u && pin_input_reg(23u) == 0x200u);
    CHECK(pin_mode(0x00005000u, 51u) == 5u && pin_mode(0x7u, 56u) == 7u);
    return 0;
}

static int test_usb_roles() {
    using namespace malum::mt6893_usb;
    /* Values read on the device while Linux had the port in each role. */
    CHECK(port_is_host(0xACCu) && !port_is_host(0x18C8u) && !port_is_host(0xACFu));
    CHECK(port_off(0x18C8u) == 0x8CBu && port_host(0x18C8u) == 0xACCu && port_host(0xACCu) == 0xACCu);
    CHECK(phy_is_host(0x3624u) && !phy_is_host(0x3424u) && phy_host(0x3426u) == 0x3624u);
    CHECK(gicd_word(kGicdEnabled, kXhciInterrupt) == 0x110u && gicd_bit(kXhciInterrupt) == 2u);
    CHECK(gicd_route(kXhciInterrupt) == 0x6408u);
    CHECK(dma_in_ram(0x140000000u, 0x1000u) && dma_in_ram(0x1FFFFF000u, 0x1000u));
    CHECK(!dma_in_ram(0x1FFFFF000u, 0x1001u) && !dma_in_ram(0x13FFFFFFFu, 1u) &&
          !dma_in_ram(0x150000000u, ~0ull));
    CHECK(dma_in_ram(0x4AF04000u, 1u) && !dma_in_ram(0x4AF03FFFu, 1u) && dma_in_ram(0x23FFFF000u, 0x1000u) &&
          !dma_in_ram(0x23FFFF000u, 0x1001u) && dma_in_ram(0x80000000u, 0xFB00000u) && !dma_in_ram(0x80000000u, 0xFB00001u) &&
          !dma_in_ram(0xBC000000u, 0x40u) && !dma_in_ram(0x7E3B0000u, 0x40u) && dma_in_ram(0x200100000u, 0x1000u));
    return 0;
}

static int test_usb_plan() {
    using namespace malum::mt6893_usb;
    PeriodicPlan plan = {};
    const uint32_t high[3] = {3u << 20, 0u, 0u}, full_behind_hub[3] = {1u << 20, 0u, 1u},
                   full[3] = {1u << 20, 0u, 0u};
    const uint32_t hub[2] = {0x000B0000u, 0x0001003Eu}, keyboard[2] = {0x00060000u, 0x0008003Eu};
    const uint32_t bulk[2] = {0u, 0x02000036u}, video[2] = {0u, 0x0400022Eu},
                   audio[2] = {0x00030000u, 0x00C0002Eu};
    CHECK(plan_periodic(high, hub, 0u, plan) && plan.word5 == 1u && plan.word6 == 0u);
    CHECK(plan_periodic(high, hub, 65u, plan) && plan.word6 == 1u);
    CHECK(plan_periodic(high, video, 7u, plan) && plan.word5 == 3u && plan.word6 == 0u);
    /* One complete-split and two spare ones. The fifth endpoint goes to the next frame. */
    CHECK(plan_periodic(full_behind_hub, keyboard, 1u, plan) && plan.word5 == 0x301u && plan.word6 == 1u);
    CHECK(plan_periodic(full_behind_hub, keyboard, 4u, plan) && plan.word5 == 0x301u && plan.word6 == 8u);
    /* 192 bytes take two microframes. */
    CHECK(plan_periodic(full_behind_hub, audio, 0u, plan) && plan.word5 == 0x401u && plan.word6 == 0u);
    CHECK(plan_periodic(full, keyboard, 3u, plan) && plan.word5 == 1u && plan.word6 == 0u);
    CHECK(!plan_periodic(high, bulk, 0u, plan));
    return 0;
}

static const char *g_boot_arg;
/* As the kernel: a number is stored as a 32-bit integer, everything else as text. */
static int parse_boot_arg(const char *, void *to, int size) {
    if (!g_boot_arg) return 0;
    const size_t digits = std::strspn(g_boot_arg, "0123456789");
    if (digits != 0u && g_boot_arg[digits] == 0) {
        const uint32_t value = static_cast<uint32_t>(std::atoi(g_boot_arg));
        std::memcpy(to, &value, sizeof(value));
    } else {
        const size_t n = std::min(std::strlen(g_boot_arg), static_cast<size_t>(size - 1));
        std::memcpy(to, g_boot_arg, n);
        static_cast<char *>(to)[n] = 0;
    }
    return 1;
}

static int test_usb_mode() {
    using namespace malum::mt6893_usb;
    const struct {
        const char *arg;
        UsbMode mode;
    } cases[] = {{nullptr, UsbMode::On},      {"0", UsbMode::Off},
                 {"1", UsbMode::On},          {"poll", UsbMode::Polled},
                 {"noplan", UsbMode::NoPlan}, {"nothing", UsbMode::On},
                 {"112", UsbMode::On},        {"", UsbMode::On}};
    for (const auto &c : cases) {
        g_boot_arg = c.arg;
        CHECK(usb_mode(parse_boot_arg) == c.mode);
    }
    return 0;
}

int main() {
    if (test_commands() || test_clock() || test_descriptors() || test_checks() || test_supplies_and_pins() ||
        test_usb_roles() || test_usb_plan() || test_usb_mode())
        return 1;
    std::puts("mt6893 encodings: ok");
    return 0;
}

/* The card for the first stage, with the kernel extension's driver. Included by bare.cpp and, with the chip model behind the
 * driver, by tests/mt6893_sd_driver.cpp. Before it: bare.h, store.h, the driver files, g_bounce and g_descriptors, and
 * dma_address(), the address that the controller sees. */

namespace {
constexpr uint32_t kSmallBlocks = 128u; /* what fits into g_bounce */

void use_buffer(uint8_t *at) noexcept {
    mt6893_msdc::g_ctl.bounce_va = at;
    mt6893_msdc::g_ctl.bounce.phys = dma_address(at);
}

/* The bootloader does not use this bus, and the driver refuses one without timing. These are the values that Linux calculates
 * for 400 kHz from 124.8 MHz / 5 (i2c-mt65xx.c). If the bus still gets 26 MHz it is slower, which the card supplies allow. */
bool give_i2c5_its_timing() noexcept {
    using namespace mt6893_i2c;
    constexpr uint32_t kI2c5 = static_cast<uint32_t>(Bus::I2c5);
    State::Channel &c = g_state.bus[kI2c5];
    if (!map(c, kInfo[kI2c5])) return false;
    open_clocks(c, kInfo[kI2c5]);
    if (!mt6893_i2c::gate_running(kInfo[kI2c5].gate) || !mt6893_i2c::gate_running(kGateApDma)) return false;
    if (c.regs.rd16(kI2cTiming) != 0u && c.regs.rd16(kI2cLowTiming) != 0u) return true;
    constexpr uint16_t kValues[] = {0x001Bu, 0x1201u, 0x0023u, 0u,
                                    0x100Au, 0u,      0u}; /* in the order of kI2cTimingRegs */
    static_assert(sizeof(kValues) / sizeof(kValues[0]) == sizeof(kI2cTimingRegs) / sizeof(kI2cTimingRegs[0]));
    for (uint32_t i = 0u; i < sizeof(kValues) / sizeof(kValues[0]); ++i)
        c.regs.wr16(kI2cTimingRegs[i], kValues[i]);
    return true;
}
} // namespace

extern "C" uint64_t card_start(void) {
    using namespace mt6893_msdc;
    use_buffer(g_bounce);
    g_ctl.descriptors_va = &g_descriptors;
    g_ctl.descriptors.phys = dma_address(&g_descriptors);
    if (!g_ctl.regs.map(kMsdcPhys, kMsdcSize) || !g_ctl.top.map(kMsdcTopPhys, kMsdcSize) ||
        !give_i2c5_its_timing() || !start_card())
        return 0u;
    return g_ctl.block_count;
}

/* Straight to where the data belongs if the controller can: with the MMU off a second copy takes longer than the card. */
extern "C" int card_read(void *, uint64_t sector, uint32_t count, void *to) {
    using namespace mt6893_msdc;
    auto *out = static_cast<uint8_t *>(to);
    const bool direct = (reinterpret_cast<uintptr_t>(out) & 63u) == 0u;
    bool ok = true;
    while (ok && count != 0u) {
        const uint32_t most = direct ? kMaxChunkBlocks : kSmallBlocks, n = count < most ? count : most;
        if (direct) use_buffer(out);
        ok = transfer_blocks(sector, n, false);
        for (uint32_t i = 0u; ok && !direct && i < n * kBlockSize; ++i)
            out[i] = g_bounce[i];
        sector += n;
        count -= n;
        out += n * kBlockSize;
    }
    use_buffer(g_bounce);
    return !ok;
}

/* The driver's own write window is the guard: it covers the two copies of the state, and only during this call. */
extern "C" int card_write_state(uint64_t first, uint32_t at, const void *sector) {
    using namespace mt6893_msdc;
    if (first < 34u || at > STORE_STATE_AT(1u)) return 1;
    for (uint32_t i = 0u; i < kBlockSize; ++i)
        g_bounce[i] = static_cast<const uint8_t *>(sector)[i];
    g_ctl.window.first = first;
    g_ctl.window.last = first + STORE_STATE_AT(1u);
    g_ctl.window.open = true;
    const bool ok = transfer_blocks(first + at, 1u, true);
    g_ctl.window = {};
    return !ok;
}

/* Nothing may move any more when the next system starts. The card keeps its power; both systems restart it themselves. */
extern "C" void card_stop(void) {
    using namespace mt6893_msdc;
    if (g_ctl.source_hz == 0u) return;
    (void)stop_dma();
    clear_bits(kRegCfg, kCfgClockOn);
}

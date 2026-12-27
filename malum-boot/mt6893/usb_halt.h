/* Part of loader.c, separate for tests/mt6893_loader_test.c. Needs REG, ticks, puts_, put and hex.
 *
 * Linux leaves its USB host controller running over kexec: its driver has no shutdown. It would go on writing events
 * and data into memory that is about to be the kernel's. Halt it, whether macOS drives the port or not. Only that: no
 * reset, and the port keeps its role and its 5 V. A register access without the block's clocks may never return, and
 * a controller without its clocks or power writes nothing. Bits as in malum-kext/mt6893_usb_proto.hpp. */
static void halt_xhci(uint64_t freq) {
    const uint32_t gates = REG(INFRA_PA + 0xac), mux = REG(TOPCK_PA + 0xa0), host_mux = REG(TOPCK_PA + 0xb0);
    puts_("[loader] xHCI: gates "); hex(gates); put(' '); hex(mux); put(' '); hex(host_mux);
    if (gates & 0x80000002 || mux & 0x80000000 || host_mux & 0x80) { puts_(", no clock\n"); return; }
    const uint32_t power = REG(IPPC_PA + 0x04);
    puts_(" power "); hex(power);
    if (power & 1) { puts_(", off\n"); return; }
    const uint32_t length = REG(XHCI_PA) & 0xff;
    if (length < 0x20 || length > 0x80) { puts_(", unknown: "); hex(length); put('\n'); return; }
    const uint64_t command = XHCI_PA + length, status = command + 4;
    puts_(" command "); hex(REG(command)); puts_(" status "); hex(REG(status));
    REG(command) = REG(command) & ~1u;              /* Run/Stop */
    const uint64_t start = ticks();                 /* HCHalted. The specification allows it 16 ms */
    while (!(REG(status) & 1) && ticks() - start < freq / 50) {}
    puts_(" -> "); hex(REG(command)); put(' '); hex(REG(status));
    puts_(REG(status) & 1 ? ", halted\n" : ", STILL RUNNING\n");
}

/* SPDX-License-Identifier: MIT
 *
 * Part of loader.c, separate for tests/mt6893_loader_test.c. Needs REG, ticks, puts_, put and hex.
 *
 * Linux leaves its USB host controller running over kexec: its driver has no shutdown. It would go on writing events
 * and data into memory that is about to be the kernel's. Halt it, whether macOS drives the port or not. Only that: no
 * reset, and the port keeps its role and its 5 V. The same goes for the queues of the device controller, which run if
 * Linux has a USB gadget and a computer on the port. A register access without the block's clocks may never return, and
 * a controller without its clocks or power writes nothing. Bits as in
 * drivers/experimental/mt6893/mt6893_usb_proto.hpp, from Linux's drivers/usb/mtu3/mtu3_hw_regs.h (GPL-2.0). No code taken. */
static int usb_clocks_on(void) {
    const uint32_t gates = REG(INFRA_PA + 0xac), mux = REG(TOPCK_PA + 0xa0), host_mux = REG(TOPCK_PA + 0xb0);
    puts_("[loader] USB: gates ");
    hex(gates);
    put(' ');
    hex(mux);
    put(' ');
    hex(host_mux);
    if (gates & 0x80000002 || mux & 0x80000000 || host_mux & 0x80) {
        puts_(", no clock\n");
        return 0;
    }
    put('\n');
    return 1;
}

static void halt_xhci(uint64_t freq) {
    const uint32_t power = REG(IPPC_PA + 0x04);
    puts_("[loader] xHCI: power ");
    hex(power);
    if (power & 1) {
        puts_(", off\n");
        return;
    }
    const uint32_t length = REG(XHCI_PA) & 0xff;
    if (length < 0x20 || length > 0x80) {
        puts_(", unknown: ");
        hex(length);
        put('\n');
        return;
    }
    const uint64_t command = XHCI_PA + length, status = command + 4;
    puts_(" command ");
    hex(REG(command));
    puts_(" status ");
    hex(REG(status));
    REG(command) = REG(command) & ~1u; /* Run/Stop */
    const uint64_t start = ticks();    /* HCHalted. The specification allows it 16 ms */
    while (!(REG(status) & 1) && ticks() - start < freq / 50) {
    }
    puts_(" -> ");
    hex(REG(command));
    put(' ');
    hex(REG(status));
    puts_(REG(status) & 1 ? ", halted\n" : ", STILL RUNNING\n");
}

static void stop_gadget_queues(uint64_t freq) {
    const uint32_t power = REG(IPPC_PA + 0x08), port = REG(IPPC_PA + 0x50);
    puts_("[loader] USB device side: power ");
    hex(power);
    puts_(" port ");
    hex(port);
    if (power & 1 || port & 4) {
        puts_(", off\n");
        return;
    }
    const uint64_t mac = XHCI_PA + 0x1000;
    const uint32_t info = REG(mac + 0xc10); /* number of endpoints: out in 12:8, in in 4:0 */
    puts_(" endpoints ");
    hex(info);
    for (uint32_t in = 0; in < 2; ++in) {
        const uint32_t count = (in ? info : info >> 8) & 31;
        for (uint32_t i = 0; i < count && i < 15; ++i) {
            const uint64_t control = mac + (in ? 0x510 : 0x610) + i * 0x10;
            if (!(REG(control) & 0x8000)) continue; /* not active */
            REG(control) = 4;                       /* stop */
            const uint64_t start = ticks();
            while (REG(control) & 0x8000 && ticks() - start < freq / 1000) {
            }
            puts_(in ? " in " : " out ");
            hex(i + 1);
            puts_(REG(control) & 0x8000 ? " STILL RUNNING" : " stopped");
        }
    }
    put('\n');
}

static void halt_usb(uint64_t freq) {
    if (!usb_clocks_on()) return;
    halt_xhci(freq);
    stop_gadget_queues(freq);
}

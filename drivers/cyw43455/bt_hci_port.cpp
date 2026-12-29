#include "bt_hci_port.hpp"

#include "bt_hci.hpp"
#include "bt_link_stats.hpp"
#include "bt_packets.hpp"
#include "bt_serial_port.hpp"
#include "malum_platform.hpp"
#include "vma2_kpi.hpp"

namespace malum::bt {

namespace {

constexpr uint32_t kSeen = 48u;
constexpr uint64_t kReportUs = 30000000u;

struct HciPort : SerialPort {
    HciRadio *radio;
    IOSimpleLock *wake_lock; // Also taken in interrupt handlers.
    bool wake_pending;       // Under wake_lock.
    uint32_t wake_event, prepare_chan;

    // Under the port's lock.
    bool prepare_wanted, prepare_done, prepared;
    bool gone; // No controller any more, and no worker.
    uint32_t
        epoch; // Changes when the port is opened, closed or emptied: what the worker holds is then stale.

    // The worker's own.
    bool running;
    bool resetting, reset_answered; // Bringing the link in step: only that answer counts.
    uint32_t held_bytes, held_epoch;
    uint8_t held[kMaxPacketBytes];
    uint32_t restarts, dropped, bad_bytes;
    uint64_t packets_in, packets_out;
    uint16_t seen[kSeen]; // Vendor commands answered here, each logged once.
    uint32_t seen_count;
    LinkStats stats;
    LinkJournal journal;
    RestartLimit limit;
    uint32_t refused_said;
    uint64_t reported_us, reported_packets, last_pass_us, longest_pass_us;
};

void wake(HciPort *s) noexcept {
    const bool interrupts = kpi_ml_set_interrupts_enabled(false);
    kpi_IOSimpleLockLock(s->wake_lock);
    s->wake_pending = true;
    (void)kpi_thread_wakeup_prim(&s->wake_event, true, 0);
    kpi_IOSimpleLockUnlock(s->wake_lock);
    kpi_ml_set_interrupts_enabled(interrupts);
}

// Sleeps until wake() or the time is up.
void wait(HciPort *s, uint32_t us) noexcept {
    uint64_t now = 0, delta = 0;
    kpi_clock_get_uptime(&now);
    kpi_nanoseconds_to_absolutetime(us * 1000ull, &delta);
    const bool interrupts = kpi_ml_set_interrupts_enabled(false);
    kpi_IOSimpleLockLock(s->wake_lock);
    const bool waiting = !s->wake_pending && kpi_assert_wait_deadline(&s->wake_event, kThreadUnint,
                                                                      now + delta) == kThreadWaiting;
    s->wake_pending = false;
    kpi_IOSimpleLockUnlock(s->wake_lock);
    kpi_ml_set_interrupts_enabled(interrupts);
    if (waiting) (void)kpi_thread_block(nullptr);
}

// Under the port's lock. False: no room, or nobody is listening.
bool give(HciPort *s, const uint8_t *packet, uint32_t bytes) noexcept {
    if (!s->acquired || !s->active || s->preparing || kRxRingSize - s->rx_count < bytes) return false;
    rx_put_locked(s, packet, bytes);
    rx_announce_locked(s);
    return true;
}

void on_packet(void *context, const uint8_t *packet, uint32_t bytes) noexcept {
    auto *s = static_cast<HciPort *>(context);
    if (s->resetting) {
        if (bytes == 7u && packet[0] == 4u && packet[1] == 0x0eu && packet[4] == 0x03u && packet[5] == 0x0cu)
            s->reset_answered = packet[6] == 0u;
        return;
    }
    ++s->packets_in;
    s->stats.got(packet, bytes, now_usec());
    s->journal.note(packet, bytes);
    uint8_t settled[kSettledBytes], list[kCommandListBytes];
    if (settle_refusal(packet, bytes, settled)) packet = settled; // The log names the refusal once.
    if (name_settings(packet, bytes, list)) packet = list;
    kpi_IOLockLock(s->lock);
    if (!give(s, packet, bytes)) ++s->dropped;
    kpi_IOLockUnlock(s->lock);
}

bool start_radio(HciPort *s) noexcept {
    const RadioEvents events{s, on_packet, [](void *context) { wake(static_cast<HciPort *>(context)); }};
    for (unsigned attempt = 1; attempt <= 2; ++attempt) {
        if (s->radio->start(events)) {
            s->limit.up(now_usec());
            return s->running = true;
        }
        klog("[MALUM-BT] the controller does not start (attempt %u of 2)\n", attempt);
    }
    return s->running = false;
}

bool reset_controller(HciPort *s) noexcept {
    constexpr uint8_t kReset[]{1, 0x03, 0x0c, 0};
    s->resetting = true;
    s->reset_answered = false;
    bool sent = false, alive = true;
    const uint64_t start = now_usec();
    while (alive && !s->reset_answered && now_usec() - start < 1000000u) {
        if (!sent) sent = s->radio->send(kReset, sizeof(kReset));
        alive = s->radio->service();
        if (!s->reset_answered) kpi_IOSleep(1);
    }
    s->resetting = false;
    return s->reset_answered;
}

bool restart_radio(HciPort *s) noexcept {
    ++s->restarts;
    s->radio->stop();
    s->running = false;
    if (!s->limit.again(now_usec())) {
        klog("[MALUM-BT] the controller died %u times in a row\n", s->limit.in_a_row);
        return false;
    }
    return start_radio(s);
}

// For a new client, whatever the last one left behind.
bool bring_in_step(HciPort *s) noexcept {
    s->held_bytes = 0;
    if (s->running && reset_controller(s)) return true;
    klog("[MALUM-BT] no answer to HCI_Reset; restarting the controller\n");
    return restart_radio(s) && reset_controller(s);
}

// Under the port's lock: takes one whole packet out of the ring. False: there is none yet.
bool take_packet(HciPort *s) noexcept {
    const auto at = [s](uint32_t i) { return s->tx_buf[(s->tx_head + i) % kTxRingSize]; };
    while (s->tx_count) {
        uint8_t head[5];
        const uint32_t count = s->tx_count < sizeof(head) ? s->tx_count : sizeof(head);
        for (uint32_t i = 0; i < count; ++i)
            head[i] = at(i);
        uint32_t bytes = packet_bytes(head, count);
        const bool bad = bytes == kBadPacket;
        if (bad) bytes = 1; // Look for the next packet from the next byte on.
        if (!bytes || bytes > s->tx_count) return false;
        for (uint32_t i = 0; i < bytes; ++i)
            s->held[i] = at(i);
        s->tx_head = (s->tx_head + bytes) % kTxRingSize;
        s->tx_count -= bytes;
        tx_update_state_locked(s);
        if (bad) {
            if (!s->bad_bytes++) klog("[MALUM-BT] macOS's stream lost its framing at type %u\n", head[0]);
            continue;
        }
        s->held_bytes = bytes;
        s->held_epoch = s->epoch;
        return true;
    }
    return false;
}

void note_vendor(HciPort *s, const uint8_t *command) noexcept {
    const uint16_t opcode = command_opcode(command);
    for (uint32_t i = 0; i < s->seen_count; ++i)
        if (s->seen[i] == opcode) return;
    if (s->seen_count == kSeen) return;
    s->seen[s->seen_count++] = opcode;
    klog("[MALUM-BT] vendor command %04x (%u bytes) answered here: %s\n", opcode, command[3],
         opcode == kChipQuery ? "chip" : "unknown");
}

// Sends what macOS has written. True if something moved.
bool send_packets(HciPort *s) noexcept {
    bool moved = false;
    for (unsigned n = 0; n < 32; ++n) {
        kpi_IOLockLock(s->lock);
        if (s->held_bytes && s->held_epoch != s->epoch) s->held_bytes = 0;
        const bool have = s->held_bytes || take_packet(s);
        if (have && vendor_command(s->held)) {
            uint8_t answer[kVendorAnswerMax];
            // Without room the command waits: an answer that never comes stops bluetoothd.
            if (give(s, answer, vendor_answer(s->held, answer))) s->held_bytes = 0;
        }
        kpi_IOLockUnlock(s->lock);
        if (!have) break;
        if (vendor_command(s->held)) {
            if (s->held_bytes) break;
            note_vendor(s, s->held);
        } else {
            if (!s->radio->send(s->held, s->held_bytes)) break;
            s->stats.sent(s->held, now_usec());
            s->held_bytes = 0;
            ++s->packets_out;
        }
        moved = true;
    }
    return moved;
}

/* Twice a minute while there is data, for whoever looks for the reason of a drop-out: `most` near `buffers` with a long
 * wait is the chip or the air, a long gap with free buffers is macOS, a long pass is this thread that did not run. */
void report(HciPort *s, uint64_t now) noexcept {
    for (; s->refused_said < s->journal.used; ++s->refused_said) {
        const auto &r = s->journal.refused[s->refused_said];
        if (r.opcode < 0xfc00u)
            klog("[MALUM-BT] the controller refused command %04x, status %#x\n", r.opcode, r.status);
    }
    if (now - s->reported_us < kReportUs) return;
    LinkStats &t = s->stats;
    const uint64_t packets = t.sent_packets + t.got_packets + t.ended;
    if (packets != s->reported_packets) {
        klog("[MALUM-BT] data out %llu packets, %llu bytes, taken %llu; in %llu, %llu bytes; buffers %u of "
             "%u bytes, most "
             "used %u; longest ms: wait %u, gap %u, pass %u; links %u, ended %u (last reason %#x); %u lost, "
             "%u restarts\n",
             t.sent_packets, t.sent_bytes, t.taken_packets, t.got_packets, t.got_bytes, t.buffers,
             t.buffer_bytes, t.most_in_flight, static_cast<uint32_t>(t.longest_wait / 1000u),
             static_cast<uint32_t>(t.longest_gap / 1000u), static_cast<uint32_t>(s->longest_pass_us / 1000u),
             t.links, t.ended, t.last_reason, s->dropped, s->restarts);
    }
    s->reported_packets = packets;
    s->reported_us = now;
    s->longest_pass_us = 0;
    t.reported();
}

// The controller is off for good. An open that fails again and again is no way out: bluetoothd would try several times
// a second. Without the port it leaves Bluetooth off. The object stays: this driver keeps its own reference.
void withdraw(HciPort *s) noexcept {
    klog("[MALUM-BT] no controller; Bluetooth is off until the next start of macOS\n");
    s->radio->stop();
    show_vm_to_bluetoothd(true);
    kpi_IOLockLock(s->lock);
    s->gone = true;
    s->prepared = false;
    s->prepare_done = true;
    kpi_IOLockWakeup(s->lock, &s->prepare_chan, false);
    kpi_IOLockUnlock(s->lock);
    (void)kpi_IOService_terminate(reinterpret_cast<IOService *>(static_cast<SerialPort *>(s)), 0u);
}

void worker(void *arg) {
    auto *s = static_cast<HciPort *>(arg);
    // The port comes first: bluetoothd looks for it once, when it starts, and without it settles on PCIe for good.
    // Opening it waits for the controller, in prepare().
    if (!attach_serial_port(*s)) {
        show_vm_to_bluetoothd(true);
        klog("[MALUM-BT] no serial port; Bluetooth stays off\n");
        return;
    }
    publish_serial_port(*s);
    const uint64_t begin = now_usec();
    if (!start_radio(s)) return withdraw(s);
    klog("[MALUM-BT] the controller started in %u ms\n", static_cast<uint32_t>((now_usec() - begin) / 1000u));
    (void)make_current_thread_realtime(2000u, 500u); // A mouse or a headset must not wait for a time slice.
    uint64_t last_traffic = now_usec();
    for (;;) {
        kpi_IOLockLock(s->lock);
        const bool prepare = s->prepare_wanted;
        s->prepare_wanted = false;
        const bool open = s->acquired && s->active && !s->preparing;
        const bool room = kRxRingSize - s->rx_count >= kMaxServiceBytes;
        kpi_IOLockUnlock(s->lock);
        if (prepare) {
            const bool ready = bring_in_step(s);
            if (!s->running) return withdraw(s);
            kpi_IOLockLock(s->lock);
            s->prepared = ready;
            s->prepare_done = true;
            kpi_IOLockWakeup(s->lock, &s->prepare_chan, false);
            kpi_IOLockUnlock(s->lock);
            continue;
        }
        if (!open) {
            wait(s, 1000000u);
            continue;
        }
        const uint64_t pass = now_usec();
        if (pass - last_traffic < 100000u && pass - s->last_pass_us > s->longest_pass_us)
            s->longest_pass_us = pass - s->last_pass_us;
        s->last_pass_us = pass;
        report(s, pass);
        const uint64_t before = s->packets_in;
        bool moved = send_packets(s);
        if (room && !s->radio->service()) {
            klog("[MALUM-BT] the link to the controller is dead (%u restarts before)\n", s->restarts);
            if (!restart_radio(s)) return withdraw(s);
            s->held_bytes = 0;
            // bluetoothd then resets the controller and sets it up again.
            constexpr uint8_t kHardwareError[]{4, 0x10, 1, 0};
            kpi_IOLockLock(s->lock);
            (void)give(s, kHardwareError, sizeof(kHardwareError));
            kpi_IOLockUnlock(s->lock);
        }
        moved = moved || s->packets_in != before;
        const uint64_t now = now_usec();
        if (moved) {
            last_traffic = now;
            continue;
        }
        const bool busy = now - last_traffic < 100000u;
        const bool sleep = s->radio->interrupt_driven() && !s->held_bytes;
        wait(s, sleep ? 1000000u : (busy ? 1000u : 10000u));
    }
}

HciPort *of(SerialPort &port) noexcept {
    return static_cast<HciPort *>(&port);
}

void new_epoch(SerialPort &port) noexcept {
    ++of(port)->epoch;
}

bool prepare(SerialPort &port) noexcept {
    auto *s = of(port);
    kpi_IOLockLock(s->lock);
    s->prepare_wanted = true;
    s->prepare_done = s->gone;
    wake(s);
    while (!s->prepare_done)
        (void)kpi_IOLockSleep(s->lock, &s->prepare_chan, kThreadUnint); // The worker always gets there.
    const bool ready = s->prepared;
    kpi_IOLockUnlock(s->lock);
    return ready;
}

constexpr SerialBackend kBackend{
    .opening = new_epoch,
    .prepare = prepare,
    .closing = new_epoch,
    .pause = [](SerialPort &) {},
    .wake = [](SerialPort &port) { wake(of(port)); },
    .flush_tx =
        [](SerialPort &port) {
            new_epoch(port);
            return 0u;
        },
    .flush_rx = [](SerialPort &) {},
    .read = [](SerialPort &) {}, // The worker polls, or has something held.
};

} // namespace

bool register_hci_port(HciRadio &radio, const char *class_name) noexcept {
    auto *s = static_cast<HciPort *>(kpi_IOMallocData(sizeof(HciPort)));
    if (!s) return false;
    mem_zero(s, sizeof(*s));
    s->radio = &radio;
    s->resync = true; // The first client gets a reset controller, too.
    s->wake_lock = kpi_IOSimpleLockAlloc();
    if (!s->wake_lock || !make_serial_port(*s, kBackend, class_name, sizeof(HciPort), 3000000u)) return false;
    show_vm_to_bluetoothd(false); // Before bluetoothd asks.
    if (kpi_IOCreateThread(worker, s)) return true;
    show_vm_to_bluetoothd(true);
    return false;
}

} // namespace malum::bt

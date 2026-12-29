/* Ported from Pectin (github.com/Cosmo/pectin, 60541f9) by Cosmo; used with permission. */
#include "bt_serial_port.hpp"
#include "malum_platform.hpp"
#include "vma2_kpi.hpp"

namespace malum::bt {

using namespace malum::serial;

namespace {

inline bool str_eq(const char *a, const char *b) noexcept {
    if (!a || !b) return false;
    while (*a && *b) {
        if (*a != *b) return false;
        ++a;
        ++b;
    }
    return *a == *b;
}

bool g_hide_vm = false;
CustomMetaClass g_meta{};
uint64_t *g_vptr = nullptr;
SerialPort *g_port = nullptr;

} // namespace

/* --------------------------------------------------------------------------
 * Ring buffer helpers (caller holds the port's lock)
 * -------------------------------------------------------------------------- */
void clear_rings_locked(SerialPort *s) noexcept {
    s->rx_head = s->rx_tail = s->rx_count = 0u;
    s->tx_head = s->tx_tail = s->tx_count = 0u;
    s->port_state |= kPdSRxqEmpty | kPdSTxqEmpty | kPdSTxqLowWater;
    s->port_state &= ~(kPdSRxqFull | kPdSRxqHighWater | kPdSTxqFull | kPdSTxqHighWater | kPdSTxBusy);
}

void rx_put_locked(SerialPort *s, const uint8_t *data, uint32_t len) noexcept {
    for (uint32_t i = 0; i < len && s->rx_count < kRxRingSize; ++i) {
        s->rx_buf[s->rx_tail] = data[i];
        s->rx_tail = (s->rx_tail + 1u) % kRxRingSize;
        ++s->rx_count;
        ++s->total_rx_bytes;
    }
}

void rx_announce_locked(SerialPort *s) noexcept {
    if (s->rx_count == 0u) return;
    s->port_state &= ~kPdSRxqEmpty;
    s->port_state |= kPdSRxEvent;
    if (s->rx_count >= kRxRingSize) s->port_state |= kPdSRxqFull;
    kpi_IOLockWakeup(s->lock, &s->rx_chan, false);
    kpi_IOLockWakeup(s->lock, &s->state_chan, false);
}

void rx_push_locked(SerialPort *s, const uint8_t *data, uint32_t len) noexcept {
    rx_put_locked(s, data, len);
    rx_announce_locked(s);
}

void tx_update_state_locked(SerialPort *s) noexcept {
    if (s->tx_count == 0u) {
        s->port_state |= (kPdSTxqEmpty | kPdSTxqLowWater);
        s->port_state &= ~(kPdSTxqFull | kPdSTxqHighWater | kPdSTxBusy);
        kpi_IOLockWakeup(s->lock, &s->state_chan, false);
    } else {
        s->port_state &= ~kPdSTxqEmpty;
        if (s->tx_count < (kTxRingSize / 4u)) {
            s->port_state |= kPdSTxqLowWater;
        } else {
            s->port_state &= ~kPdSTxqLowWater;
        }
        if (s->tx_count >= kTxRingSize) {
            s->port_state |= kPdSTxqFull;
        } else {
            s->port_state &= ~kPdSTxqFull;
        }
        s->port_state |= kPdSTxBusy;
    }
    if (s->tx_count < kTxRingSize) {
        kpi_IOLockWakeup(s->lock, &s->tx_chan, false);
    }
}

namespace {

/* BlueTool probe shim (ONLY active when /usr/sbin/BlueTool holds /dev/cu.BLTH).
 * Stock macOS BlueTool's updateFirmwareInSerialFlash() sends 0x0c03, 0xfc79, and 0x1001
 * and fails with rc=10 unless it recognizes an Apple chip ID; returning chip=0x5c / fw=0x86
 * takes its "Firmware update not needed" early-exit path (rc=0) without touching the chip. */
void handle_bluetool_tx_locked(SerialPort *s, const uint8_t *data, uint32_t len) noexcept {
    for (uint32_t i = 0; i < len; ++i) {
        if (s->bt_cmd_len < sizeof(s->bt_cmd)) {
            s->bt_cmd[s->bt_cmd_len++] = data[i];
        }
        while (s->bt_cmd_len > 0u) {
            if (s->bt_cmd[0] != 0x01u) {
                /* Unexpected non-command byte: drop to resync */
                for (uint32_t j = 1u; j < s->bt_cmd_len; ++j)
                    s->bt_cmd[j - 1u] = s->bt_cmd[j];
                --s->bt_cmd_len;
                continue;
            }
            if (s->bt_cmd_len < 4u) break;
            const uint32_t pkt_len = 4u + static_cast<uint32_t>(s->bt_cmd[3]);
            if (pkt_len > sizeof(s->bt_cmd)) {
                s->bt_cmd_len = 0u;
                break;
            }
            if (s->bt_cmd_len < pkt_len) break;

            const uint16_t opcode =
                static_cast<uint16_t>(s->bt_cmd[1]) | (static_cast<uint16_t>(s->bt_cmd[2]) << 8);
            if (opcode == 0x0c03u) {
                static constexpr uint8_t kRspReset[7] = {0x04u, 0x0eu, 0x04u, 0x01u, 0x03u, 0x0cu, 0x00u};
                rx_push_locked(s, kRspReset, sizeof(kRspReset));
            } else if (opcode == 0xfc79u) {
                static constexpr uint8_t kRspVerInfo[13] = {0x04u, 0x0eu, 0x0au, 0x01u, 0x79u, 0xfcu, 0x00u,
                                                            0x5cu, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u};
                rx_push_locked(s, kRspVerInfo, sizeof(kRspVerInfo));
                klog("[MALUM-BT] BlueTool probe 0xfc79 -> chip=0x5c (fw already loaded)\n");
            } else if (opcode == 0x1001u) {
                static constexpr uint8_t kRspLocalVer[15] = {0x04u, 0x0eu, 0x0cu, 0x01u, 0x01u,
                                                             0x10u, 0x00u, 0x08u, 0x00u, 0x00u,
                                                             0x08u, 0x0fu, 0x00u, 0x86u, 0x00u};
                rx_push_locked(s, kRspLocalVer, sizeof(kRspLocalVer));
                klog("[MALUM-BT] BlueTool probe 0x1001 -> LMP_sub=0x0086 (no flash needed)\n");
            } else {
                /* Forward any other command transparently to the controller. Its reply stays in the link, so the
                 * next client has to resynchronise. */
                s->resync = true;
                for (uint32_t j = 0; j < pkt_len && s->tx_count < kTxRingSize; ++j) {
                    s->tx_buf[s->tx_tail] = s->bt_cmd[j];
                    s->tx_tail = (s->tx_tail + 1u) % kTxRingSize;
                    ++s->tx_count;
                    ++s->total_tx_bytes;
                }
            }

            const uint32_t rem = s->bt_cmd_len - pkt_len;
            for (uint32_t j = 0; j < rem; ++j)
                s->bt_cmd[j] = s->bt_cmd[pkt_len + j];
            s->bt_cmd_len = rem;
        }
    }
    tx_update_state_locked(s);
}

/* --------------------------------------------------------------------------
 * IORS232SerialStreamSync virtual method implementations
 * -------------------------------------------------------------------------- */
const OSMetaClass *bt_get_metaclass(void *) {
    return g_meta.as_meta();
}
void bt_free(void *) {}
OSObject *bt_meta_alloc(const OSMetaClass *) {
    return reinterpret_cast<OSObject *>(g_port);
}

IOReturn bt_acquire_port(void *self, bool sleep) {
    auto *s = static_cast<SerialPort *>(self);
    kpi_IOLockLock(s->lock);
    while (s->acquired || s->preparing) {
        if (!sleep) {
            kpi_IOLockUnlock(s->lock);
            return kIOReturnExclusiveAccess;
        }
        const int r = kpi_IOLockSleep(s->lock, &s->acquire_chan, kThreadAbortsafe);
        if (r == kThreadInterrupted) {
            kpi_IOLockUnlock(s->lock);
            return kIOReturnAborted;
        }
    }

    char pname[32];
    mem_zero(pname, sizeof(pname));
    kpi_proc_selfname(pname, static_cast<int>(sizeof(pname)));

    s->acquired = true;
    s->is_bluetool = str_eq(pname, "BlueTool");
    s->bt_cmd_len = 0u;
    clear_rings_locked(s);
    s->backend->opening(*s);
    if (!s->is_bluetool && s->resync) {
        /* BlueTool is answered by the shim and never needs the chip, so only a real client waits here. */
        s->preparing = true;
        kpi_IOLockUnlock(s->lock);
        const bool ready = s->backend->prepare(*s);
        kpi_IOLockLock(s->lock);
        s->preparing = false;
        if (!s->acquired) { /* closed meanwhile; whoever waits for the port has waited for this */
            kpi_IOLockWakeup(s->lock, &s->acquire_chan, false);
            kpi_IOLockUnlock(s->lock);
            return kIOReturnAborted;
        }
        if (!ready) {
            s->acquired = false;
            kpi_IOLockWakeup(s->lock, &s->acquire_chan, false);
            kpi_IOLockUnlock(s->lock);
            klog("[MALUM-BT] acquirePort refused: the controller does not answer\n");
            return kIOReturnNotReady; /* resync stays set, so the next open tries again */
        }
        s->resync = false;
    }
    s->port_state |= kPdSAcquired;
    kpi_IOLockWakeup(s->lock, &s->state_chan, false);
    s->backend->wake(*s);
    kpi_IOLockUnlock(s->lock);

    klog("[MALUM-BT] acquirePort by '%s' (bluetool_shim=%u)\n", pname[0] ? pname : "?",
         s->is_bluetool ? 1u : 0u);
    return kIOReturnSuccess;
}

IOReturn bt_release_port(void *self) {
    auto *s = static_cast<SerialPort *>(self);
    kpi_IOLockLock(s->lock);
    if (!s->acquired) {
        kpi_IOLockUnlock(s->lock);
        return kIOReturnNotOpen;
    }
    if (!s->is_bluetool || s->tx_count != 0u) s->resync = true;
    s->active = false;
    s->acquired = false;
    s->is_bluetool = false;
    s->bt_cmd_len = 0u;
    s->port_state &= ~(kPdSAcquired | kPdSActive);
    clear_rings_locked(s);
    s->backend->closing(*s);
    kpi_IOLockWakeup(s->lock, &s->state_chan, false);
    kpi_IOLockWakeup(s->lock, &s->rx_chan, false);
    kpi_IOLockWakeup(s->lock, &s->tx_chan, false);
    kpi_IOLockWakeup(s->lock, &s->acquire_chan, false);
    kpi_IOLockUnlock(s->lock);
    klog("[MALUM-BT] releasePort (tx=%llu rx=%llu)\n", static_cast<unsigned long long>(s->total_tx_bytes),
         static_cast<unsigned long long>(s->total_rx_bytes));
    return kIOReturnSuccess;
}

IOReturn bt_set_state(void *self, uint32_t state, uint32_t mask) {
    auto *s = static_cast<SerialPort *>(self);
    kpi_IOLockLock(s->lock);
    if (!s->acquired) {
        kpi_IOLockUnlock(s->lock);
        return kIOReturnNotOpen;
    }
    /* Allow IOSerialBSDClient to control TX/RX enable, TX/RX event flags, DTR, and RTS */
    constexpr uint32_t kWritableMask =
        kPdSTxEnable | kPdSRxEnable | kPdSTxEvent | kPdSRxEvent | kPdRs232SDtr | kPdRs232SRts;
    const uint32_t m = mask & kWritableMask;
    s->port_state = (s->port_state & ~m) | (state & m);
    kpi_IOLockWakeup(s->lock, &s->state_chan, false);
    kpi_IOLockUnlock(s->lock);
    return kIOReturnSuccess;
}

uint32_t bt_get_state(void *self) {
    auto *s = static_cast<SerialPort *>(self);
    kpi_IOLockLock(s->lock);
    const uint32_t st = s->port_state;
    kpi_IOLockUnlock(s->lock);
    return st;
}

IOReturn bt_watch_state(void *self, uint32_t *state, uint32_t mask) {
    if (!state) return kIOReturnBadArgument;
    auto *s = static_cast<SerialPort *>(self);
    const uint32_t desired = *state;

    kpi_IOLockLock(s->lock);
    for (;;) {
        if (!s->acquired || !s->active) {
            *state = s->port_state;
            kpi_IOLockUnlock(s->lock);
            return kIOReturnNotOpen;
        }
        const uint32_t cur = s->port_state;
        if ((mask & ~(desired ^ cur)) != 0u) {
            *state = cur;
            kpi_IOLockUnlock(s->lock);
            return kIOReturnSuccess;
        }
        const int r = kpi_IOLockSleep(s->lock, &s->state_chan, kThreadAbortsafe);
        if (r == kThreadInterrupted) {
            *state = s->port_state;
            kpi_IOLockUnlock(s->lock);
            return kIOReturnAborted;
        }
    }
}

uint32_t bt_next_event(void *self) {
    auto *s = static_cast<SerialPort *>(self);
    kpi_IOLockLock(s->lock);
    const uint32_t ev = (s->acquired && s->active && s->rx_count > 0u) ? kPdEValidDataByte : kPdEEoq;
    kpi_IOLockUnlock(s->lock);
    return ev;
}

IOReturn bt_execute_event(void *self, uint32_t event, uint32_t data) {
    auto *s = static_cast<SerialPort *>(self);
    kpi_IOLockLock(s->lock);
    if (!s->acquired && event != kPdEActive) {
        kpi_IOLockUnlock(s->lock);
        return kIOReturnNotOpen;
    }

    IOReturn ret = kIOReturnSuccess;
    switch (event) {
    case kPdEActive:
        if (data != 0u) {
            s->active = true;
            s->port_state |= (kPdSActive | kPdSTxqEmpty | kPdSTxqLowWater | kPdRs232SDtr | kPdRs232SRts |
                              kPdRs232SCts | kPdRs232SCar | kPdRs232SDsr);
            s->port_state &= ~kPdSTxBusy;
            s->backend->wake(*s);
        } else {
            s->active = false;
            s->backend->pause(*s);
            s->port_state &= ~(kPdSActive | kPdSTxBusy);
            kpi_IOLockWakeup(s->lock, &s->state_chan, false);
            kpi_IOLockWakeup(s->lock, &s->rx_chan, false);
            kpi_IOLockWakeup(s->lock, &s->tx_chan, false);
        }
        break;

    case kPdETxqFlush:
        s->tx_count = s->backend->flush_tx(*s);
        s->tx_tail = (s->tx_head + s->tx_count) % kTxRingSize;
        s->bt_cmd_len = 0u;
        tx_update_state_locked(s);
        break;

    case kPdERxqFlush:
        s->rx_head = 0u;
        s->rx_tail = 0u;
        s->rx_count = 0u;
        s->port_state |= kPdSRxqEmpty;
        s->port_state &= ~(kPdSRxqFull | kPdSRxqHighWater);
        s->backend->flush_rx(*s);
        break;

    case kPdEDataRate:
    case kPdERxDataRate:
        /* The link keeps its own rate; record what was asked for */
        if (data != 0u) s->reported_baud = data >> 1;
        break;

    case kPdEDataSize:
    case kPdERxDataSize:
        s->data_size = data;
        break;

    case kPdEDataIntegrity:
    case kPdERxDataIntegrity:
        s->parity = data;
        break;

    case kPdRs232EStopBits:
    case kPdRs232ERxStopBits:
        s->stop_bits = data;
        break;

    case kPdEFlowControl:
        s->flow_ctrl = data;
        break;

    case kPdEDataLatency:
    case kPdEDelay:
        s->latency_us = data;
        break;

    case kPdRs232EXonByte:
        s->xon_char = static_cast<uint8_t>(data & 0xffu);
        break;

    case kPdRs232EXoffByte:
        s->xoff_char = static_cast<uint8_t>(data & 0xffu);
        break;

    case kPdRs232EMinLatency:
    case kPdRs232ELineBreak:
    case kPdEExtClockMode:
    case kPdETxqSize:
    case kPdERxqSize:
    case kPdETxqLowWater:
    case kPdERxqLowWater:
    case kPdETxqHighWater:
    case kPdERxqHighWater:
        break;

    default:
        break;
    }

    kpi_IOLockUnlock(s->lock);
    return ret;
}

IOReturn bt_request_event(void *self, uint32_t event, uint32_t *data) {
    if (!data) return kIOReturnBadArgument;
    auto *s = static_cast<SerialPort *>(self);
    kpi_IOLockLock(s->lock);

    IOReturn ret = kIOReturnSuccess;
    switch (event) {
    case kPdEActive:
        *data = s->active ? 1u : 0u;
        break;
    case kPdETxqSize:
        *data = kTxRingSize;
        break;
    case kPdERxqSize:
        *data = kRxRingSize;
        break;
    case kPdETxqAvailable:
        *data = (s->tx_count < kTxRingSize) ? (kTxRingSize - s->tx_count) : 0u;
        break;
    case kPdERxqAvailable:
        *data = s->rx_count;
        break;
    case kPdEDataRate:
    case kPdERxDataRate:
        *data = s->reported_baud << 1;
        break;
    case kPdEDataSize:
    case kPdERxDataSize:
        *data = s->data_size;
        break;
    case kPdEDataIntegrity:
    case kPdERxDataIntegrity:
        *data = s->parity;
        break;
    case kPdRs232EStopBits:
    case kPdRs232ERxStopBits:
        *data = s->stop_bits;
        break;
    case kPdEFlowControl:
        *data = s->flow_ctrl;
        break;
    case kPdEDataLatency:
    case kPdEDelay:
        *data = s->latency_us;
        break;
    case kPdRs232EXonByte:
        *data = s->xon_char;
        break;
    case kPdRs232EXoffByte:
        *data = s->xoff_char;
        break;
    default:
        *data = 0u;
        break;
    }

    kpi_IOLockUnlock(s->lock);
    return ret;
}

IOReturn bt_enqueue_event(void *self, uint32_t event, uint32_t data, bool) {
    return bt_execute_event(self, event, data);
}

IOReturn bt_dequeue_event(void *self, uint32_t *event, uint32_t *data, bool sleep) {
    if (!event || !data) return kIOReturnBadArgument;
    auto *s = static_cast<SerialPort *>(self);
    kpi_IOLockLock(s->lock);
    while (s->rx_count == 0u) {
        if (!s->acquired || !s->active) {
            *event = kPdEEoq;
            *data = 0u;
            kpi_IOLockUnlock(s->lock);
            return kIOReturnNotOpen;
        }
        if (!sleep) {
            *event = kPdEEoq;
            *data = 0u;
            kpi_IOLockUnlock(s->lock);
            return kIOReturnSuccess;
        }
        const int r = kpi_IOLockSleep(s->lock, &s->rx_chan, kThreadAbortsafe);
        if (r == kThreadInterrupted) {
            *event = kPdEEoq;
            *data = 0u;
            kpi_IOLockUnlock(s->lock);
            return kIOReturnAborted;
        }
    }
    *event = kPdEValidDataByte;
    *data = s->rx_buf[s->rx_head];
    s->rx_head = (s->rx_head + 1u) % kRxRingSize;
    --s->rx_count;
    /* Ported from Pectin (github.com/Cosmo/pectin, 122fbc97) by FynnHicken; MIT license. */
    if (s->rx_count == 0u) {
        s->port_state |= kPdSRxqEmpty;
        s->port_state &= ~(kPdSRxqFull | kPdSRxqHighWater);
    } else if (s->rx_count < kRxRingSize) {
        s->port_state &= ~kPdSRxqFull;
    }
    s->backend->read(*s);
    kpi_IOLockUnlock(s->lock);
    return kIOReturnSuccess;
}

} // namespace

IOReturn bt_enqueue_data(void *self, uint8_t *buffer, uint32_t size, uint32_t *count, bool sleep) {
    if (!count || (!buffer && size > 0u)) return kIOReturnBadArgument;
    *count = 0u;
    if (size == 0u) return kIOReturnSuccess;

    auto *s = static_cast<SerialPort *>(self);
    kpi_IOLockLock(s->lock);
    if (!s->acquired || !s->active) {
        kpi_IOLockUnlock(s->lock);
        return kIOReturnNotOpen;
    }

    if (s->is_bluetool) {
        handle_bluetool_tx_locked(s, buffer, size);
        *count = size;
        if (s->tx_count > 0u) s->backend->wake(*s);
        kpi_IOLockUnlock(s->lock);
        return kIOReturnSuccess;
    }

    uint32_t sent = 0u;
    while (sent < size) {
        if (!s->acquired || !s->active) {
            *count = sent;
            kpi_IOLockUnlock(s->lock);
            return kIOReturnNotOpen;
        }
        while (sent < size && s->tx_count < kTxRingSize) {
            s->tx_buf[s->tx_tail] = buffer[sent++];
            s->tx_tail = (s->tx_tail + 1u) % kTxRingSize;
            ++s->tx_count;
            ++s->total_tx_bytes;
        }
        tx_update_state_locked(s);
        s->backend->wake(*s);

        if (sent >= size || !sleep) break;
        const int r = kpi_IOLockSleep(s->lock, &s->tx_chan, kThreadAbortsafe);
        if (r == kThreadInterrupted) {
            *count = sent;
            kpi_IOLockUnlock(s->lock);
            return kIOReturnAborted;
        }
    }

    *count = sent;
    kpi_IOLockUnlock(s->lock);
    return kIOReturnSuccess;
}

IOReturn bt_dequeue_data(void *self, uint8_t *buffer, uint32_t size, uint32_t *count, uint32_t min) {
    if (!count || (!buffer && size > 0u)) return kIOReturnBadArgument;
    *count = 0u;
    if (size == 0u) return kIOReturnSuccess;

    auto *s = static_cast<SerialPort *>(self);
    const uint32_t target_min = (min < size) ? min : size;

    kpi_IOLockLock(s->lock);
    while (s->rx_count < target_min) {
        if (!s->acquired || !s->active) {
            kpi_IOLockUnlock(s->lock);
            return kIOReturnNotOpen;
        }
        if (target_min == 0u) break;
        const int r = kpi_IOLockSleep(s->lock, &s->rx_chan, kThreadAbortsafe);
        if (r == kThreadInterrupted) {
            kpi_IOLockUnlock(s->lock);
            return kIOReturnAborted;
        }
    }

    uint32_t got = 0u;
    while (got < size && s->rx_count > 0u) {
        buffer[got++] = s->rx_buf[s->rx_head];
        s->rx_head = (s->rx_head + 1u) % kRxRingSize;
        --s->rx_count;
    }
    if (s->rx_count == 0u) {
        s->port_state |= kPdSRxqEmpty;
        s->port_state &= ~(kPdSRxqFull | kPdSRxqHighWater);
    } else if (s->rx_count < kRxRingSize) {
        s->port_state &= ~kPdSRxqFull;
    }

    if (got) s->backend->read(*s);

    *count = got;
    kpi_IOLockUnlock(s->lock);
    return kIOReturnSuccess;
}

void show_vm_to_bluetoothd(bool show) noexcept {
    g_hide_vm = !show;
}

bool make_serial_port(SerialPort &port, const SerialBackend &backend, const char *class_name, uint32_t bytes,
                      uint32_t baud) noexcept {
    auto *s = &port;
    s->backend = &backend;
    s->lock = kpi_IOLockAlloc();
    s->rx_buf = static_cast<uint8_t *>(kpi_IOMallocData(kRxRingSize));
    s->tx_buf = static_cast<uint8_t *>(kpi_IOMallocData(kTxRingSize));
    if (!s->lock || !s->rx_buf || !s->tx_buf) {
        klog("[MALUM-BT] Failed to allocate lock/ring buffers\n");
        return false;
    }

    /* Register OSMetaClass synchronously during single-threaded bsd_init using
     * FairPlayIOKit (the host kext module), so postModLoad converts className
     * from raw C-string to OSSymbol* cleanly with zero concurrent kext-load races. */
    void *mod = kpi_OSMetaClass_preModLoad("com.apple.driver.FairPlayIOKit");
    const bool meta_ok =
        g_meta.init(class_name, &kpi_gMetaClass_IORS232SerialStreamSync, bytes, bt_meta_alloc);
    kpi_OSMetaClass_postModLoad(mod);
    if (!meta_ok) {
        klog("[MALUM-BT] Failed to initialize OSMetaClass\n");
        return false;
    }

    g_vptr = clone_vtable(kpi_vtable_IORS232SerialStreamSync, kpi::kVtableSlotsIORS232SerialStreamSync);
    if (!g_vptr) {
        klog("[MALUM-BT] Failed to clone IORS232SerialStreamSync vtable\n");
        return false;
    }

    set_vslot(g_vptr, kpi::kSlotGetMetaClass, bt_get_metaclass);
    set_vslot(g_vptr, kpi::kSlotFree, bt_free);
    set_vslot(g_vptr, kpi::kSlotSerAttach, kpi_IOService_attach);
    set_vslot(g_vptr, kpi::kSlotSerAcquirePort, bt_acquire_port);
    set_vslot(g_vptr, kpi::kSlotSerReleasePort, bt_release_port);
    set_vslot(g_vptr, kpi::kSlotSerSetState, bt_set_state);
    set_vslot(g_vptr, kpi::kSlotSerGetState, bt_get_state);
    set_vslot(g_vptr, kpi::kSlotSerWatchState, bt_watch_state);
    set_vslot(g_vptr, kpi::kSlotSerNextEvent, bt_next_event);
    set_vslot(g_vptr, kpi::kSlotSerExecuteEvent, bt_execute_event);
    set_vslot(g_vptr, kpi::kSlotSerRequestEvent, bt_request_event);
    set_vslot(g_vptr, kpi::kSlotSerEnqueueEvent, bt_enqueue_event);
    set_vslot(g_vptr, kpi::kSlotSerDequeueEvent, bt_dequeue_event);
    set_vslot(g_vptr, kpi::kSlotSerEnqueueData, bt_enqueue_data);
    set_vslot(g_vptr, kpi::kSlotSerDequeueData, bt_dequeue_data);

    kpi_IORS232SerialStreamSync_ctor(s, g_meta.as_meta());
    install_vptr(s, g_vptr);
    kpi_OSMetaClass_instanceConstructed(g_meta.as_meta());

    auto *svc = reinterpret_cast<IOService *>(s);
    if (!kpi_IOService_init(svc, nullptr)) {
        klog("[MALUM-BT] IOService::init failed\n");
        return false;
    }

    kpi_IORegistryEntry_setName(svc, "BLTH", nullptr);
    kpi_IORegistryEntry_setPropStr(svc, "IOTTYBaseName", "BLTH");
    kpi_IORegistryEntry_setPropStr(svc, "IOTTYSuffix", "");

    s->reported_baud = baud;
    s->data_size = 16u; /* 8 bits in half-bit units */
    s->parity = 1u;     /* PD_RS232_PARITY_NONE */
    s->stop_bits = 2u;  /* 1 stop bit in half-bit units */
    s->xon_char = 0x11u;
    s->xoff_char = 0x13u;
    s->port_state = kPdSTxqEmpty | kPdSTxqLowWater | kPdSRxqEmpty | kPdRs232SDtr | kPdRs232SRts |
                    kPdRs232SCts | kPdRs232SCar | kPdRs232SDsr;

    g_port = s;
    return true;
}

bool attach_serial_port(SerialPort &port) noexcept {
    IOService *resources = kpi_IOService_getResourceService();
    if (resources && kpi_IOService_attach(reinterpret_cast<IOService *>(&port), resources)) return true;
    klog("[MALUM-BT] Failed to attach BLTH to IOResources\n");
    return false;
}

void publish_serial_port(SerialPort &port) noexcept {
    kpi_IOService_registerService(reinterpret_cast<IOService *>(&port), 0u);
    klog("[MALUM-BT] Registered IORS232SerialStreamSync 'BLTH' -> /dev/cu.BLTH ready\n");
}

} // namespace malum::bt

/* Hooked at sysctl_hv_vmm_present (resolved dynamically from the kernelcache by
 * gen_vma2_kpi.find_sysctl_hv_vmm_present in build_malum_kext.py).
 * Returns 0 only for:
 *  - corebrightnessd (HDR brightness control),
 *  - /usr/sbin/bluetoothd while a controller is present (H4BC UART transport).
 * Safari and WebKit processes receive the truthful /defaults vmm-present value: hiding the VM
 * from browsers corrupts ordinary 2D page rendering, and WebGL/WebGPU are not claimed (true
 * WebGPU Tier2/Mac2 is unsupported on VideoCore VII). Every other process also sees /defaults
 * vmm-present unchanged. */
extern "C" int malum_hv_vmm_present_hook(void *oidp, void *arg1, int arg2, void *req) {
    (void)arg1;
    (void)arg2;
    int vmm_present = 0;
    char pname[40];
    malum::mem_zero(pname, sizeof(pname));
    kpi_proc_selfname(pname, static_cast<int>(sizeof(pname)));
    const bool hide = malum::bt::str_eq(pname, "corebrightnessd") ||
                      (malum::bt::g_hide_vm && malum::bt::str_eq(pname, "bluetoothd"));
    if (!hide) {
        uint32_t def_val = 0u;
        (void)kpi_PE_get_default("vmm-present", &def_val, sizeof(def_val));
        vmm_present = (def_val != 0u) ? 1 : 0;
    }
    return kpi_sysctl_handle_int(oidp, &vmm_present, 0, req);
}

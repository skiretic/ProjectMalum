#pragma once
/* Ported from Pectin (github.com/Cosmo/pectin, 60541f9) by Cosmo; used with permission. */
/* macOS's side of Bluetooth: an IORS232SerialStreamSync named BLTH, which IOSerialFamily shows as /dev/cu.BLTH.
 * bluetoothd takes its UART path when a service of that name exists, and speaks H4 on it. BlueTool, which wants to
 * update the firmware first, is answered here. A chip driver puts its state behind SerialPort and fills in a
 * SerialBackend. */
#include <stdint.h>

#include "serial_stream.hpp"
#include "vma2_kpi.hpp"

namespace malum::bt {

/* Dynamic ring buffer capacities (allocated via IOMallocData to keep static RW tiny) */
inline constexpr uint32_t kRxRingSize = 16384u;
inline constexpr uint32_t kTxRingSize = 8192u;

struct SerialPort;

/* All but prepare() are called with the port's lock held and must not sleep. */
struct SerialBackend {
    void (*opening)(SerialPort &);
    bool (*prepare)(SerialPort &); /* without the lock, may take seconds: brings the link back in step */
    void (*closing)(SerialPort &);
    void (*pause)(SerialPort &);        /* the port became inactive but stays open */
    void (*wake)(SerialPort &);         /* there is something to send, or the port's state changed */
    uint32_t (*flush_tx)(SerialPort &); /* how many bytes from tx_head on have to go out all the same */
    void (*flush_rx)(SerialPort &);
    void (*read)(SerialPort &); /* the receive ring has room again */
};

struct alignas(8) SerialPort {
    uint8_t base[256]; /* sizeof(IORS232SerialStreamSync) == 152 */
    IOLock *lock;
    const SerialBackend *backend;

    uint8_t *rx_buf;
    uint32_t rx_head;
    uint32_t rx_tail;
    uint32_t rx_count;

    uint8_t *tx_buf;
    uint32_t tx_head;
    uint32_t tx_tail;
    uint32_t tx_count;

    uint32_t port_state;
    uint32_t reported_baud;
    uint32_t data_size;
    uint32_t parity;
    uint32_t stop_bits;
    uint32_t flow_ctrl;
    uint32_t latency_us;
    uint8_t xon_char;
    uint8_t xoff_char;
    bool acquired;
    bool active;
    bool is_bluetool;
    bool resync;    /* the last holder may have left the H4 link mid-packet */
    bool preparing; /* bt_acquire_port owns the link; the worker must stay off it */

    /* BlueTool H4 command assembler (used only while proc_selfname() == "BlueTool") */
    uint8_t bt_cmd[264];
    uint32_t bt_cmd_len;

    /* IOLockSleep wait channels */
    uint32_t acquire_chan;
    uint32_t state_chan;
    uint32_t rx_chan;
    uint32_t tx_chan;

    uint64_t total_tx_bytes;
    uint64_t total_rx_bytes;
};

/* For the driver's worker, with the lock held. */
void clear_rings_locked(SerialPort *s) noexcept;
void rx_put_locked(SerialPort *s, const uint8_t *data, uint32_t len) noexcept;
void rx_announce_locked(SerialPort *s) noexcept;
void tx_update_state_locked(SerialPort *s) noexcept;

/* What bluetoothd's writes and reads end up in; also for a driver's test of its own link. */
IOReturn bt_enqueue_data(void *self, uint8_t *buffer, uint32_t size, uint32_t *count, bool sleep);
IOReturn bt_dequeue_data(void *self, uint8_t *buffer, uint32_t size, uint32_t *count, uint32_t min);

/* `port` is the zeroed start of the driver's own state of `bytes` bytes. Only during the single-threaded start of the
 * kernel, once. Nothing is visible before publish_serial_port(). */
bool make_serial_port(SerialPort &port, const SerialBackend &backend, const char *class_name, uint32_t bytes,
                      uint32_t baud) noexcept;
bool attach_serial_port(SerialPort &port) noexcept;
void publish_serial_port(SerialPort &port) noexcept;

/* bluetoothd leaves the UART alone when it believes that it runs in a virtual machine. Hiding that affects no other
 * process. */
void show_vm_to_bluetoothd(bool show) noexcept;

} // namespace malum::bt

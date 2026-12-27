#pragma once
/* The boundary between macOS's side of Bluetooth (bt_hci_port.cpp) and a chip driver: whole HCI packets.
 *
 * A packet is as on an H4 serial line: one type byte (1 command, 2 ACL data, 3 voice, 4 event) and the packet of the
 * Bluetooth Core specification, Vol 4 Part E 5.4. Type 5, LE Audio, is not used.
 *
 * Threads: start(), stop(), send() and service() are called from one thread, the port's worker, and never with a lock
 * held. quiesce() may come from any thread at any time.
 *
 * What the port does itself, so that a chip never sees it:
 *   - the serial port that bluetoothd opens, its rings, states and baud rates
 *   - BlueTool, which asks for a Broadcom chip's version
 *   - every vendor command (opcode group 0x3F, 0xFC00 and up): macOS means Broadcom's, see bt_packets.hpp. A chip driver
 *     sends those of its own chip in start().
 *   - an HCI reset before each new client, and the news to bluetoothd that the chip was restarted */
#include <stdint.h>

namespace malum::bt {

/* The longest packet: type, four bytes of ACL header, 1024 bytes. */
inline constexpr uint32_t kMaxPacketBytes = 1u + 4u + 1024u;
/* The most that one service() may deliver. The port calls it only with room for that. */
inline constexpr uint32_t kMaxServiceBytes = 4096u;

struct RadioEvents {
    void *context;
    /* One whole packet with its type. Only from inside service(). The bytes are borrowed until it returns. */
    void (*packet)(void *context, const uint8_t *data, uint32_t bytes);
    /* There is something for service() to do. From any thread, and from an interrupt handler. */
    void (*wake)(void *context);
};

class HciRadio {
  public:
    /* Power, firmware, address. Afterwards the controller has been reset and answers standard HCI commands. May take
     * seconds. False: it is off again. */
    virtual bool start(const RadioEvents &events) noexcept = 0;
    /* Also after a crash. start() may follow. */
    virtual void stop() noexcept = 0;
    /* One whole packet. False: no room now, the port offers it again. Must not wait. */
    virtual bool send(const uint8_t *data, uint32_t bytes) noexcept = 0;
    /* One look: delivers what has arrived, runs timers. False: the link is dead and needs stop() and start(). */
    virtual bool service() noexcept = 0;
    /* For the end of macOS: no more writes to memory. Has a time limit. False: it did not stop. */
    virtual bool quiesce() noexcept = 0;
    /* True: wake() announces everything, and service() is otherwise called only once a second. False: the port polls,
     * every millisecond while there is traffic and every ten when there is none. */
    virtual bool interrupt_driven() const noexcept { return false; }

  protected:
    ~HciRadio() = default;
};

} // namespace malum::bt

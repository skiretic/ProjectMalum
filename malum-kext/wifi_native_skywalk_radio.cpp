/* Ported from Pectin (github.com/Cosmo/pectin, 60541f9) by Cosmo; used with permission. */
#include "wifi_native_skywalk.hpp"
#include "wifi_radio.hpp"

namespace malum::wifi_native::native {

PacketTransmission transmit_skywalk_packet(RadioLink &radio, ::IOSkywalkTxCompletionQueue &queue,
                                           ::IOSkywalkPacket &packet) noexcept {
    const auto send = [](void *context, ByteView frame) noexcept {
        const auto status = static_cast<RadioLink *>(context)->send_data(frame);
        if (status == RadioLink::Tx::Blocked) return PacketTransmission::Retry;
        return status == RadioLink::Tx::Sent ? PacketTransmission::Sent : PacketTransmission::Dropped;
    };
    return transmit_skywalk_packet(queue, packet, send, &radio);
}

} // namespace malum::wifi_native::native

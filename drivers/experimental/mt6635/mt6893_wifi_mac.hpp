// SPDX-License-Identifier: MIT
#pragma once
/* What the MT6893's side has to do below RadioLink.
 *
 * The CYW43455 is a "full MAC": it takes one join command and does the rest in its firmware. The MT6893's firmware scans,
 * encrypts, picks rates and repeats lost frames, but the connection itself is the host's work. This file is the list
 * of that work: when it is due, what it needs and how long it may take. No code for it is here, nor any register or
 * command of the chip. wifi_radio.hpp has the calls and their rules, wifi_sim_radio.cpp is an example that keeps to them.
 *
 * Already done above RadioLink, never here: the choice of the access point, the scan and join requests of macOS, the
 * calculation of SAE, the 4-way and group handshakes, which key is installed when, and restarting a dead radio.
 *
 *
 * 1. Scan: scan()
 *    The firmware hears, the host reads. Each beacon and probe response is parsed (valid_ies() first: anybody can send
 *    one) and reported as ScanBss. The channel comes from the DS or HT element if there is one, not from the channel it
 *    was heard on: 2.4 GHz channels overlap, and rssi_on_channel says which case it is. The width comes from the HT and
 *    VHT operation elements. A target without kChannelActive gets no probe request. A stopped scan is also stopped in
 *    the firmware, and its late results are dropped.
 *
 * 2. Joining: join() to Associated
 *    The steps are JoinStep, in this order, with the limits in kJoinSteps. Nobody else has a timer for them: a lost
 *    answer ends in Failed because the radio says so. Frames are repeated up to kFrameTries times.
 *
 *    Channel     The firmware is asked to stay on the access point's primary 20 MHz channel and grants it for a
 *                limited time. It has to be given back on every way out, also after a failure and in disconnect().
 *    Authenticate  Open System: sequence 1, answer sequence 2 with status 0. WPA3: call authentication(Begin) and send
 *                what send_sae() brings; its frames are complete from the algorithm number on. A frame of the peer is
 *                handed up only if it comes from the access point of the join. The limit is the driver's own there.
 *    Associate   Request with SSID, rates, RSNE, power and channel ranges, HT and VHT capabilities, WMM. The RSNE is
 *                the one from join(), plus the PMKID of finish_sae(); WPA3 also gets the RSNXE (hash-to-element), and
 *                then firmware_sae_pwe() is true. association_rsn() returns exactly the bytes that were sent: message 2
 *                has to repeat them, and access points compare. Capabilities are what both sides can do. A status other
 *                than 0 is Failed. WPA3 status 30 means "come back later": wait as told, then repeat, within the limit.
 *    Station     The firmware gets the association id, the capabilities and rates both sides have, the WMM parameters,
 *                beacon interval and DTIM period. Frames that arrive before that are kept, not lost: message 1 is often
 *                sent within a millisecond of the association response.
 *
 *    Then Associated, for an open network Connected.
 *
 * 3. Keys: set_ccmp_key(), clear_keys(), authorize()
 *    The key is in use when the call returns. One that arrives twice must not start its counters again, neither for
 *    sending nor for the replay check; the driver above does not repeat them, the firmware must not either. Group keys
 *    start at `rsc`. Slots 4 and 5 are for BIP: broadcast deauthentication and disassociation frames count only with a
 *    valid MIC then, unicast ones only encrypted. Message 4 has to leave before the pairwise key is in use. The driver
 *    waits kKeyDelayUs for that; if the chip reports sent frames, an EAPOL frame still in the queue is a reason to
 *    return Tx::Blocked for others, not to encrypt it.
 *
 * 4. Receiving: RadioEvents::received
 *    - 802.11 to Ethernet, if the chip does not do it: LLC/SNAP away, the addresses by To DS and From DS, QoS and HT
 *      control skipped, A-MSDU taken apart. An A-MSDU whose first subframe begins with an LLC/SNAP header is refused.
 *    - Duplicates away: retry bit and the sequence number, per traffic class.
 *    - Order: the firmware agrees on block acknowledgement, the host sorts. Window as agreed (64 or less), sequence
 *      numbers modulo 4096. A gap is given up after kReorderGapMs, a block acknowledgement request moves the window, the
 *      end of an agreement hands everything over. Broadcast frames are not sorted.
 *    - Only frames that were encrypted with the present keys, except EAPOL before there is a pairwise key. All
 *      fragments of a frame with the same key and following packet numbers.
 *    - Frames with our own source address, or from others than the access point, are dropped.
 *
 * 5. Sending: send_data()
 *    The frame is copied. Each one gets a token that the chip returns; a token older than kTokenMs is a fault of the
 *    radio and makes service() return false. With kTxTokens in use the answer is Blocked. EAPOL goes out at a low rate,
 *    without aggregation, before data. Traffic class from the IP header, as WMM wants it.
 *
 * 6. Rates and power saving
 *    The firmware picks rates from the station record. read_rate() and read_rate_details() report the last data frame
 *    sent, or false. Power saving stays off during a join and the handshake and may follow later; with it on, beacons
 *    with our bit in the TIM have to wake the receiver.
 *
 * 7. Country and power: set_country(), read_channels()
 *    Until macOS names a country, only what is allowed everywhere: 2.4 GHz channels 1 to 11, 5 GHz only listening. The
 *    lower one of the country's limit, the device's calibrated limit and the access point's (country and power
 *    constraint elements) counts. No frame leaves on a DFS channel before a beacon was heard there. A channel switch
 *    announcement is followed, or the link ends; it is never ignored.
 *
 * 8. The link ends: Failed
 *    Beacon loss: the firmware reports it or, after kBeaconLossMs without one, the host asks with a probe request
 *    and gives up when nothing comes back. On a radar channel it only listens for a beacon and never asks.
 *    Deauthentication and disassociation: last_disconnect_reason() is the reason of the frame. Reason 15 only if it was
 *    really given: macOS then asks the user for the password. In disconnect() the access point gets a deauthentication
 *    frame, but its delivery is not waited for.
 *
 * 9. Always
 *    - No call takes more than kCallMs, except start(), stop() and scan(). A command whose answer takes longer has to be
 *      sent in one call and answered in service().
 *    - An answer that never comes, a reset of the firmware or an error of the DMA: service() returns false. stop() then
 *      works without the firmware's help, and nothing is written to memory after it returns.
 *    - Lengths and offsets from the firmware are checked like those from the air.
 *    - Only the last two bytes of an address in logs (mac_tag()), never a key, a password or a frame's content. */

#include "wifi_radio.hpp"

namespace malum::mt6893_wifi {

inline constexpr unsigned kCallMs = 300;
inline constexpr unsigned kJoinMs = 10000; // RadioLink::join()

enum class JoinStep : uint8_t { Idle, Channel, Authenticate, Associate, Station };

struct JoinLimit {
    JoinStep step;
    unsigned ms; // For the step as a whole, repeats included.
};
inline constexpr JoinLimit kJoinSteps[]{
    {JoinStep::Channel, 2000},
    {JoinStep::Authenticate, 1500}, // Not with WPA3: SaeJoin has its own limits.
    {JoinStep::Associate, 3000},    // With one "come back later".
    {JoinStep::Station, 500},
};
inline constexpr unsigned kFrameTries = 3, kFrameAnswerMs = 400;

inline constexpr unsigned kReorderWindow = 64, kReorderGapMs = 100;
inline constexpr unsigned kTxTokens = 256, kTokenMs = 5000;
inline constexpr unsigned kBeaconLossMs = 3000;

constexpr unsigned join_steps_ms() noexcept {
    unsigned total = 0;
    for (const auto &limit : kJoinSteps)
        total += limit.ms;
    return total;
}
static_assert(join_steps_ms() <= kJoinMs);
static_assert(kFrameTries * kFrameAnswerMs <= kJoinSteps[1].ms);

// Is sequence number `a` before `b`? Both of 12 bits.
constexpr bool sequence_before(unsigned a, unsigned b) noexcept {
    return a != b && ((b - a) & 0xfffu) < 0x800u;
}
static_assert(sequence_before(4095, 0) && !sequence_before(0, 4095) && !sequence_before(7, 7));

} // namespace malum::mt6893_wifi

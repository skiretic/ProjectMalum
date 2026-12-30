// SPDX-License-Identifier: MIT
/* Received data frames as the MT6893 stores them, for tests. */
#pragma once
#include "mt6893_connsys_model.hpp"
#include "mt6893_wifi_frames.hpp"

namespace model {
using malum::mt6893_wifi::copy;
using malum::mt6893_wifi::put16;

inline const uint8_t kOwn[6] = {2, 0, 0, 0, 0, 1}, kAp[6] = {2, 0, 0, 0, 0, 2}, kPeer[6] = {2, 0, 0, 0, 0, 3};
inline const uint8_t kAll[6] = {255, 255, 255, 255, 255, 255};

struct Air {
    uint32_t sequence = 0, tid = 0, fragment = 0, key = 0;
    uint64_t number = 0;
    bool qos = true, retry = false, more = false, aggregate = false, ethernet = false, encrypted = true, mismatch = false;
    unsigned part = 0;
    const uint8_t *receiver = kOwn, *sender = kAp, *source = kPeer;
};

inline Buffer llc(uint16_t type, const Buffer &payload) {
    Buffer b{0xAA, 0xAA, 3, 0, 0, 0, static_cast<uint8_t>(type >> 8), static_cast<uint8_t>(type)};
    b.insert(b.end(), payload.begin(), payload.end());
    return b;
}

/* What the chip stores for a frame: descriptor, groups 4 and 1, frame. */
inline Buffer received(const Air &a, const Buffer &body) {
    const uint32_t control = 0x0208u | (a.qos ? 0x80u : 0) | (a.retry ? 0x800u : 0) | (a.more ? 0x400u : 0) | (a.encrypted ? 0x4000u : 0);
    const uint32_t sequence = a.sequence << 4 | a.fragment, qos = a.tid | (a.aggregate ? 0x80u : 0);
    Buffer b(24 + 16 + 16);
    put16(&b[24], control);
    copy(&b[26], a.sender, 6);
    put16(&b[32], sequence);
    put16(&b[34], qos);
    for (int i = 0; i < 6; ++i) b[40 + i] = static_cast<uint8_t>(a.number >> i * 8);
    if (a.ethernet) {
        b.insert(b.end(), body.begin(), body.end());
    } else {
        Buffer h(a.qos ? 26 : 24);
        put16(&h[0], control);
        copy(&h[4], a.receiver, 6);
        copy(&h[10], a.sender, 6);
        copy(&h[16], a.source, 6);
        put16(&h[22], sequence);
        if (a.qos) put16(&h[24], qos);
        if (a.part) h.resize(h.size() + 2);
        b.insert(b.end(), h.begin(), h.end());
        b.insert(b.end(), body.begin(), body.end());
    }
    put32(b, 0, static_cast<uint32_t>(b.size()) | 2u << 27);
    put32(b, 4, 5u | 1u << 14 | 1u << 11 | (a.encrypted || a.mismatch ? 4u << 16 : 0) | a.key << 21 | (a.mismatch ? 1u << 23 : 0));
    put32(b, 8, a.ethernet ? 1u << 13 : 0);
    put32(b, 12, a.receiver[0] & 1 ? 3u << 16 : 1u << 16);
    put32(b, 16, a.part);
    return b;
}

inline Buffer ethernet(const uint8_t *to, const uint8_t *from, uint16_t type, const Buffer &payload) {
    Buffer b(to, to + 6);
    b.insert(b.end(), from, from + 6);
    b.insert(b.end(), {static_cast<uint8_t>(type >> 8), static_cast<uint8_t>(type)});
    b.insert(b.end(), payload.begin(), payload.end());
    return b;
}
} // namespace model

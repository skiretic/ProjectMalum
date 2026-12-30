// SPDX-License-Identifier: MIT
#pragma once
/* Input buffers that share a cache line with something else, for mt6893_usb_dma.cpp. Host-testable.
 *
 * The controller writes to RAM behind the caches. If the CPU writes to the rest of such a line during the transfer, the
 * line gets dirty, and its write-back, whether by eviction or by the maintenance after the transfer, puts old bytes over
 * the controller's. No cache maintenance can prevent that, so these transfers go through a buffer of their own.
 *
 * IODMACommand can do that itself: with fForceDoubleBuffer set, prepare() makes a copy buffer for the whole transfer,
 * hands out its addresses, and synchronize() and complete() copy. Three things are missing here:
 *  - nothing sets the flag for a transfer that may not be split, and prepare() ignores it unless fCheckAddressing is set
 *  - its buffer has to lie below 4 GB, where this device has no RAM for macOS, or, in the USB stack's version, has no
 *    alignment
 *  - AppleUSBHostControllerDMACommand copies the data back before the cache maintenance of complete()
 * It also gives out the copy buffer's addresses from the transfer's offset in the original on, but copies to and from the
 * buffer's start. So a transfer at an offset looks like one at 0 while it is prepared (hidden_offset()), and only the
 * functions that copy see the real offset. */

#include <stddef.h>
#include <stdint.h>

namespace malum::mt6893_usb {

inline constexpr uint64_t kCacheLine = 64u; /* Cortex-A55 and A78 */
inline constexpr uint32_t kDirectionIn = 1u, kDirectionOut = 2u;

/* walk(offset, segment) returns the physical address at an offset and sets the length that is contiguous there. */
template <class Walk> bool shares_cache_line(Walk &&walk, uint64_t offset, uint64_t length) noexcept {
    while (length != 0u) {
        uint64_t segment = 0u;
        const uint64_t pa = walk(offset, segment);
        if (pa == 0u || segment == 0u) return false; /* prepare() will fail on it */
        if (segment > length) segment = length;
        if (((pa | segment) & (kCacheLine - 1u)) != 0u) return true;
        offset += segment;
        length -= segment;
    }
    return false;
}

/* Fields of IODMACommand and its private part. build_mt6893_kext.py checks the instructions that use them. */
class DmaCommand {
  public:
    explicit DmaCommand(void *command) noexcept
        : command_(static_cast<uint8_t *>(command)), state_(at<uint8_t *>(command_, 112u)) {}
    void *mapper() const noexcept { return at<void *>(command_, 64u); }
    void *memory() const noexcept { return at<void *>(command_, 72u); }
    uint32_t active() const noexcept { return at<uint32_t>(command_, 104u); }
    uint64_t total_length() const noexcept { return at<uint64_t>(state_, 64u); }
    /* AppleUSBHostControllerDMACommand's own copy of memory that the controller can't reach: whole pages. */
    bool has_own_copy() const noexcept { return at<void *>(command_, 136u) != nullptr; }
    uint64_t &prepared_offset() const noexcept { return at<uint64_t>(state_, 96u); }
    /* fNextOffset: the kernel uses it only with a mapper. Counts only with a copy buffer; 0: nothing is hidden. */
    uint64_t &hidden_offset() const noexcept { return at<uint64_t>(state_, 256u); }
    uint64_t prepared_length() const noexcept { return at<uint64_t>(state_, 104u); }
    void *copy() const noexcept { return at<void *>(state_, 176u); }
    uint8_t &check_addressing() const noexcept { return state_[117u]; }
    bool iterate_only() const noexcept { return state_[118u] != 0u; }
    uint8_t &force_double_buffer() const noexcept { return state_[125u]; }

  private:
    template <typename T> static T &at(uint8_t *base, uint32_t offset) noexcept {
        return *reinterpret_cast<T *>(base + offset);
    }
    uint8_t *command_;
    uint8_t *state_;
};

/* Calls one of the kernel's functions that compare or copy with the transfer's real offset. */
template <class Call> auto with_real_offset(const DmaCommand &c, Call &&call) noexcept {
    const uint64_t offset = c.active() != 0u && c.copy() ? c.hidden_offset() : 0u;
    if (offset == 0u) return call();
    c.prepared_offset() = offset;
    const auto result = call();
    c.prepared_offset() = 0u;
    return result;
}

/* prepare() of a USB command. Kernel supplies direction, walk, prepare, copy_out, store and unprotected. */
template <class Kernel>
auto prepare_command(Kernel &kernel, void *command, uint64_t offset, uint64_t length,
                     bool synchronize) noexcept {
    const DmaCommand c{command};
    void *const md = c.memory();
    const uint64_t bytes = length != 0u ? length : c.active() == 0u ? c.total_length() : 0u;
    bool bounce = false;
    if (c.active() == 0u) c.hidden_offset() = 0u;
    if (md && c.active() == 0u && !c.iterate_only() && (kernel.direction(md) & 3u) != kDirectionOut)
        bounce = shares_cache_line(
            [&](uint64_t at, uint64_t &segment) { return kernel.walk(md, at, segment); }, offset, bytes);
    if (bounce && offset != 0u) {
        if (c.has_own_copy()) {
            bounce = false;
        } else if (c.mapper()) {
            kernel.unprotected(offset, bytes);
            bounce = false;
        }
    }
    if (!bounce)
        return with_real_offset(c, [&] { return kernel.prepare(command, offset, length, synchronize); });

    const uint8_t check = c.check_addressing();
    c.check_addressing() = 1u;
    c.force_double_buffer() = 1u;
    const auto result = kernel.prepare(command, offset, length, synchronize);
    c.check_addressing() = check;
    c.force_double_buffer() = 0u;
    if (result == decltype(result){} && c.copy()) {
        /* What the device does not write, after a short packet, keeps its value. */
        kernel.copy_out(command);
        kernel.store(c.copy(), c.prepared_length());
        c.hidden_offset() = offset;
        c.prepared_offset() = 0u;
    }
    return result;
}

/* synchronize() of a USB command, which copies. Kernel supplies drop, store and synchronize. */
template <class Kernel> auto synchronize_command(Kernel &kernel, void *command, uint32_t options) noexcept {
    const DmaCommand c{command};
    /* What the cache may have fetched meanwhile. */
    if ((options & 3u) == kDirectionIn && c.active() != 0u && c.copy())
        kernel.drop(c.copy(), c.prepared_length());
    const auto result = with_real_offset(c, [&] { return kernel.synchronize(command, options); });
    /* AppleUSBHostControllerDMACommand::prepare() copies the old bytes again, after prepare_command() stored them, if the
     * memory is for both directions. Left in the cache they would come over the device's later. */
    if ((options & 3u) == kDirectionOut && c.active() != 0u && c.copy())
        kernel.store(c.copy(), c.prepared_length());
    return result;
}

} // namespace malum::mt6893_usb

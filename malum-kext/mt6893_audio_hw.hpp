#pragma once
/* The real speakers of the MT6893 (mt6893_audio_hw.cpp). One caller at a time, from a thread that may sleep, except where
 * noted. */

#include <stdint.h>

namespace malum::mt6893_audio::hw {

/* Once, before the audio device is made: everything off, whatever Linux left. False: no real audio, the reason is logged. */
bool open() noexcept;
/* Plays the silent ring from its start. Takes about 60 ms, or 10 if the last stop was less than rest() ago. */
bool start(uint64_t phys, uint32_t bytes) noexcept;
/* Byte offset in the ring. May be called at any time and from any thread. */
bool position(uint32_t &at) noexcept;
/* Every 10 ms while it plays. False: it has failed, and the speakers are off. */
bool tick() noexcept;
void stop() noexcept;
/* Powers the codec down, some seconds after stop(). */
void rest() noexcept;
/* In a panic: the gain field to 0, so that a ring that repeats is not heard. One register write, from any context. */
void mute() noexcept;
/* For a halt: ends the DMA. False: not within the time. */
bool quiesce(uint32_t wait_ms) noexcept;

} // namespace malum::mt6893_audio::hw

// SPDX-License-Identifier: MIT
#pragma once
/* The real speakers, headphones and microphone of the MT6893 (mt6893_audio_hw.cpp). One caller at a time, from a thread that may sleep, except where
 * noted. */

#include <stdint.h>

#include "mt6893_audio_jack.hpp"
#include "mt6893_audio_proof.hpp"

namespace malum::mt6893_audio::hw {

enum class Stream : uint32_t { Speakers, Microphone };

/* Once, before the audio device is made: everything off, whatever Linux left. False: no real audio, the reason is logged. */
bool open() noexcept;
bool has_microphone() noexcept; /* after open() */
/* Plays the silent ring from its start, or records into it, 8 bytes a frame. Playing takes about 60 ms to start, or 10 if the
 * last stop was less than rest() ago, recording 10. */
bool start(Stream stream, uint64_t phys, uint32_t bytes) noexcept;
/* Byte offset in the ring. May be called at any time and from any thread. */
bool position(Stream stream, uint32_t &at) noexcept;
/* Every 10 ms while it runs. False: it has failed and is off, or, with `stopped`, it was not running: another thread has stopped it while
 * this one was waiting for its turn, which is no failure. */
bool tick(Stream stream, bool *stopped = nullptr) noexcept;
void stop(Stream stream) noexcept;
/* The sound goes to the headphones, or nowhere: the speakers are off. */
bool headphones() noexcept;
/* malum_audio_jack=3: the speakers never go on, and without a plug there is no sound. After open(). */
bool headphones_only() noexcept;
/* Only in the speakers' own hands-on test: from the next tick() on the gain field may go up to kTestWalls[part]. */
void test_wall(uint32_t part) noexcept;
bool amplifier_state(AmplifierState &s) noexcept;
bool loud() noexcept; /* and as loud as in Android, malum_audio_loud=1 */
/* Path::stay_quiet() and Path::audible(). */
void stay_quiet() noexcept;
bool audible() noexcept;
/* What the last tick saw at the jack. For the thread that calls tick(). */
jack::State plug() noexcept;
/* What it says now, while nothing plays. */
jack::State glance_at_jack() noexcept;
/* For a test, instead of tick() while nothing plays. */
bool look_at_jack() noexcept;
/* For a test, while the speakers' stream runs. */
bool reading(Reading &r) noexcept;
bool monitors(Reading &r) noexcept;
bool snapshot(Snapshot &s) noexcept;
bool amplifiers(uint32_t &now) noexcept; /* only reads; see AudioPath */
/* For a test, before start(): the other of the two word settings. */
void other_word(bool other) noexcept;
/* For a test of the detection: sets it up from the beginning, about 300 ms. */
bool set_up_jack() noexcept;
/* Where tick() notes what the jack does, or null. For the thread that calls tick(), which owns them. */
void keep_jack_notes(jack::Notes *notes) noexcept;
/* Powers the playing half of the codec down, some seconds after stop(). */
void rest() noexcept;
/* In a panic: the gain field to 0, so that a ring that repeats is not heard. One register write, from any context. */
void mute() noexcept;
/* For the safety layer's thread, once a second: if a stream runs and tick() has not come for kSilentMs, the gain field goes to 0, since
 * the ring repeats by itself. The driver finds that when it goes on, and ends the stream; the next start is as always. Waits for nobody. */
inline constexpr uint32_t kSilentMs = 1000u;
void check_alive() noexcept;
uint32_t alone_ms() noexcept; /* the longest time after which it had to, 0: never */
/* For a halt: ends the DMA. False: not within the time. */
bool quiesce(uint32_t wait_ms) noexcept;

} // namespace malum::mt6893_audio::hw

#pragma once
/* The long answers (R2) of an SD card: its size, and the layout that sd_cid.hpp reads. For controllers that keep all 128 bits.
 * From Sven Guenther's port to the Radxa ROCK 5B (pull request 57 of Project Malum). */

#include <stdint.h>

namespace malum::sd {

/* Convert the controller's full 128-bit R2 response (RESP0..3, with CRC7+stop in RESP0[7:0])
 * to SDHCI's 120-bit R2 layout expected by malum::sd::decode_sdhci_cid(). */
inline void r2_to_sdhci(const uint32_t in[4], uint32_t out[4]) noexcept {
    out[0] = (in[0] >> 8) | (in[1] << 24);
    out[1] = (in[1] >> 8) | (in[2] << 24);
    out[2] = (in[2] >> 8) | (in[3] << 24);
    out[3] = (in[3] >> 8);
}

/* Decode SD CSD (v1.0 or v2.0) from the controller's raw RESP0..3 (bits [31:0]..[127:96]).
 * Returns total 512-byte sector count, or 0 if CSD structure is unsupported/invalid. */
inline uint64_t decode_csd_blocks(const uint32_t resp[4]) noexcept {
    if (!resp) return 0ULL;
    const uint32_t r3 = resp[3]; /* CSD[127:96] */
    const uint32_t r2 = resp[2]; /* CSD[95:64]  */
    const uint32_t r1 = resp[1]; /* CSD[63:32]  */
    const uint32_t csd_struct = (r3 >> 30) & 0x3u;

    if (csd_struct == 1u) {
        /* CSD Version 2.0 (SDHC/SDXC): C_SIZE = CSD[69:48] -> (r2[5:0] << 16) | r1[31:16].
         * Capacity = (C_SIZE + 1) * 512 KiB = (C_SIZE + 1) * 1024 blocks of 512 B. */
        const uint64_t c_size = (static_cast<uint64_t>(r2 & 0x3Fu) << 16) | ((r1 >> 16) & 0xFFFFu);
        return (c_size + 1ULL) * 1024ULL;
    }
    if (csd_struct == 0u) {
        /* CSD Version 1.0 (SDSC):
         *   READ_BL_LEN = CSD[83:80] = (r2 >> 16) & 0xF
         *   C_SIZE      = CSD[73:62] = ((r2 & 0x3FF) << 2) | (r1 >> 30)
         *   C_SIZE_MULT = CSD[49:47] = (r1 >> 15) & 0x7 */
        const uint32_t read_bl_len = (r2 >> 16) & 0xFu;
        if (read_bl_len < 9u || read_bl_len > 11u) return 0ULL;
        const uint64_t c_size = (static_cast<uint64_t>(r2 & 0x3FFu) << 2) | ((r1 >> 30) & 0x3u);
        const uint32_t c_size_mult = (r1 >> 15) & 0x7u;
        const uint64_t mult = 1ULL << (c_size_mult + 2u);
        const uint64_t block_len = 1ULL << read_bl_len;
        const uint64_t bytes = (c_size + 1ULL) * mult * block_len;
        return bytes / 512ULL;
    }
    return 0ULL;
}

} // namespace malum::sd

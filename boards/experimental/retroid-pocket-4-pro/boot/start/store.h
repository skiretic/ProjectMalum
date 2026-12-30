/* SPDX-License-Identifier: MIT
 *
 * The partition that holds macOS kernel images, and the choice between macOS and Linux at a start. Shared by the program
 * that Linux's early start-up runs (start.c) and by the first stage that the bootloader runs. No library, no allocation.
 * image_store.py has its own copy of the layout. Little endian, sectors of 512 bytes, counted from the partition's start:
 *
 *   0, 8         two copies of the state; the valid one with the higher sequence number counts
 *   16, 24       the headers of slots 0 and 1
 *   2048         slot 0; slot 1 follows. Both have (sectors - 2048) / 2, rounded down to a full MiB
 *
 * An update writes the older slot and its header last, so the other image stays usable at every moment. */
#ifndef MT6893_STORE_H
#define MT6893_STORE_H
#include <stdint.h>
#include "../ramlog.h"

#define STORE_SECTOR 512u
#define STORE_STATE_AT(copy) ((copy) * 8u)
#define STORE_HEADER_AT(slot) (16u + (slot) * 8u)
#define STORE_DATA_AT 2048u
#define STORE_MIN_SECTORS (2048u * 9u)
#define STORE_IMAGE_MAX (256u << 20) /* the first stage has 507 MiB for it */
#define STORE_MAX_TRIES 2u           /* starts without a known good end, then Linux */
#define STORE_MAX_WAIT 10u

/* A part of a disk. read() takes sectors of the whole disk and returns 0 on success. */
struct disk {
    int (*read)(void *context, uint64_t sector, uint32_t count, void *to);
    void *context;
    uint64_t sectors; /* of the whole disk */
};

struct store_header {
    char magic[8];              /* "MALUMIMG" */
    uint32_t version, sequence; /* 1; the higher one is the newer image */
    uint64_t bytes, created;    /* of the image; Unix time */
    uint8_t sha256[32];
    char name[32], args[256]; /* both end with a zero; args: more words for the loader */
    uint8_t reserved[156];
    uint32_t crc; /* of everything before it, as zlib's crc32 */
};
struct store_state {
    char magic[8];              /* "MALUMSEL" */
    uint32_t version, sequence; /* 1 */
    uint8_t standard, once, tries,
        wait_s; /* STORE_*; the next start only; starts since a good end; seconds for the key */
    uint8_t light, reserved[487]; /* the backlight for macOS, 0 to 255 */
    uint32_t crc;
};
_Static_assert(sizeof(struct store_header) == STORE_SECTOR && sizeof(struct store_state) == STORE_SECTOR,
               "one sector each");

enum { STORE_LINUX, STORE_MACOS };
enum { LAST_UNKNOWN, LAST_GOOD, LAST_BAD }; /* how the last macOS start ended */

static inline uint32_t store_crc_add(uint32_t crc, const void *data, uint64_t size) {
    const uint8_t *p = (const uint8_t *)data;
    while (size--) {
        crc ^= *p++;
        for (int bit = 0; bit < 8; ++bit)
            crc = (crc >> 1) ^ (crc & 1 ? 0xedb88320u : 0);
    }
    return crc;
}
static inline uint32_t store_crc(const void *data, uint64_t size) {
    return ~store_crc_add(~0u, data, size);
}

static inline int store_same(const void *a, const void *b, uint32_t size) {
    const uint8_t *x = (const uint8_t *)a, *y = (const uint8_t *)b;
    uint8_t differ = 0;
    while (size--)
        differ |= *x++ ^ *y++;
    return !differ;
}

/* ---- SHA-256 */
struct sha256 {
    uint32_t h[8];
    uint64_t bytes;
    uint8_t block[64];
};

static inline uint32_t sha_rotate(uint32_t v, uint32_t n) {
    return v >> n | v << (32 - n);
}

static inline void sha256_block(uint32_t h[8], const uint8_t *p) {
    static const uint32_t k[64] = {
        0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b, 0x59f111f1, 0x923f82a4, 0xab1c5ed5,
        0xd807aa98, 0x12835b01, 0x243185be, 0x550c7dc3, 0x72be5d74, 0x80deb1fe, 0x9bdc06a7, 0xc19bf174,
        0xe49b69c1, 0xefbe4786, 0x0fc19dc6, 0x240ca1cc, 0x2de92c6f, 0x4a7484aa, 0x5cb0a9dc, 0x76f988da,
        0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7, 0xc6e00bf3, 0xd5a79147, 0x06ca6351, 0x14292967,
        0x27b70a85, 0x2e1b2138, 0x4d2c6dfc, 0x53380d13, 0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85,
        0xa2bfe8a1, 0xa81a664b, 0xc24b8b70, 0xc76c51a3, 0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070,
        0x19a4c116, 0x1e376c08, 0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a, 0x5b9cca4f, 0x682e6ff3,
        0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208, 0x90befffa, 0xa4506ceb, 0xbef9a3f7, 0xc67178f2};
    uint32_t w[64], v[8];
    for (uint32_t i = 0; i < 16; ++i)
        w[i] = (uint32_t)p[i * 4] << 24 | (uint32_t)p[i * 4 + 1] << 16 | (uint32_t)p[i * 4 + 2] << 8 |
               p[i * 4 + 3];
    for (uint32_t i = 16; i < 64; ++i)
        w[i] = w[i - 16] + w[i - 7] +
               (sha_rotate(w[i - 15], 7) ^ sha_rotate(w[i - 15], 18) ^ w[i - 15] >> 3) +
               (sha_rotate(w[i - 2], 17) ^ sha_rotate(w[i - 2], 19) ^ w[i - 2] >> 10);
    for (uint32_t i = 0; i < 8; ++i)
        v[i] = h[i];
    for (uint32_t i = 0; i < 64; ++i) {
        const uint32_t a = v[7] + (sha_rotate(v[4], 6) ^ sha_rotate(v[4], 11) ^ sha_rotate(v[4], 25)) +
                           ((v[4] & v[5]) ^ (~v[4] & v[6])) + k[i] + w[i];
        const uint32_t b = (sha_rotate(v[0], 2) ^ sha_rotate(v[0], 13) ^ sha_rotate(v[0], 22)) +
                           ((v[0] & v[1]) ^ (v[0] & v[2]) ^ (v[1] & v[2]));
        for (uint32_t j = 7; j; --j)
            v[j] = v[j - 1];
        v[4] += a;
        v[0] = a + b;
    }
    for (uint32_t i = 0; i < 8; ++i)
        h[i] += v[i];
}

#ifndef SHA256_BLOCK /* the first stage has its own, without memory accesses: nothing is cached there */
#define SHA256_BLOCK sha256_block
#endif

static inline void sha256_start(struct sha256 *s) {
    static const uint32_t first[8] = {0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a,
                                      0x510e527f, 0x9b05688c, 0x1f83d9ab, 0x5be0cd19};
    for (uint32_t i = 0; i < 8; ++i)
        s->h[i] = first[i];
    s->bytes = 0;
}
static inline void sha256_add(struct sha256 *s, const void *data, uint64_t size) {
    const uint8_t *p = (const uint8_t *)data;
    while (size) {
        const uint32_t have = s->bytes & 63;
        if (!have && size >= 64) {
            SHA256_BLOCK(s->h, p);
            p += 64;
            size -= 64;
            s->bytes += 64;
            continue;
        }
        s->block[have] = *p++;
        --size;
        if (!(++s->bytes & 63)) SHA256_BLOCK(s->h, s->block);
    }
}
static inline void sha256_end(struct sha256 *s, uint8_t out[32]) {
    const uint64_t bits = s->bytes * 8;
    uint8_t tail[8];
    static const uint8_t one = 0x80, zero = 0;
    for (uint32_t i = 0; i < 8; ++i)
        tail[i] = (uint8_t)(bits >> (56 - 8 * i));
    sha256_add(s, &one, 1);
    while ((s->bytes & 63) != 56)
        sha256_add(s, &zero, 1);
    sha256_add(s, tail, 8);
    for (uint32_t i = 0; i < 32; ++i)
        out[i] = (uint8_t)(s->h[i / 4] >> (24 - 8 * (i % 4)));
}

/* ---- finding the partition: the primary GPT, else the one at the end of the disk */
static inline uint32_t le32(const uint8_t *p) {
    return p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}
static inline uint64_t le64(const uint8_t *p) {
    return le32(p) | (uint64_t)le32(p + 4) << 32;
}

/* "9C4F2E61-7B1D-..." to the 16 bytes of the table: its first three groups are little endian. 0 on success. */
static inline int guid_bytes(const char *text, uint8_t out[16]) {
    static const uint8_t order[16] = {3, 2, 1, 0, 5, 4, 7, 6, 8, 9, 10, 11, 12, 13, 14, 15};
    for (uint32_t i = 0; i < 16; ++i) {
        uint32_t v = 0;
        if ((i == 4 || i == 6 || i == 8 || i == 10) && *text++ != '-') return 1;
        for (uint32_t n = 0; n < 2; ++n) {
            const uint32_t c = (uint8_t)*text++;
            const uint32_t d = c >= '0' && c <= '9'                 ? c - '0'
                               : (c | 32) >= 'a' && (c | 32) <= 'f' ? (c | 32) - 'a' + 10
                                                                    : 16;
            if (d > 15) return 1;
            v = v << 4 | d;
        }
        out[order[i]] = (uint8_t)v;
    }
    return *text != 0;
}

/* `sector` is a buffer of one sector. Returns 0 and the partition, or what is wrong. */
static inline const char *find_in_table(const struct disk *d, uint64_t at, const uint8_t unique[16],
                                        uint8_t *sector, uint64_t *first, uint64_t *sectors) {
    if (d->read(d->context, at, 1, sector)) return "the partition table cannot be read";
    const uint32_t size = le32(sector + 12), sum = le32(sector + 16);
    if (!store_same(sector, "EFI PART", 8) || size < 92 || size > STORE_SECTOR || le64(sector + 24) != at)
        return "no partition table";
    for (uint32_t i = 16; i < 20; ++i)
        sector[i] = 0;
    if (store_crc(sector, size) != sum) return "the partition table's checksum is wrong";
    const uint64_t entries = le64(sector + 72), usable = le64(sector + 40), last_usable = le64(sector + 48);
    const uint32_t count = le32(sector + 80), entry = le32(sector + 84), entries_sum = le32(sector + 88);
    if (entry != 128 || !count || count > 1024 || entries >= d->sectors || last_usable >= d->sectors ||
        usable > last_usable)
        return "an unusual partition table";
    uint32_t crc = ~0u, found = 0;
    for (uint32_t i = 0; i < count; ++i) {
        const uint8_t *const e = sector + (i % 4) * 128;
        if (!(i % 4) && d->read(d->context, entries + i / 4, 1, sector))
            return "the partition table cannot be read";
        crc = store_crc_add(crc, e, 128);
        if (!store_same(e + 16, unique, 16)) continue;
        const uint64_t a = le64(e + 32), b = le64(e + 40);
        if (a < usable || b > last_usable || b < a) return "the partition is outside of the disk";
        *first = a;
        *sectors = b - a + 1;
        ++found;
    }
    if (~crc != entries_sum) return "the partition table's checksum is wrong";
    return found == 1 ? 0 : found ? "two partitions have the same number" : "no partition for macOS images";
}
static inline const char *find_partition(const struct disk *d, const char *guid, uint8_t *sector,
                                         uint64_t *first, uint64_t *sectors) {
    uint8_t unique[16];
    if (guid_bytes(guid, unique) || d->sectors < 68) return "BUG: not a partition number";
    const char *const why = find_in_table(d, 1, unique, sector, first, sectors);
    if (!why || !find_in_table(d, d->sectors - 1, unique, sector, first, sectors)) return 0;
    return why;
}

/* ---- images */
static inline uint64_t slot_sectors(uint64_t sectors) {
    return (sectors - STORE_DATA_AT) / 2 / 2048 * 2048;
}
static inline uint64_t slot_at(uint64_t sectors, uint32_t slot) {
    return STORE_DATA_AT + slot * slot_sectors(sectors);
}

static inline int ends(const char *text, uint32_t size) {
    while (size--)
        if (!*text++) return 1;
    return 0;
}
static inline int header_valid(const struct store_header *h, uint64_t sectors) {
    if (!store_same(h->magic, "MALUMIMG", 8) || h->version != 1 || store_crc(h, sizeof *h - 4) != h->crc)
        return 0;
    if (h->bytes < 4096 || h->bytes > STORE_IMAGE_MAX || (h->bytes + 511) / 512 > slot_sectors(sectors))
        return 0;
    if (!ends(h->name, sizeof h->name) || !ends(h->args, sizeof h->args)) return 0;
    for (const char *p = h->args; *p; ++p)
        if (*p < ' ' || *p > '~') return 0;
    for (const char *p = h->name; *p; ++p)
        if (*p < ' ' || *p > '~') return 0;
    return 1;
}
/* The slots with a valid header, the newest first. Returns how many. */
static inline uint32_t read_headers(const struct disk *d, uint64_t first, uint64_t sectors,
                                    struct store_header h[2], uint32_t slot[2]) {
    uint32_t good[2], n = 0;
    if (sectors < STORE_MIN_SECTORS) return 0;
    for (uint32_t i = 0; i < 2; ++i)
        good[i] = !d->read(d->context, first + STORE_HEADER_AT(i), 1, &h[i]) && header_valid(&h[i], sectors);
    const uint32_t newest = good[1] && (!good[0] || (int32_t)(h[1].sequence - h[0].sequence) > 0);
    if (good[newest]) slot[n++] = newest;
    if (good[!newest]) slot[n++] = !newest;
    return n;
}

/* Every arm64 kernel image, and so our loader, has this at 0x38. */
static inline int is_image(const uint8_t *start) {
    return store_same(start + 0x38, "ARM\x64", 4);
}

/* ---- the choice */
static inline int state_valid(const struct store_state *s) {
    return store_same(s->magic, "MALUMSEL", 8) && s->version == 1 && store_crc(s, sizeof *s - 4) == s->crc &&
           s->standard <= STORE_MACOS && s->once <= 1 && s->wait_s <= STORE_MAX_WAIT;
}
/* The valid state, or -1. The other copy is the one to write next. */
static inline int newest_state(const struct store_state s[2]) {
    const int a = state_valid(&s[0]), b = state_valid(&s[1]);
    return a && b ? (int32_t)(s[1].sequence - s[0].sequence) > 0 : a ? 0 : b ? 1 : -1;
}
static inline void first_state(struct store_state *s) {
    for (uint32_t i = 0; i < 8; ++i)
        s->magic[i] = "MALUMSEL"[i];
    s->version = 1;
    s->wait_s = 2;
}
static inline void seal_state(struct store_state *s) {
    ++s->sequence;
    s->crc = store_crc(s, sizeof *s - 4);
}

/* How the last start of macOS ended: its log is still in memory unless the power was cut. A reset may flip a few bits. */
#define STORE_LOG_MAGIC 0x474f4c3339383654ULL /* loader.c LOG_MAGIC */
static inline uint32_t bits_set(uint64_t v) {
    uint32_t n = 0;
    for (; v; v &= v - 1)
        ++n;
    return n;
}
static inline int how_it_ended(uint64_t magic, uint64_t end) {
    if (bits_set(magic ^ STORE_LOG_MAGIC) > 4) return LAST_UNKNOWN;
    return bits_set(end ^ RL_END_GOOD) > 4 ? LAST_BAD : LAST_GOOD;
}

/* What to start without a key. Too many starts without a good end lead to Linux, unless this one was asked for. */
static inline int choose(const struct store_state *s, int last, const char **why) {
    const uint32_t tries = last == LAST_GOOD ? 0 : s->tries;
    if (s->once) {
        *why = "asked for, this time only";
        return STORE_MACOS;
    }
    if (s->standard != STORE_MACOS) {
        *why = "the standard";
        return STORE_LINUX;
    }
    if (tries && last == LAST_BAD) {
        *why = "the last start of macOS did not end well";
        return STORE_LINUX;
    }
    if (tries >= STORE_MAX_TRIES) {
        *why = "macOS was started twice without a known good end";
        return STORE_LINUX;
    }
    *why = "the standard";
    return STORE_MACOS;
}
/* The state after a choice. For macOS it has to be on the disk before the start: else a hang could repeat for ever.
 * Returns whether it has to be written. */
static inline int next_state(struct store_state *s, int last, int choice) {
    const uint32_t once = s->once, tries = s->tries;
    if (last == LAST_GOOD) s->tries = 0;
    s->once = 0;
    if (choice == STORE_MACOS && s->tries < 255) ++s->tries;
    return choice == STORE_MACOS || once || tries != s->tries;
}
#endif

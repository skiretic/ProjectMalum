/* SPDX-License-Identifier: MIT */
/* Compiled shaders on disk: make a key, add what counts, read; if there is nothing, write. */
#ifndef MFV9_CACHE_H
#define MFV9_CACHE_H
#include "mfv3d.h"
#include "util/mesa-blake3.h"

struct mfv9_cache_key {
    struct mesa_blake3 h;
    blake3_hash key;
};
void mfv9_cache_key(struct mfv9_cache_key *k, const char *what);
void mfv9_cache_key_add(struct mfv9_cache_key *k, const void *data, size_t n);
void *mfv9_cache_read(struct mf_device *dev, struct mfv9_cache_key *k, size_t *n);
void mfv9_cache_write(struct mf_device *dev, const struct mfv9_cache_key *k, void *data, size_t n);
#endif

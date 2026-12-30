// SPDX-License-Identifier: MIT
/* The buffers and textures that a pass uses: one struct mf_bo for each, which the job's list points at.
 * Part of mfcs.c, which is compiled as a whole; tests/g77/pass_buffers_test.c takes it alone. */
enum { RP_CHUNK_BOS = 128, RP_CHUNK_LISTS = 128 };

/* They stay where they are until the pass is over. A pass with more than RP_CHUNK_BOS has several of these, the newest first. */
struct rp_chunk {
    struct rp_chunk *next;
    uint32_t used, cap;
    /* a table by handle and address: the newest of each list, and the one before it in its list; both + 1, 0: none */
    uint8_t first[RP_CHUNK_LISTS], before[RP_CHUNK_BOS];
    struct mf_bo bo[];
};
_Static_assert(RP_CHUNK_BOS < 256, "one byte for each");

static uint32_t rp_chunk_list(uint32_t handle, uint32_t va) {
    return ((handle * 0x9e3779b1u) ^ ((va >> 4) * 0x85ebca6bu)) >> 25;
}
_Static_assert(RP_CHUNK_LISTS == 1 << (32 - 25), "rp_chunk_list");

/* The pass's wrapper of a buffer, or NULL. Buffers of a heap share its handle. 'search': looks at one after the other, as it was
 * before the table. *looked counts those it looked at. */
static struct mf_bo *rp_chunk_find(struct rp_chunk *c, uint32_t handle, uint32_t va, bool search, uint64_t *looked) {
    const uint32_t list = rp_chunk_list(handle, va);
    for (; c; c = c->next) {
        if (search) {
            for (uint32_t i = 0; i < c->used; i++, ++*looked)
                if (c->bo[i].handle == handle && c->bo[i].offset == va) return ++*looked, &c->bo[i];
            continue;
        }
        for (uint32_t i = c->first[list]; i; i = c->before[i - 1]) {
            ++*looked;
            if (c->bo[i - 1].handle == handle && c->bo[i - 1].offset == va) return &c->bo[i - 1];
        }
    }
    return NULL;
}

/* Room for one that rp_chunk_find did not find. NULL: no memory */
static struct mf_bo *rp_chunk_add(struct rp_chunk **chunks, uint32_t handle, uint32_t va) {
    struct rp_chunk *c = *chunks;
    if (!c || c->used == c->cap) {
        if (!(c = calloc(1, sizeof(*c) + RP_CHUNK_BOS * sizeof(struct mf_bo)))) return NULL;
        c->cap = RP_CHUNK_BOS;
        c->next = *chunks;
        *chunks = c;
    }
    const uint32_t list = rp_chunk_list(handle, va), i = c->used++;
    c->before[i] = c->first[list];
    c->first[list] = (uint8_t)(i + 1);
    return &c->bo[i];
}

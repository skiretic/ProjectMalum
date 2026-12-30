/* Ported from Pectin (github.com/Cosmo/pectin, 0235b232) by Cosmo; MIT license. */
#include "air_bc.h"
#include "bc67.h"

static nir_def *rgb565(nir_builder *b, nir_def *word, unsigned at) {
    nir_def *c[3];
    static const uint8_t shift[3] = {11, 5, 0}, bits[3] = {5, 6, 5};
    for (unsigned i = 0; i < 3; i++)
        c[i] = nir_fmul_imm(b, nir_u2f32(b, nir_ubitfield_extract_imm(b, word, at + shift[i], bits[i])),
                            1.0 / ((1 << bits[i]) - 1));
    return nir_vec(b, c, 3);
}

/* The two colours and two between them. In a BC1 block whose first colour is not the larger one, the third is
 * their average and the fourth transparent black. */
static nir_def *color_block(nir_builder *b, bool bc1, nir_def *ends, nir_def *indices, nir_def *texel) {
    nir_def *index = nir_iand_imm(b, nir_ushr(b, indices, nir_ishl_imm(b, texel, 1)), 3);
    nir_def *c0 = rgb565(b, ends, 0), *c1 = rgb565(b, ends, 16);
    nir_def *second = nir_ieq_imm(b, nir_iand_imm(b, index, 1), 1), *between = nir_uge_imm(b, index, 2);
    nir_def *t =
        nir_bcsel(b, between, nir_bcsel(b, second, nir_imm_float(b, 2.0f / 3), nir_imm_float(b, 1.0f / 3)),
                  nir_b2f32(b, second));
    nir_def *alpha = nir_imm_float(b, 1.0f), *black = nir_imm_false(b);
    if (bc1) {
        nir_def *three = nir_uge(b, nir_ushr_imm(b, ends, 16), nir_iand_imm(b, ends, 0xffff));
        t = nir_bcsel(b, nir_iand(b, three, between), nir_imm_float(b, 0.5f), t);
        black = nir_iand(b, three, nir_ieq_imm(b, index, 3));
        alpha = nir_bcsel(b, black, nir_imm_float(b, 0.0f), alpha);
    }
    nir_def *c = nir_flrp(b, c0, c1, nir_replicate(b, t, 3));
    if (bc1) c = nir_bcsel(b, black, nir_imm_vec3(b, 0, 0, 0), c);
    return nir_vec4(b, nir_channel(b, c, 0), nir_channel(b, c, 1), nir_channel(b, c, 2), alpha);
}

/* One channel: two values and six (or four, 0 and 1) between them, in 3-bit indices from bit 16 */
static nir_def *channel_block(nir_builder *b, bool is_signed, nir_def *lo, nir_def *hi, nir_def *texel) {
    nir_def *at = nir_iadd_imm(b, nir_imul_imm(b, texel, 3), 16);
    nir_def *low = nir_ior(b, nir_ushr(b, lo, at), nir_ishl(b, hi, nir_isub_imm(b, 32, at)));
    nir_def *index = nir_iand_imm(
        b, nir_bcsel(b, nir_uge_imm(b, at, 32), nir_ushr(b, hi, nir_iadd_imm(b, at, -32)), low), 7);
    nir_def *e[2], *v[2];
    for (unsigned i = 0; i < 2; i++) {
        e[i] = is_signed ? nir_ibitfield_extract_imm(b, lo, i * 8, 8)
                         : nir_ubitfield_extract_imm(b, lo, i * 8, 8);
        v[i] = is_signed
                   ? nir_fmax(b, nir_fmul_imm(b, nir_i2f32(b, e[i]), 1.0 / 127), nir_imm_float(b, -1.0f))
                   : nir_fmul_imm(b, nir_u2f32(b, e[i]), 1.0 / 255);
    }
    nir_def *eight = nir_ilt(b, e[1], e[0]);
    nir_def *step = nir_bcsel(b, eight, nir_imm_float(b, 1.0f / 7), nir_imm_float(b, 1.0f / 5));
    nir_def *t = nir_bcsel(b, nir_ult_imm(b, index, 2), nir_u2f32(b, index),
                           nir_fmul(b, nir_u2f32(b, nir_iadd_imm(b, index, -1)), step));
    nir_def *r = nir_flrp(b, v[0], v[1], t);
    nir_def *end = nir_bcsel(b, nir_ieq_imm(b, index, 6), nir_imm_float(b, is_signed ? -1.0f : 0.0f),
                             nir_imm_float(b, 1.0f));
    return nir_bcsel(b, nir_iand(b, nir_inot(b, eight), nir_uge_imm(b, index, 6)), end, r);
}

/* ---- BC6H and BC7: bc67.h as shader code, without loops, and only for the one texel --------------------------- */
/* Everything that depends on nothing but the block's mode is worked out here and picked by the mode in the shader. */
static nir_def *pick(nir_builder *b, nir_def *index, const uint32_t *table, unsigned n) {
    nir_def *all[64];
    for (unsigned i = 0; i < n; i++)
        all[i] = nir_imm_int(b, (int)table[i]);
    return nir_select_from_ssa_def_array(b, all, n, index);
}

static nir_def *low_bits(nir_builder *b, nir_def *n) { /* n below 32 */
    return nir_iadd_imm(b, nir_ishl(b, nir_imm_int(b, 1), n), -1);
}

/* the 'n' bits (0 to 16) of the block from bit 'at' on */
static nir_def *block_bits(nir_builder *b, nir_def *const w[4], nir_def *at, nir_def *n) {
    nir_def *word = nir_ushr_imm(b, at, 5), *shift = nir_iand_imm(b, at, 31);
    nir_def *all[5] = {w[0], w[1], w[2], w[3], nir_imm_int(b, 0)};
    nir_def *low = nir_select_from_ssa_def_array(b, all, 4, word);
    nir_def *high = nir_select_from_ssa_def_array(b, all + 1, 4, word);
    /* two shifts: one of 32 would be none */
    high = nir_ishl_imm(b, nir_ishl(b, high, nir_isub_imm(b, 31, shift)), 1);
    return nir_iand(b, nir_ior(b, nir_ushr(b, low, shift), high), low_bits(b, n));
}

static nir_def *field(nir_builder *b, nir_def *word, unsigned at, unsigned n) {
    return nir_ubitfield_extract_imm(b, word, at, n);
}

/* The texel's subset, whether its index is short of a bit, and how many before it are. 'count': 1 to 3 subsets. */
struct bc_place {
    nir_def *subset, *anchor, *before;
};
static struct bc_place bc_place(nir_builder *b, nir_def *count, nir_def *partition, unsigned partitions,
                                bool three, nir_def *texel) {
    nir_def *two = nir_uge_imm(b, count, 2), *third = three ? nir_ieq_imm(b, count, 3) : nir_imm_false(b);
    nir_def *subsets = pick(b, partition, bc_subsets2, partitions);
    nir_def *anchors = pick(b, partition, bc_anchors, partitions);
    nir_def *second = field(b, anchors, 0, 4), *last = nir_imm_int(b, 16);
    if (three) {
        subsets = nir_bcsel(b, third, pick(b, partition, bc_subsets3, partitions), subsets);
        second = nir_bcsel(b, third, field(b, anchors, 4, 4), second);
        last = nir_bcsel(b, third, field(b, anchors, 8, 4), last);
    }
    second = nir_bcsel(b, two, second, nir_imm_int(b, 16)); /* 16: no such texel */
    struct bc_place p;
    p.subset = nir_bcsel(b, two, nir_iand_imm(b, nir_ushr(b, subsets, nir_ishl_imm(b, texel, 1)), 3),
                         nir_imm_int(b, 0));
    p.anchor =
        nir_ior(b, nir_ieq_imm(b, texel, 0), nir_ior(b, nir_ieq(b, texel, second), nir_ieq(b, texel, last)));
    p.before =
        nir_iadd(b, nir_b2i32(b, nir_ult(b, nir_imm_int(b, 0), texel)),
                 nir_iadd(b, nir_b2i32(b, nir_ult(b, second, texel)), nir_b2i32(b, nir_ult(b, last, texel))));
    return p;
}

static nir_def *bc_index(nir_builder *b, nir_def *const w[4], const struct bc_place *p, nir_def *first,
                         nir_def *bits, nir_def *texel) {
    nir_def *at = nir_isub(b, nir_iadd(b, first, nir_imul(b, bits, texel)), p->before);
    return block_bits(b, w, at, nir_isub(b, bits, nir_b2i32(b, p->anchor)));
}

/* bc_weights: 64ths, the nearest to an even ramp */
static nir_def *bc_weight(nir_builder *b, nir_def *index, nir_def *bits) {
    nir_def *step = nir_bcsel(
        b, nir_ieq_imm(b, bits, 2), nir_imm_float(b, 64.0f / 3),
        nir_bcsel(b, nir_ieq_imm(b, bits, 3), nir_imm_float(b, 64.0f / 7), nir_imm_float(b, 64.0f / 15)));
    return nir_f2i32(b, nir_ffloor(b, nir_fadd_imm(b, nir_fmul(b, nir_u2f32(b, index), step), 0.5)));
}

static nir_def *bc_between(nir_builder *b, nir_def *first, nir_def *second, nir_def *weight) {
    nir_def *sum = nir_iadd(b, nir_imul(b, nir_isub_imm(b, 64, weight), first), nir_imul(b, weight, second));
    return nir_ishr_imm(b, nir_iadd_imm(b, sum, 32), 6);
}

static nir_def *bc7_texel(nir_builder *b, nir_def *const w[4], nir_def *texel) {
    nir_def *mode = nir_imm_int(b, 0), *places = nir_imm_int(b, 0),
            *none = nir_ieq_imm(b, nir_iand_imm(b, w[0], 255), 0);
    for (int i = 7; i >= 0; i--) {
        /* where things are in a block of this mode: the partition, the endpoints, their p-bits, the indices */
        const uint32_t m = bc7_modes[i], count = m & 15,
                       pbits = m >> 21 & 1   ? count
                               : m >> 20 & 1 ? 2 * count
                                             : 0;
        const uint32_t ends = i + 1 + (m >> 4 & 15) + (m >> 8 & 1) * 2 + (m >> 9 & 1);
        const uint32_t p = ends + 2 * count * (3 * (m >> 12 & 15) + (m >> 16 & 15)), first = p + pbits;
        const uint32_t at = (uint32_t)(i + 1) | ends << 4 | p << 9 | first << 16 |
                            (first + 16 * (m >> 24 & 15) - count) << 24;
        nir_def *is = nir_ine_imm(b, nir_iand_imm(b, w[0], 1 << i), 0);
        mode = nir_bcsel(b, is, nir_imm_int(b, (int)m), mode);
        places = nir_bcsel(b, is, nir_imm_int(b, (int)at), places);
    }
    nir_def *count = field(b, mode, 0, 4), *partition_bits = field(b, mode, 4, 4),
            *color = field(b, mode, 12, 4);
    nir_def *alpha = field(b, mode, 16, 4), *each = field(b, mode, 20, 1),
            *p = nir_ior(b, each, field(b, mode, 21, 1));
    nir_def *bits = field(b, mode, 24, 4), *bits2 = field(b, mode, 28, 4), *ends = nir_ishl_imm(b, count, 1);
    nir_def *at = field(b, places, 0, 4);
    const struct bc_place place = bc_place(b, count, block_bits(b, w, at, partition_bits), 64, true, texel);
    at = nir_iadd(b, at, partition_bits);
    nir_def *turns = nir_ishl_imm(b, field(b, mode, 8, 1), 1), *rotation = block_bits(b, w, at, turns);
    nir_def *swap = nir_ine_imm(b, block_bits(b, w, nir_iadd(b, at, turns), field(b, mode, 9, 1)), 0);

    nir_def *first = bc_index(b, w, &place, field(b, places, 16, 8), bits, texel);
    nir_def *more = nir_ine_imm(b, bits2, 0);
    nir_def *weight = bc_weight(b, first, bits);
    nir_def *weight2 = nir_bcsel(
        b, more, bc_weight(b, bc_index(b, w, &place, field(b, places, 24, 8), bits2, texel), bits2), weight);

    nir_def *v[4];
    for (unsigned c = 0; c < 4; c++) {
        nir_def *e[2], *n = c < 3 ? color : alpha;
        for (unsigned i = 0; i < 2; i++) {
            nir_def *end = nir_ior_imm(b, nir_ishl_imm(b, place.subset, 1), i);
            nir_def *from =
                nir_iadd(b, field(b, places, 4, 5),
                         nir_iadd(b, nir_imul(b, nir_imul_imm(b, ends, c), color), nir_imul(b, end, n)));
            nir_def *own = nir_bcsel(b, nir_ine_imm(b, each, 0), end, place.subset);
            nir_def *bit = block_bits(b, w, nir_iadd(b, field(b, places, 9, 7), own), p);
            nir_def *all = nir_ior(b, nir_ishl(b, block_bits(b, w, from, n), p), bit),
                    *have = nir_iadd(b, n, p);
            all = nir_ishl(b, all, nir_isub_imm(b, 8, have));
            e[i] = nir_ior(b, all, nir_ushr(b, all, have));
        }
        v[c] = bc_between(b, e[0], e[1],
                          c < 3 ? nir_bcsel(b, swap, weight2, weight) : nir_bcsel(b, swap, weight, weight2));
    }
    v[3] = nir_bcsel(b, nir_ieq_imm(b, alpha, 0), nir_imm_int(b, 255), v[3]);
    nir_def *a = v[3];
    for (unsigned c = 0; c < 3; c++) {
        nir_def *is = nir_ieq_imm(b, rotation, c + 1);
        a = nir_bcsel(b, is, v[c], a);
        v[c] = nir_bcsel(b, is, v[3], v[c]);
    }
    v[3] = a;
    for (unsigned c = 0; c < 4; c++)
        v[c] = nir_bcsel(b, none, nir_imm_float(b, 0.0f), nir_fmul_imm(b, nir_u2f32(b, v[c]), 1.0 / 255));
    return nir_vec(b, v, 4);
}

enum { BC6_MODES = 18 };
/* Where bit 'bit' of an endpoint's component is in a block of this mode; -1: it has none */
static int bc6_bit(unsigned mode, unsigned end, unsigned c, unsigned bit) {
    unsigned at = mode < 2 ? 2 : 5;
    const unsigned first = bc6_first[mode] & 0xffff, last = first + (bc6_first[mode] >> 16);
    for (unsigned i = first; i < last; i++) {
        const unsigned f = bc6_fields[i], n = f >> 8 & 15, low = f >> 4 & 15;
        if ((f & 3) == end && (f >> 2 & 3) == c && bit >= low && bit < low + n)
            return (int)(at + (f >> 12 ? n - 1 - (bit - low) : bit - low));
        at += n;
    }
    return -1;
}

/* An endpoint's component as it is in the block. Most of its bits lie in a row that begins at the same place in every mode; the
 * others are fetched one by one. */
static nir_def *bc6_raw(nir_builder *b, nir_def *const w[4], nir_def *mode, unsigned end, unsigned c) {
    static const uint8_t starts[4][3] = {{5, 15, 25}, {35, 45, 55}, {65, 41, 61}, {71, 51, 0}};
    const int start = starts[end][c];
    uint32_t mask[BC6_MODES] = {0}, where[4][BC6_MODES] = {{0}}, stray[16], strays = 0;
    for (unsigned k = 0; k < 16; k++) {
        bool any = false;
        for (unsigned m = 0; m < BC6_MODES; m++) {
            const int at = bc6_bit(m, end, c, k);
            if (at == start + (int)k)
                mask[m] |= 1u << k;
            else if (at >= 0)
                any = true, where[strays / 4][m] |= (uint32_t)(at | 128) << strays % 4 * 8;
        }
        if (any) stray[strays++] = k;
    }
    nir_def *v = nir_iand(b, block_bits(b, w, nir_imm_int(b, start), nir_imm_int(b, 16)),
                          pick(b, mode, mask, BC6_MODES));
    for (unsigned i = 0; i < strays; i++) {
        nir_def *at = field(b, pick(b, mode, where[i / 4], BC6_MODES), i % 4 * 8, 8);
        nir_def *bit = block_bits(b, w, nir_iand_imm(b, at, 127), nir_ushr_imm(b, at, 7));
        v = nir_ior(b, v, nir_ishl_imm(b, bit, stray[i]));
    }
    return v;
}

static nir_def *sign_extend(nir_builder *b, nir_def *v, nir_def *bits) { /* v has no other bits */
    nir_def *top = nir_ishl(b, nir_imm_int(b, 1), nir_iadd_imm(b, bits, -1));
    return nir_isub(b, nir_ixor(b, v, top), top);
}

static nir_def *bc6_unquantized(nir_builder *b, nir_def *v, nir_def *bits, bool is_signed) {
    if (is_signed) v = sign_extend(b, v, bits);
    nir_def *a = is_signed ? nir_iabs(b, v) : v, *down = nir_iadd_imm(b, bits, -1);
    nir_def *most = low_bits(b, is_signed ? down : bits);
    nir_def *r = nir_ushr(b, nir_iadd_imm(b, nir_ishl_imm(b, a, 15), 0x4000), down);
    r = nir_bcsel(b, nir_uge(b, a, most), nir_imm_int(b, is_signed ? 0x7fff : 0xffff), r);
    if (is_signed) r = nir_bcsel(b, nir_ilt_imm(b, v, 0), nir_ineg(b, r), r);
    return nir_bcsel(b, nir_ior(b, nir_ieq_imm(b, v, 0), nir_uge_imm(b, bits, is_signed ? 16 : 15)), v, r);
}

static nir_def *bc6_texel(nir_builder *b, bool is_signed, nir_def *const w[4], nir_def *texel) {
    nir_def *wide = nir_ine_imm(b, nir_iand_imm(b, w[0], 2), 0);
    nir_def *long_mode = nir_iadd_imm(
        b, nir_ior(b, nir_iand_imm(b, nir_ushr_imm(b, w[0], 1), 14), nir_iand_imm(b, w[0], 1)), 2);
    nir_def *index = nir_bcsel(b, wide, long_mode, nir_iand_imm(b, w[0], 3)),
            *mode = pick(b, index, bc6_modes, BC6_MODES);
    /* a reserved mode is 0: no bits of anything, so the texel is black */
    nir_def *deltas = nir_ine_imm(b, nir_iand_imm(b, mode, 1), 0);
    nir_def *partition_bits = field(b, mode, 4, 4), *bits = field(b, mode, 8, 5),
            *index_bits = field(b, mode, 16, 4);
    nir_def *two = nir_ine_imm(b, partition_bits, 0),
            *count = nir_bcsel(b, two, nir_imm_int(b, 2), nir_imm_int(b, 1));
    /* one region: the indices begin at bit 65; two: at 82, behind the 5 bits of the partition */
    const struct bc_place place = bc_place(b, count, field(b, w[2], 13, 5), 32, false, texel);
    nir_def *first = nir_bcsel(b, two, nir_imm_int(b, 82), nir_imm_int(b, 65));
    nir_def *weight = bc_weight(b, bc_index(b, w, &place, first, index_bits, texel), index_bits);
    nir_def *second = nir_ine_imm(b, place.subset, 0), *v[4];
    for (unsigned c = 0; c < 3; c++) {
        nir_def *raw[4], *e[2], *delta_bits = field(b, mode, 20 + 4 * c, 4);
        for (unsigned i = 0; i < 4; i++)
            raw[i] = bc6_raw(b, w, index, i, c);
        for (unsigned i = 0; i < 2; i++) {
            nir_def *own = nir_bcsel(b, second, raw[2 + i], raw[i]);
            nir_def *sum =
                nir_iand(b, nir_iadd(b, raw[0], sign_extend(b, own, delta_bits)), low_bits(b, bits));
            e[i] = nir_bcsel(b, i ? deltas : nir_iand(b, deltas, second), sum, own);
            e[i] = bc6_unquantized(b, e[i], bits, is_signed);
        }
        v[c] = bc_between(b, e[0], e[1], weight);
        if (is_signed) {
            nir_def *half = nir_ushr_imm(b, nir_imul_imm(b, nir_iabs(b, v[c]), 31), 5);
            v[c] = nir_bcsel(b, nir_ilt_imm(b, v[c], -1), nir_ior_imm(b, half, 0x8000),
                             half); /* never minus zero */
        } else {
            v[c] = nir_ushr_imm(b, nir_imul_imm(b, v[c], 31), 6);
        }
        v[c] = nir_channel(b, nir_unpack_half_2x16(b, v[c]), 0);
    }
    v[3] = nir_imm_float(b, 1.0f);
    return nir_vec(b, v, 4);
}

nir_def *mf_bc_texel(nir_builder *b, unsigned kind, bool is_signed, nir_def *block, nir_def *x, nir_def *y) {
    nir_def *w[4] = {NULL}, *zero = nir_imm_float(b, 0.0f), *one = nir_imm_float(b, 1.0f);
    for (unsigned i = 0; i < block->num_components; i++)
        w[i] = nir_channel(b, block, i);
    nir_def *texel = nir_ior(b, nir_ishl_imm(b, y, 2), x);
    if (kind == 6) return bc6_texel(b, is_signed, w, texel);
    if (kind == 7) return bc7_texel(b, w, texel);
    if (kind == 1) return color_block(b, true, w[0], w[1], texel);
    nir_def *first = kind == 2 ? NULL : channel_block(b, is_signed, w[0], w[1], texel);
    if (kind == 4) return nir_vec4(b, first, zero, zero, one);
    if (kind == 5) return nir_vec4(b, first, channel_block(b, is_signed, w[2], w[3], texel), zero, one);
    if (kind == 2) {
        nir_def *word = nir_bcsel(b, nir_uge_imm(b, texel, 8), w[1], w[0]);
        nir_def *at = nir_ishl_imm(b, nir_iand_imm(b, texel, 7), 2);
        first = nir_fmul_imm(b, nir_u2f32(b, nir_iand_imm(b, nir_ushr(b, word, at), 15)), 1.0 / 15);
    }
    return nir_vector_insert_imm(b, color_block(b, false, w[2], w[3], texel), first, 3);
}

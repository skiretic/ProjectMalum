/* SPDX-License-Identifier: MIT
 *
 * The chip's fuse values, for loader.c. The first bootloader puts them in its device tree, /chosen/atag,devinfo: a count of
 * words, then the words, little endian. A tree from Linux's kexec does not have them; then thermal_handover.py's record
 * does the job. The kext needs them to set up the temperature sensors (mt6893_safety_proto.hpp, read_fuses()), checks them,
 * and erases them. They belong to one device: nothing here prints them. The host test is tests/mt6893_fuses_test.c. */
#define FUSES_MAX 0x400u

static uint32_t tree_word(const uint8_t *p) {
    return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3];
}

/* Does the text at p, which must end before `end`, say exactly this? */
static int tree_name(const uint8_t *p, const uint8_t *end, const char *want) {
    for (; p < end; ++p, ++want) {
        if (*p != (uint8_t)*want) return 0;
        if (!*p) return 1;
    }
    return 0;
}

/* The fuse values' place and length, or 0. */
static const uint8_t *find_fuses(uint64_t fdt, uint32_t *length) {
    const uint8_t *const tree = (const uint8_t *)fdt;
    if (!fdt || fdt & 7 || tree_word(tree) != 0xd00dfeed) return 0;
    const uint32_t size = tree_word(tree + 4), nodes = tree_word(tree + 8), names = tree_word(tree + 12);
    if (size < 40 || size > 0x200000 || nodes >= size || names >= size || nodes & 3) return 0;
    const uint8_t *const end = tree + size;
    uint32_t depth = 0, chosen = 0;
    for (const uint8_t *p = tree + nodes; end - p >= 4;) {
        const uint32_t token = tree_word(p);
        p += 4;
        if (token == 1) { /* a node, with its name */
            ++depth;
            if (depth == 2) chosen = (uint32_t)tree_name(p, end, "chosen");
            while (p < end && *p)
                ++p;
            p += 4 - ((p - tree) & 3); /* the zero and the padding */
        } else if (token == 2) {
            if (depth == 0) return 0;
            if (depth-- == 2) chosen = 0;
        } else if (token == 3) { /* a property: length, name, value */
            if (end - p < 8) return 0;
            const uint32_t n = tree_word(p), name = tree_word(p + 4);
            p += 8;
            if (n > (uint32_t)(end - p) || name >= size - names) return 0;
            if (depth == 2 && chosen && tree_name(tree + names + name, end, "atag,devinfo")) {
                *length = n;
                return p;
            }
            p += n;
            p += -(uint32_t)(p - tree) & 3;
        } else if (token != 4) {
            return 0;
        }
        if (p > end) return 0;
    }
    return 0;
}

__attribute__((unused)) /* without the fan */ static void pass_fuses(uint64_t fdt, uint64_t to) {
    uint32_t n = 0, crc = ~0u;
    const uint8_t *const from = find_fuses(fdt, &n);
    if (!from) {
        puts_("[loader] no fuse values in the device tree\n");
        return;
    }
    if (n > FUSES_MAX) {
        puts_("[loader] fuse values: too many\n");
        return;
    }
    for (uint32_t i = 0; i < n; ++i) {
        *(volatile uint8_t *)(to + 16 + i) = from[i];
        crc ^= from[i];
        for (uint32_t bit = 0; bit < 8; ++bit)
            crc = (crc >> 1) ^ ((crc & 1u) ? 0xEDB88320u : 0u);
    }
    *(volatile uint32_t *)(to + 8) = n;
    *(volatile uint32_t *)(to + 12) = ~crc;
    *(volatile uint64_t *)to = 0x5355463339383654ULL; /* "T6893FUS" */
    puts_("[loader] fuse values: ");
    hex(n);
    puts_(" bytes\n");
}

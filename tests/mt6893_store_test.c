// SPDX-License-Identifier: MIT
/* Host test of boards/experimental/retroid-pocket-4-pro/boot/start/store.h, driven by test_mt6893_store.py:
 *   DISK PARTITION                    find the partition, print state and images, and check the images
 *   choose STANDARD ONCE TRIES LAST   print the choice, then once and tries of the next state and whether it is written */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "store.h"

static int read_disk(void *f, uint64_t sector, uint32_t count, void *to) {
    return fseeko(f, (off_t)(sector * 512), SEEK_SET) || fread(to, 512, count, f) != count;
}

int main(int argc, char **argv) {
    if (argc == 6 && !strcmp(argv[1], "choose")) {
        struct store_state s = {.standard = (uint8_t)atoi(argv[2]), .once = (uint8_t)atoi(argv[3]), .tries = (uint8_t)atoi(argv[4])};
        const char *why;
        const int last = atoi(argv[5]), choice = choose(&s, last, &why), write = next_state(&s, last, choice);
        printf("%d %d %d %d\n", choice, s.once, s.tries, write);
        return 0;
    }
    FILE *f = argc == 3 ? fopen(argv[1], "rb") : 0;
    if (!f) return 2;
    fseeko(f, 0, SEEK_END);
    const struct disk d = {read_disk, f, (uint64_t)ftello(f) / 512};
    uint8_t sector[512];
    uint64_t first, sectors;
    const char *why = find_partition(&d, argv[2], sector, &first, &sectors);
    if (why) { puts(why); return 1; }
    printf("partition %llu %llu\n", (unsigned long long)first, (unsigned long long)sectors);
    struct store_state states[2];
    if (read_disk(f, first, 1, &states[0]) || read_disk(f, first + 8, 1, &states[1])) return 2;
    const int copy = newest_state(states);
    if (copy < 0) puts("state none");
    else printf("state %d %d %d %d %d\n", states[copy].standard, states[copy].once, states[copy].tries, states[copy].wait_s, states[copy].light);
    struct store_header h[2];
    uint32_t slot[2];
    const uint32_t n = read_headers(&d, first, sectors, h, slot);
    for (uint32_t i = 0; i < n; ++i) {
        const struct store_header *const k = &h[slot[i]];
        const uint64_t room = (k->bytes + 511) / 512;
        uint8_t *const data = malloc(room * 512), sum[32];
        if (!data || read_disk(f, first + slot_at(sectors, slot[i]), (uint32_t)room, data)) return 2;
        struct sha256 s;
        sha256_start(&s);
        sha256_add(&s, data, 77);                       /* also across the edges of its blocks */
        sha256_add(&s, data + 77, k->bytes - 77);
        sha256_end(&s, sum);
        printf("image %u %s|%s %s\n", slot[i], k->name, k->args, store_same(sum, k->sha256, 32) && is_image(data) ? "ok" : "damaged");
        free(data);
    }
    return 0;
}

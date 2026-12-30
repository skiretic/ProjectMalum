/* SPDX-License-Identifier: MIT
 *
 * start_macos ROOT DISK PARTITION MODULE: from Linux's early start-up, before it mounts its own system: offer macOS, load its
 * image from the partition with that number (store.h), check it, and start it with kexec. In every other case the program just
 * ends, and the start of Linux goes on. It ends by itself after LIMIT_S seconds if something hangs.
 *
 *   ROOT       in front of /sys, /proc and /dev: "" on the device, a folder in tests
 *   MODULE     rp4keepdisp.ko, which keeps the display running over kexec; "-": none
 *   -n FILE    in front of these: a dry run. Writes the loader's command line to FILE and starts nothing.
 *
 * The command line holds a calibration value of this one device: it is never printed.
 * Static and without a library, so that it needs nothing from the system that it runs in. */
#include <stdint.h>
#include "store.h"

#define LIMIT_S 45
#define HOTTEST_C 60 /* above this macOS is not started */
#define LOG_PA 0x2000e0000
#define KEY_VOLUMEDOWN 114

/* ---- the system */
enum {
    NR_ioctl = 29,
    NR_openat = 56,
    NR_close = 57,
    NR_getdents64 = 61,
    NR_lseek = 62,
    NR_read = 63,
    NR_write = 64,
    NR_pread = 67,
    NR_pwrite = 68,
    NR_sync = 81,
    NR_fsync = 82,
    NR_exit_group = 94,
    NR_nanosleep = 101,
    NR_setitimer = 103,
    NR_clock_gettime = 113,
    NR_reboot = 142,
    NR_munmap = 215,
    NR_mmap = 222,
    NR_ftruncate = 46,
    NR_finit_module = 273,
    NR_memfd_create = 279,
    NR_kexec_file_load = 294
};
#define O_WRONLY 1
#define O_RDWR 2
#define O_CREAT 0100
#define O_TRUNC 01000
#define O_SYNC 04010000

static long call(long nr, long a, long b, long c, long d, long e, long f) {
    register long x8 __asm__("x8") = nr, x0 __asm__("x0") = a, x1 __asm__("x1") = b, x2 __asm__("x2") = c;
    register long x3 __asm__("x3") = d, x4 __asm__("x4") = e, x5 __asm__("x5") = f;
    __asm__ volatile("svc #0"
                     : "+r"(x0)
                     : "r"(x8), "r"(x1), "r"(x2), "r"(x3), "r"(x4), "r"(x5)
                     : "memory", "cc");
    return x0;
}
#define SYS(nr, a, b, c) call(NR_##nr, (long)(a), (long)(b), (long)(c), 0, 0, 0)

/* The compiler may ask for these. */
void *memset(void *to, int v, unsigned long n) {
    for (volatile uint8_t *p = to; n--;)
        *p++ = (uint8_t)v;
    return to;
}
void *memcpy(void *to, const void *from, unsigned long n) {
    volatile uint8_t *p = to;
    for (const uint8_t *q = from; n--;)
        *p++ = *q++;
    return to;
}

static long open_file(const char *path, long flags) {
    return call(NR_openat, -100, (long)path, flags, 0600, 0, 0);
}
static uint64_t now_ms(void) {
    int64_t t[2] = {0, 0};
    SYS(clock_gettime, 1, t, 0);
    return (uint64_t)t[0] * 1000 + (uint64_t)t[1] / 1000000;
}

/* ---- text */
struct text {
    char *at;
    uint32_t size, used;
}; /* always ends with a zero; what does not fit is counted only */
static void add(struct text *t, const char *s) {
    for (; *s; ++s, ++t->used)
        if (t->used + 1 < t->size) {
            t->at[t->used] = *s;
            t->at[t->used + 1] = 0;
        }
}
static void add_number(struct text *t, uint64_t v) {
    char digits[21];
    uint32_t i = sizeof digits - 1;
    digits[i] = 0;
    do
        digits[--i] = (char)('0' + v % 10);
    while (v /= 10);
    add(t, digits + i);
}
static uint32_t length(const char *s) {
    uint32_t n = 0;
    while (s[n])
        ++n;
    return n;
}

/* One line to the kernel's log, which the early start-up shows on the screen. */
static void say(const char *a, const char *b, const char *c) {
    char line[320] = "<5>macos: ";
    struct text t = {line, sizeof line - 1, 10};
    add(&t, a);
    add(&t, b);
    add(&t, c);
    line[t.used < sizeof line - 2 ? t.used : sizeof line - 2] = '\n';
    const uint32_t n = t.used < sizeof line - 2 ? t.used + 1 : sizeof line - 1;
    const long f = open_file("/dev/kmsg", O_WRONLY);
    if (f < 0 || SYS(write, f, line, n) < 0) SYS(write, 2, line + 3, n - 3);
    if (f >= 0) SYS(close, f, 0, 0);
}

static const char *root = "";
static long read_file(const char *a, const char *b, void *to, uint32_t size) { /* bytes, or below 0 */
    char path[300] = "";
    struct text t = {path, sizeof path, 0};
    add(&t, root);
    add(&t, a);
    add(&t, b);
    if (t.used >= sizeof path) return -1;
    const long f = open_file(path, 0);
    if (f < 0) return f;
    long n = 0, got;
    while (n < size && (got = SYS(read, f, (uint8_t *)to + n, size - n)) > 0)
        n += got;
    SYS(close, f, 0, 0);
    return n;
}
/* A whole number in thousandths of a degree, or UNKNOWN_MC. */
#define UNKNOWN_MC (-1000000)
static int32_t number(const char *s) {
    const int minus = *s == '-';
    int32_t v = 0;
    s += minus;
    if (*s < '0' || *s > '9') return UNKNOWN_MC;
    for (; *s >= '0' && *s <= '9'; ++s)
        if ((v = v * 10 + (*s - '0')) > 900000) return UNKNOWN_MC;
    return minus ? -v : v;
}

/* ---- what the temperature sensors need: as thermal_handover.py, which has the reasons */
#define ZONES 17
static const char *const zone_names[ZONES + 1] = {
    "cpu-big0-thermal",    "cpu-big1-thermal",    "cpu-big2-thermal",    "cpu-big3-thermal",
    "cpu-little0-thermal", "cpu-little1-thermal", "cpu-little2-thermal", "cpu-little3-thermal",
    "vpu0-thermal",        "vpu1-thermal",        "gpu0-thermal",        "gpu1-thermal",
    "infra-thermal",       "cam-thermal",         "md0-thermal",         "md1-thermal",
    "md2-thermal",         "board-thermal"};

static int32_t read_zones(int32_t zone[ZONES + 1]) { /* returns the hottest */
    int32_t hottest = UNKNOWN_MC;
    for (uint32_t i = 0; i <= ZONES; ++i)
        zone[i] = UNKNOWN_MC;
    for (uint32_t z = 0; z < 64; ++z) {
        char folder[64] = "", name[64], value[16];
        struct text t = {folder, sizeof folder, 0};
        add(&t, "/sys/class/thermal/thermal_zone");
        add_number(&t, z);
        long n = read_file(folder, "/type", name, sizeof name - 1);
        if (n <= 0) continue;
        if (name[n - 1] == '\n') --n;
        name[n] = 0;
        n = read_file(folder, "/temp", value, sizeof value - 1);
        if (n <= 0) continue;
        value[n] = 0;
        const int32_t mc = number(value);
        for (uint32_t i = 0; i <= ZONES; ++i)
            if (length(zone_names[i]) == length(name) && store_same(zone_names[i], name, length(name))) {
                zone[i] = mc;
                if (mc > hottest) hottest = mc;
            }
    }
    return hottest;
}
static void put16(uint8_t *p, int32_t v) {
    p[0] = (uint8_t)v;
    p[1] = (uint8_t)(v >> 8);
}
static void put32(uint8_t *p, uint32_t v) {
    put16(p, (int32_t)(v & 0xffff));
    put16(p + 2, (int32_t)(v >> 16));
}
static int32_t tenths(int32_t mc) {
    return mc < -20000 || mc > 150000 ? 0x7fff : (mc + (mc < 0 ? -50 : 50)) / 100;
}
static const char *add_thermal(struct text *t, const int32_t zone[ZONES + 1], uint32_t time) {
    static uint8_t fuses[4096];
    const long n = read_file("/proc/device-tree/chosen/atag,devinfo", "", fuses, sizeof fuses);
    if (n < 4 * 209 || le32(fuses) < 208) return "no fuse values, the fan will run at full speed";
    const uint32_t golden = fuses[4 * 117 + 3];
    if (!golden || golden > 61) return "no usable factory value, the fan will run at full speed";
    uint8_t r[56] = {0};
    put32(r, 0x4854364d);
    put16(r + 4, 1);
    put16(r + 6, sizeof r);
    r[8] = (uint8_t)golden;
    r[9] = ZONES;
    put16(r + 10, tenths(zone[ZONES]));
    for (uint32_t i = 0; i < ZONES; ++i)
        put16(r + 12 + 2 * i, tenths(zone[i]));
    put32(r + 48, time);
    put32(r + 52, store_crc(r, 52));
    add(t, " macos.thermal=");
    for (uint32_t i = 0; i < sizeof r; ++i) {
        const char hex[3] = {"0123456789abcdef"[r[i] >> 4], "0123456789abcdef"[r[i] & 15], 0};
        add(t, hex);
    }
    return 0;
}

/* ---- the disk */
static int read_disk(void *context, uint64_t sector, uint32_t count, void *to) {
    const long f = *(const long *)context;
    for (uint64_t done = 0, size = (uint64_t)count * STORE_SECTOR; done < size;) {
        const long n = call(NR_pread, f, (long)((uint8_t *)to + done), (long)(size - done),
                            (long)(sector * STORE_SECTOR + done), 0, 0);
        if (n <= 0) return 1;
        done += (uint64_t)n;
    }
    return 0;
}

static struct store_state states[2], state;
static int state_copy; /* the valid one, or -1 */
static const char *write_state(const char *path, uint64_t first) {
    const int to = state_copy == 0;
    const uint64_t at = (first + STORE_STATE_AT(to)) * STORE_SECTOR;
    long f = open_file(path, O_RDWR | O_SYNC);
    if (f < 0) return "the disk cannot be written";
    seal_state(&state);
    const int bad = call(NR_pwrite, f, (long)&state, sizeof state, (long)at, 0, 0) != sizeof state ||
                    SYS(fsync, f, 0, 0) ||
                    call(NR_pread, f, (long)&states[to], sizeof state, (long)at, 0, 0) != sizeof state ||
                    !store_same(&states[to], &state, sizeof state);
    SYS(close, f, 0, 0);
    return bad ? "the state was not written" : 0;
}

static int last_end(void) {
    static uint64_t words[RL_TEXT / 8];
    if (*root) {
        if (read_file("/ramlog", "", words, sizeof words) != sizeof words) return LAST_UNKNOWN;
    } else {
        const long f = open_file("/dev/mem", O_SYNC);
        if (f < 0) return LAST_UNKNOWN;
        const long p = call(NR_mmap, 0, 4096, 1, 1, f, LOG_PA);
        SYS(close, f, 0, 0);
        if (p < 0 && p > -4096) return LAST_UNKNOWN;
        for (uint32_t i = 0; i < RL_TEXT / 8; ++i)
            words[i] = ((const volatile uint64_t *)p)[i];
    }
    return how_it_ended(words[RL_MAGIC / 8], words[RL_END / 8]);
}

/* ---- the key: held now, or pressed while we wait */
static int key_down(void) {
    for (uint32_t i = 0; i < 16; ++i) {
        char path[300] = "";
        uint8_t keys[96] = {0};
        struct text t = {path, sizeof path, 0};
        add(&t, root);
        add(&t, "/dev/input/event");
        add_number(&t, i);
        const long f = open_file(path, 0);
        if (f < 0) continue;
        const long n =
            SYS(ioctl, f, 0x80000000u | (uint32_t)sizeof keys << 16 | 'E' << 8 | 0x18, keys); /* EVIOCGKEY */
        SYS(close, f, 0, 0);
        if (n > KEY_VOLUMEDOWN / 8 && keys[KEY_VOLUMEDOWN / 8] >> KEY_VOLUMEDOWN % 8 & 1) return 1;
    }
    return *root && read_file("/key", "", (uint8_t[1]){0}, 1) >= 0;
}
static int wait_for_key(uint32_t seconds) {
    const uint64_t end = now_ms() + seconds * 1000;
    const int64_t nap[2] = {0, 20000000};
    for (;;) {
        if (key_down()) return 1;
        if (now_ms() >= end) return 0;
        SYS(nanosleep, nap, 0, 0);
    }
}

/* ---- the image: into a file in memory, which kexec takes */
static const char *load(const struct disk *d, uint64_t at, const struct store_header *h, long *file) {
    const long f = SYS(memfd_create, "macos", 1, 0);
    const uint64_t room = (h->bytes + 4095) & ~4095ULL;
    if (f < 0 || SYS(ftruncate, f, room, 0)) return "no memory for the image";
    const long map = call(NR_mmap, 0, (long)room, 3, 1, f, 0);
    if (map < 0 && map > -4096) return "no memory for the image";
    uint8_t *const to = (uint8_t *)map;
    struct sha256 s;
    uint8_t sum[32];
    sha256_start(&s);
    for (uint64_t done = 0; done < h->bytes;) {
        const uint64_t left = h->bytes - done, n = left < 1 << 20 ? left : 1 << 20;
        if (d->read(d->context, at + done / STORE_SECTOR, (uint32_t)((n + STORE_SECTOR - 1) / STORE_SECTOR),
                    to + done))
            return "the image cannot be read";
        sha256_add(&s, to + done, n);
        done += n;
    }
    sha256_end(&s, sum);
    if (!store_same(sum, h->sha256, 32)) return "the image is damaged";
    if (!is_image(to)) return "this is not a kernel image";
    if (SYS(ftruncate, f, h->bytes, 0)) return "no memory for the image";
    /* The kernel takes only a file that nobody can write: open it again, then drop what can. */
    char again[32] = "";
    struct text path = {again, sizeof again, 0};
    add(&path, "/proc/self/fd/");
    add_number(&path, (uint64_t)f);
    *file = open_file(again, 0);
    SYS(munmap, to, room, 0);
    SYS(close, f, 0, 0);
    return *file < 0 ? "the image cannot be opened again" : 0;
}

static int run(int argc, char **argv) {
    const char *plan = 0, *why = 0;
    if (argc > 2 && argv[1][0] == '-' && argv[1][1] == 'n') {
        plan = argv[2];
        argc -= 2;
        argv += 2;
    }
    if (argc != 5) {
        say("start_macos needs ROOT DISK PARTITION MODULE", "", "");
        return 2;
    }
    root = argv[1];
    const int64_t limit[4] = {0, 0, LIMIT_S, 0};
    SYS(setitimer, 0, limit, 0); /* SIGALRM ends the program */

    static uint8_t sector[STORE_SECTOR] __attribute__((aligned(8)));
    static struct store_header header[2];
    uint32_t slot[2];
    uint64_t first = 0, sectors = 0;
    long file = open_file(argv[2], 0);
    if (file < 0) {
        say("no card", "", "");
        return 0;
    }
    const struct disk d = {read_disk, &file, (uint64_t)SYS(lseek, file, 0, 2) / STORE_SECTOR};
    if ((why = find_partition(&d, argv[3], sector, &first, &sectors))) {
        say(why, "", "");
        return 0;
    }
    const uint32_t images = read_headers(&d, first, sectors, header, slot);
    if (!images) {
        say("no image", "", "");
        return 0;
    }

    if (d.read(d.context, first + STORE_STATE_AT(0), 1, &states[0]) ||
        d.read(d.context, first + STORE_STATE_AT(1), 1, &states[1])) {
        say("the state cannot be read", "", "");
        return 0;
    }
    state_copy = newest_state(states);
    if (state_copy >= 0)
        state = states[state_copy];
    else
        first_state(&state);

    const int last = last_end();
    int choice = choose(&state, last, &why);
    say(choice == STORE_MACOS ? "macOS starts now (" : "Linux starts now (", why,
        choice == STORE_MACOS ? "). Hold Vol-Down for Linux" : "). Hold Vol-Down for macOS");
    if (wait_for_key(state.wait_s)) {
        choice = choice == STORE_MACOS ? STORE_LINUX : STORE_MACOS;
        say("Vol-Down: ", choice == STORE_MACOS ? "macOS" : "Linux", "");
    }
    const int changed = next_state(&state, last, choice);
    if (choice != STORE_MACOS) {
        if (changed && !plan && (why = write_state(argv[2], first))) say(why, "", "");
        return 0;
    }

    int32_t zone[ZONES + 1];
    const int32_t hottest = read_zones(zone);
    if (hottest > HOTTEST_C * 1000)
        why = "it is too hot for macOS";
    else {
        why = "no image";
        for (uint32_t i = 0; i < images; ++i) {
            const struct store_header *const h = &header[slot[i]];
            say("checking ", h->name, "");
            if (!(why = load(&d, first + slot_at(sectors, slot[i]), h, &file))) {
                static char line[1024];
                struct text t = {line, sizeof line, 0};
                int64_t time[2] = {0, 0};
                SYS(clock_gettime, 0, time, 0);
                add(&t, "macos.time=");
                add_number(&t, (uint64_t)time[0]);
                if (*h->args) {
                    add(&t, " ");
                    add(&t, h->args);
                }
                const char *const cold = add_thermal(&t, zone, (uint32_t)time[0]);
                if (cold) say(cold, "", "");
                if (t.used >= sizeof line) {
                    why = "the command line is too long";
                    break;
                }
                if (plan) {
                    const long f = open_file(plan, O_WRONLY | O_CREAT | O_TRUNC);
                    SYS(write, f, line, t.used);
                    say("dry run: would start ", h->name, "");
                    return 0;
                }
                const int module = argv[4][0] != '-';
                long rc = module ? open_file(argv[4], 0) : 0;
                if (rc < 0 || (module && SYS(finit_module, rc, "names=mediatek-drm,pwm-backlight", 0))) {
                    why = "the display module is refused";
                    break;
                }
                if ((rc = call(NR_kexec_file_load, file, -1, t.used + 1, (long)line, 4, 0))) {
                    char error[24] = "";
                    struct text e = {error, sizeof error, 0};
                    add_number(&e, (uint64_t)-rc);
                    say("kexec refuses the image, error ", error, "");
                    why = "nothing was started";
                    break;
                }
                if ((why = write_state(argv[2], first))) {
                    call(NR_kexec_file_load, -1, -1, 0, 0, 1, 0);
                    break;
                }
                char value[4] = "";
                struct text v = {value, sizeof value, 0};
                add_number(&v, state.light);
                rc = open_file("/sys/class/backlight/backlight/brightness", O_WRONLY);
                if (rc >= 0) SYS(write, rc, value, v.used);
                say("starting ", h->name, "");
                rc = open_file("/dev/watchdog0",
                               O_WRONLY); /* a reset if the start hangs; the loader sets it anew */
                int seconds = 31;
                if (rc >= 0) {
                    SYS(ioctl, rc, 0xc0045706u, &seconds);
                    SYS(write, rc, "1", 1);
                }
                SYS(sync, 0, 0, 0);
                call(NR_reboot, (long)0xfee1deadu, 672274793, 0x45584543, 0, 0, 0);
                if (rc >= 0) SYS(write, rc, "V", 1);
                call(NR_kexec_file_load, -1, -1, 0, 0, 1,
                     0); /* forget it, or a later restart of Linux might start it */
                why = "kexec did not start it";
                break;
            }
            say(h->name, ": ", why);
        }
    }
    say(why, ". ", "Linux starts");
    return 1;
}

__attribute__((used)) static void begin(long *stack) {
    SYS(exit_group, run((int)stack[0], (char **)(stack + 1)), 0, 0);
    __builtin_trap();
}
__asm__(".globl _start\n_start: mov x29, #0\n mov x30, #0\n mov x0, sp\n and sp, x0, #-16\n b begin\n");

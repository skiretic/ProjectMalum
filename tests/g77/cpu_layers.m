// SPDX-License-Identifier: MIT
/* The scenes of layers.m as MalumCpuMetal.bundle draws them, against this Mac's GPU: cpu_layers PLUGIN.bundle [SCENE...].
 * SAVE=FOLDER: both pictures of each scene as PNG. TIME=20: no comparison, but how long a picture of each
 * scene takes, the best of 20, and how many instructions, which other programs on the machine hardly change.
 * clang -dynamiclib -framework IOKit -install_name @rpath/libcpushim.dylib -o libcpushim.dylib tests/g77/cpu_shim.c
 * clang -w -fno-objc-arc -o cpu_layers tests/g77/cpu_layers.m libcpushim.dylib -Wl,-rpath,. -framework AppKit \
 *     -framework IOSurface -framework Metal -framework QuartzCore */
#define ALONE
#define main layers_main
#include "layers.m"
#undef main
#include <libproc.h>
unsigned cpu_service(void);
static double instructions(void) {
    struct rusage_info_v4 r = {0};
    return proc_pid_rusage(getpid(), RUSAGE_INFO_V4, (rusage_info_t *)&r) ? 0 : r.ri_instructions / 1e6;
}
/* The scenes, and how many values may be off by more than 4 of 255, of 1,572,864, and unlike this Mac's in every mirror */
static const struct { int scene, few; } all_scenes[] = {{0, 0}, {1, 0}, {2, 0}, {3, 0}, {4, 0}, {5, 0}, {6, 0}, {7, 0}, {8, 0}, {10, 0}, {11, 0}, {14, 0}, {20, 0}, {21, 0}, {22, 60}, {23, 10}};
enum { ALL = sizeof(all_scenes) / sizeof(all_scenes[0]) };
/* A known difference (#222): the straight edges of a border are not yet as wide as Metal's fwidth makes them. Its size today is the
 * limit, so anything worse still fails. This goes when the edges are right. */
static const struct { const char *scene; int few, most; } known = {"border", 36, 9};
int main(int argc, char **argv) {
    setvbuf(stdout, NULL, _IOLBF, 0), setprogname("WindowServer"); /* the CPU draws for no other program */
    @autoreleasepool {
        static uint8_t x[W * H * 4], y[W * H * 4];
        NSBundle *b = argc > 1 ? [NSBundle bundleWithPath:@(argv[1])] : nil;
        id<MTLDevice> mac = MTLCreateSystemDefaultDevice(), ours = [b load] ? [[b.principalClass alloc] initWithAcceleratorPort:cpu_service()] : nil;
        if (!ours || !mac) return puts("no plug-in"), 2;
        same_answers(mac, ours);
        int bad = 0;
        for (int k = 0; k < (argc > 2 ? argc - 2 : ALL); k++) @autoreleasepool {
            const int n = argc > 2 ? atoi(argv[k + 2]) : all_scenes[k].scene;
            int few = 0;
            for (int i = 0; i < ALL; i++) if (all_scenes[i].scene == n) few = all_scenes[i].few;
            if (getenv("TIME")) {
                double least = 1e9, work = 1e9;
                for (int i = 0; i < atoi(getenv("TIME")); i++) @autoreleasepool {
                    const double t = CACurrentMediaTime(), before = instructions();
                    draw(ours, n, .5, y), least = MIN(least, CACurrentMediaTime() - t), work = MIN(work, instructions() - before);
                }
                printf("%s: %.2f ms, %.1f million instructions\n", names[n], least * 1e3, work);
                continue;
            }
            for (int half = 0; half < 2; half++) {
                draw(mac, n, half * .5, x), draw(ours, n, half * .5, y);
                int off = 0, most = 0, low = 255, high = 0;
                for (int i = 0; i < W * H * 4; i++) {
                    if (i % 4 == 3) continue;
                    const int e = abs(x[i] - y[i]);
                    off += e > 4, most = MAX(most, e), low = MIN(low, x[i]), high = MAX(high, x[i]);
                }
                const int wrong = off ? in_no_mirror(mac, n, half * .5, x, y) : 0;
                const BOOL picture = high - low > 20; /* there is one at all */
                const BOOL as_known = wrong > few && !strcmp(names[n], known.scene) && wrong <= known.few && most <= known.most;
                const BOOL ok = picture && (wrong <= few || as_known);
                bad += !ok, printf("%s %s at %g: %d values off by more than 4, at most %d; %d of them unlike every mirror (allowed %d)\n", !ok ? "FAIL" : as_known ? "known difference (#222)," : "ok  ", names[n], half * .5, off, most, wrong, few);
                if (getenv("SAVE")) save(getenv("SAVE"), [NSString stringWithFormat:@"%d-%d-mac", n, half], x), save(getenv("SAVE"), [NSString stringWithFormat:@"%d-%d-ours", n, half], y);
            }
        }
        if (!getenv("TIME")) printf("cpu_layers: %s\n", bad ? "FAILED" : "PASSED");
        return bad != 0;
    }
}

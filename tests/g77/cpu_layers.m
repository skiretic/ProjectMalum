// SPDX-License-Identifier: MIT
/* The scenes of layers.m as MalumCpuMetal.bundle draws them, against this Mac's GPU: cpu_layers PLUGIN.bundle [SCENE...].
 * SAVE=FOLDER: both pictures of each scene as PNG. TIME=20: no comparison, but how long a picture of each
 * scene takes, the best of 20, and how many instructions, which other programs on the machine hardly change.
 * With -DGPU and libhostgpu.dylib of build.sh host instead of libcpushim.dylib it takes MalumG77Metal.bundle on the simulated
 * GPU. HOST_GONE=0: that is given up at the first job, and the CPU has to draw the same. BACK=1: no job works for a while,
 * twice, and the GPU comes back after each pause (2 minutes).
 * clang -dynamiclib -framework IOKit -install_name @rpath/libcpushim.dylib -o libcpushim.dylib tests/g77/cpu_shim.c
 * clang -w -fno-objc-arc -o cpu_layers tests/g77/cpu_layers.m libcpushim.dylib -Wl,-rpath,. -framework AppKit \
 *     -framework IOSurface -framework Metal -framework QuartzCore */
#ifdef GPU
#define cpu_service host_service
#else
#define ALONE
#endif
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
static const struct { int scene, few; } all_scenes[] = {{0, 0}, {1, 0}, {2, 0}, {3, 0}, {4, 0}, {5, 0}, {6, 0}, {7, 0}, {8, 0}, {10, 0}, {11, 0}, {12, 30}, {13, 30}, {14, 0}, {15, 0}, {16, 0}, {18, 20}, {19, 20}, {20, 0}, {21, 0}, {22, 60}, {23, 10}};
/* As on the display: half floats, and not the renderer's first picture. That one comes from the shader that does everything;
 * the specialized ones, which follow a little later, take other ways through the plug-in. */
static void draw_later(id<MTLDevice> d, int n, uint8_t *to) {
    id<MTLCommandQueue> q = [d newCommandQueue];
    MTLTextureDescriptor *t = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA16Float width:W height:H mipmapped:NO];
    t.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, t.storageMode = MTLStorageModeShared;
    id<MTLTexture> x = [d newTextureWithDescriptor:t];
    CARenderer *r = [CARenderer rendererWithMTLTexture:x options:@{kCARendererMetalCommandQueue : q}];
    [CATransaction begin], [CATransaction setDisableActions:YES];
    r.layer = scene(n, .5), r.bounds = CGRectMake(0, 0, W, H);
    CGColorRef behind = CGColorRetain(r.layer.backgroundColor);
    [CATransaction commit], [CATransaction flush];
    for (int i = 0; i < 4; i++) @autoreleasepool {
        [r beginFrameAtTime:CACurrentMediaTime() timeStamp:NULL], [r addUpdateRect:r.bounds], [r render], [r endFrame];
        id<MTLCommandBuffer> c = [q commandBuffer];
        [c commit], [c waitUntilCompleted];
        if (i < 3) usleep(100000);
        /* What is behind glass changes and comes back: otherwise the glass keeps the copy of it from the first picture. */
        [CATransaction begin], [CATransaction setDisableActions:YES];
        r.layer.backgroundColor = i < 2 ? CGColorCreateSRGB(.2, .35, .6, 1) : behind;
        [CATransaction commit], [CATransaction flush];
    }
    static __fp16 h[W * H * 4];
    [x getBytes:h bytesPerRow:W * 8 fromRegion:MTLRegionMake2D(0, 0, W, H) mipmapLevel:0];
    for (int i = 0; i < W * H * 4; i++) to[(i & ~3) + (i % 4 < 3 ? 2 - i % 4 : 3)] = MAX(0, MIN(1, h[i])) * 255 + .5;
}
/* The whole picture again and again with one renderer, half floats like the display's */
static void time_scene(id<MTLDevice> d, int n, int rounds) {
    id<MTLCommandQueue> q = [d newCommandQueue];
    MTLTextureDescriptor *t = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA16Float width:W height:H mipmapped:NO];
    t.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, t.storageMode = MTLStorageModeShared;
    CARenderer *r = [CARenderer rendererWithMTLTexture:[d newTextureWithDescriptor:t] options:@{kCARendererMetalCommandQueue : q}];
    [CATransaction begin], [CATransaction setDisableActions:YES];
    r.layer = scene(n, .5), r.bounds = CGRectMake(0, 0, W, H);
    [CATransaction commit], [CATransaction flush];
    double least = 1e9, work = 1e9;
    for (int i = 0; i < rounds; i++) @autoreleasepool {
        const double t0 = CACurrentMediaTime(), before = instructions();
        [r beginFrameAtTime:CACurrentMediaTime() timeStamp:NULL], [r addUpdateRect:r.bounds], [r render], [r endFrame];
        id<MTLCommandBuffer> c = [q commandBuffer];
        [c commit], [c waitUntilCompleted];
        least = MIN(least, CACurrentMediaTime() - t0), work = MIN(work, instructions() - before);
        if (i < 3) usleep(100000); /* until the specialized shaders are there */
    }
    printf("%s: %.2f ms, %.1f million instructions\n", names[n], least * 1e3, work);
}
enum { ALL = sizeof(all_scenes) / sizeof(all_scenes[0]) };
/* A known difference (#222): the straight edges of a border are not yet as wide as Metal's fwidth makes them. Its size today is the
 * limit, so anything worse still fails. This goes when the edges are right. */
static const struct { const char *scene; int few, most; } known = {"border", 36, 9};
#ifdef GPU
extern int host_failing;
/* With the same renderer each time, as in WindowServer: its pipelines are older than the change */
static void draw_same(id<MTLDevice> d, int n, uint8_t *to) {
    static id<MTLCommandQueue> q;
    static id<MTLTexture> x;
    static CARenderer *r;
    if (!r) {
        q = [d newCommandQueue];
        MTLTextureDescriptor *t = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm width:W height:H mipmapped:NO];
        t.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, t.storageMode = MTLStorageModeShared;
        x = [d newTextureWithDescriptor:t], r = [[CARenderer rendererWithMTLTexture:x options:@{kCARendererMetalCommandQueue : q}] retain];
    }
    [CATransaction begin], [CATransaction setDisableActions:YES];
    r.layer = scene(n, 0), r.bounds = CGRectMake(0, 0, W, H);
    [CATransaction commit], [CATransaction flush];
    [r beginFrameAtTime:CACurrentMediaTime() timeStamp:NULL], [r addUpdateRect:r.bounds], [r render], [r endFrame];
    id<MTLCommandBuffer> c = [q commandBuffer];
    [c commit], [c waitUntilCompleted];
    [x getBytes:to bytesPerRow:W * 4 fromRegion:MTLRegionMake2D(0, 0, W, H) mipmapLevel:0];
}
/* How many values are off by more than 4 and unlike this Mac's in every mirror; jobs: how many the GPU did for it */
static int off_now(id<MTLDevice> mac, id<MTLDevice> ours, int n, unsigned long *jobs) {
    static uint8_t x[W * H * 4], y[W * H * 4];
    const unsigned long before = host_jobs();
    draw(mac, n, 0, x), draw_same(ours, n, y), *jobs = host_jobs() - before;
    return in_no_mirror(mac, n, 0, x, y);
}
static int back_and_forth(id<MTLDevice> mac, id<MTLDevice> ours) {
    static const int scenes[] = {13, 12, 7, 15, 18};
    unsigned long jobs;
    int bad = 0;
    for (int round = 0; round < 3; round++) {
        if (round) { /* until the GPU is off, which costs a few pictures, then with working jobs again */
            host_failing = 1;
            int tries = 0;
            do off_now(mac, ours, 13, &jobs); while (jobs && ++tries < 20);
            host_failing = 0;
            for (int k = 0; k < 5; k++) {
                const int off = off_now(mac, ours, scenes[k], &jobs);
                const BOOL ok = off <= 30 && !jobs;
                bad += !ok, printf("%s round %d, GPU off: %s, %d values wrong, %lu jobs\n", ok ? "ok  " : "FAIL", round, names[scenes[k]], off, jobs);
            }
            const double t0 = CACurrentMediaTime(); /* the first pause takes 30 s, the next one 60 */
            do sleep(1), off_now(mac, ours, 13, &jobs); while (!jobs && CACurrentMediaTime() - t0 < 100);
            printf("back after %.0f s\n", CACurrentMediaTime() - t0);
        }
        for (int k = 0; k < 5; k++) {
            const int off = off_now(mac, ours, scenes[k], &jobs);
            const BOOL ok = off <= 30 && jobs;
            bad += !ok, printf("%s round %d, GPU on: %s, %d values wrong, %lu jobs\n", ok ? "ok  " : "FAIL", round, names[scenes[k]], off, jobs);
        }
    }
    return bad;
}
#endif
int main(int argc, char **argv) {
    setvbuf(stdout, NULL, _IOLBF, 0), setprogname("WindowServer"); /* the CPU draws for no other program */
    @autoreleasepool {
        static uint8_t x[W * H * 4], y[W * H * 4];
        NSBundle *b = argc > 1 ? [NSBundle bundleWithPath:@(argv[1])] : nil;
        id<MTLDevice> mac = MTLCreateSystemDefaultDevice(), ours = [b load] ? [[b.principalClass alloc] initWithAcceleratorPort:cpu_service()] : nil;
        if (!ours || !mac) return puts("no plug-in"), 2;
        same_answers(mac, ours);
        int bad = 0;
#ifdef GPU
        if (getenv("BACK")) return bad = back_and_forth(mac, ours), printf("cpu_layers, back and forth: %s\n", bad ? "FAILED" : "PASSED"), bad != 0;
        if (getenv("HOST_GONE")) draw(ours, 0, 0, y); /* the picture whose job is refused is lost */
#endif
        for (int k = 0; k < (argc > 2 ? argc - 2 : ALL); k++) @autoreleasepool {
            const int n = argc > 2 ? atoi(argv[k + 2]) : all_scenes[k].scene;
            int few = 0;
            for (int i = 0; i < ALL; i++) if (all_scenes[i].scene == n) few = all_scenes[i].few;
            if (getenv("TIME")) {
                time_scene(ours, n, atoi(getenv("TIME")));
                continue;
            }
            for (int half = 0; half < 2; half++) {
                if (half) draw_later(mac, n, x), draw_later(ours, n, y);
                else draw(mac, n, 0, x), draw(ours, n, 0, y);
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

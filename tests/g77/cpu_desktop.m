/* SPDX-License-Identifier: MIT */
/* A desktop while a page scrolls, as MalumCpuMetal.bundle draws it, against this Mac's GPU: a wallpaper, a Dock of glass with
 * icons, and a browser's window with a shadow, round corners and buttons of glass over the page. Half floats, 1334 x 750,
 * and only what changes is drawn again, as on the handheld's display.
 * cpu_desktop PLUGIN.bundle: the pictures of 12 steps. SAVE=FOLDER: as PNG.
 * SYSTEM=1: glass as the system has it on the handheld, which a whole run does in a second program: the Dock's kind and an alert's, with the
 * setting for tinted glass, a display of scale 1 and "Reduce motion" off, over a picture with detail of every size.
 * TIME=40: no comparison, but what a picture costs: the clock, the CPU time of all threads, that of the thread that draws,
 * and instructions, which other programs on the machine hardly change. MAC=1: with this Mac's GPU, for the rest of it.
 * Built like cpu_layers.m. */
#define ALONE
#define main layers_main
#include "layers.m"
#undef main
#include <libproc.h>
#include <sys/resource.h>
unsigned cpu_service(void);
enum { DW = 1334, DH = 750, BAR = 52, PAGE = 3000, STEPS = 12 };
static BOOL system_(void) { return getenv("SYSTEM") != NULL; }
static double instructions(void) {
    struct rusage_info_v4 r = {0};
    return proc_pid_rusage(getpid(), RUSAGE_INFO_V4, (rusage_info_t *)&r) ? 0 : r.ri_instructions / 1e6;
}
static CGContextRef paper(int w, int h, BOOL opaque) {
    CGContextRef c = CGBitmapContextCreate(NULL, w, h, 8, w * 4, CGColorSpaceCreateWithName(kCGColorSpaceSRGB), (opaque ? kCGImageAlphaNoneSkipFirst : kCGImageAlphaPremultipliedFirst) | kCGBitmapByteOrder32Little);
    [NSGraphicsContext setCurrentContext:[NSGraphicsContext graphicsContextWithCGContext:c flipped:NO]];
    return c;
}
static id wallpaper(void) {
    CGContextRef c = paper(DW, DH, YES);
    uint32_t *p = CGBitmapContextGetData(c);
    if (system_()) { // something like wood: long streaks and single dark and bright spots, detail of every size
        static float v[DH][DW];
        uint32_t at = 7;
        memset(v, 0, sizeof(v));
        for (int size = 1; size <= 32; size *= 2) {
            static float n[DH + 2][DW + 2];
            for (int y = 0; y < DH / size + 2; y++) for (int x = 0; x < DW / size / 6 + 2; x++) at = at * 1103515245u + 12345u, n[y][x] = (at >> 16 & 255) / 255.f - .5f;
            for (int y = 0; y < DH; y++) for (int x = 0; x < DW; x++) {
                const float fx = (float)x / size / 6, fy = (float)y / size, a = fx - (int)fx, b = fy - (int)fy;
                const float *t = &n[(int)fy][(int)fx], *u = &n[(int)fy + 1][(int)fx];
                v[y][x] += ((t[0] + (t[1] - t[0]) * a) * (1 - b) + (u[0] + (u[1] - u[0]) * a) * b) * .45f;
            }
        }
        for (int y = 0; y < DH; y++) for (int x = 0; x < DW; x++) {
            const float k = v[y][x], r = .66f + k * .8f, g = .46f + k * .75f, bl = .34f + k * .5f;
#define BYTE(f) (uint32_t)(255 * MAX(0, MIN(1, f)))
            p[y * DW + x] = 0xff000000u | BYTE(r) << 16 | BYTE(g) << 8 | BYTE(bl);
        }
    } else
    for (int y = 0; y < DH; y++) for (int x = 0; x < DW; x++) p[y * DW + x] = 0xff000000u | (60 + x * 150 / DW) << 16 | (90 + (x * 3 + y * 5) / 16 % 64) << 8 | (200 - y * 150 / DH);
    return (id)CGBitmapContextCreateImage(c);
}
static id cards(int from, int rows) { // a piece of the page: cards with text
    CGContextRef c = paper(1270, rows, YES);
    CGContextSetRGBFillColor(c, 1, 1, 1, 1), CGContextFillRect(c, CGRectMake(0, 0, 1270, rows));
    for (int i = from / 147 - 1; i <= (from + rows) / 147; i++) {
        const double y = rows - (i * 147 - from) - 140;
        CGContextSetRGBFillColor(c, .76 + (i + 3) % 3 * .05, .76 + (i + 5) % 5 * .04, .8 + (i + 4) % 4 * .04, 1);
        CGContextAddPath(c, CGPathCreateWithRoundedRect(CGRectMake(16, y, 1230, 138), 12, 12, NULL)), CGContextFillPath(c);
        NSString *s = [NSString stringWithFormat:@"Row %d\n\nThe quick brown fox jumps over the lazy dog. The quick brown fox jumps over the lazy dog. The quick brown fox jumps over the lazy dog.", i];
        [s drawInRect:NSMakeRect(30, y + 8, 1200, 120) withAttributes:@{NSFontAttributeName : [NSFont systemFontOfSize:16]}];
    }
    return (id)CGBitmapContextCreateImage(c);
}
static id words(NSString *s, int w, int h, double grey) {
    CGContextRef c = paper(w, h, NO);
    [s drawInRect:NSMakeRect(4, 0, w - 8, h - 4) withAttributes:@{NSFontAttributeName : [NSFont systemFontOfSize:13], NSForegroundColorAttributeName : [NSColor colorWithWhite:grey alpha:1]}];
    return (id)CGBitmapContextCreateImage(c);
}
static CALayer *pane(CALayer *in, CGRect at, double radius, int kind) { // glass; kinds of the system: 0 as an alert, 2 as the Dock
    static NSMutableArray *keep;
    if (!keep) [NSApplication sharedApplication], keep = [NSMutableArray new];
    NSWindow *w = [[NSWindow alloc] initWithContentRect:NSMakeRect(0, 0, DW, DH) styleMask:0 backing:NSBackingStoreBuffered defer:YES];
    NSView *g = [[NSClassFromString(@"NSGlassEffectView") alloc] initWithFrame:at];
    [g setValue:@(radius) forKey:@"cornerRadius"], [g setValue:[[NSView alloc] initWithFrame:g.bounds] forKey:@"contentView"];
    if (system_() && [g respondsToSelector:@selector(set_variant:)]) ((void (*)(id, SEL, NSInteger))objc_msgSend)(g, @selector(set_variant:), kind);
    w.contentView.wantsLayer = YES, [w.contentView addSubview:g], [w.contentView layoutSubtreeIfNeeded], [w displayIfNeeded];
    [keep addObject:w];
    CALayer *l = g.layer;
    [l removeFromSuperlayer], l.frame = at, [in addSublayer:l];
    return l;
}
static CALayer *plain(CALayer *in, CGRect at, id contents) {
    CALayer *l = [CALayer layer];
    l.frame = at, l.contents = contents, [in addSublayer:l];
    return l;
}
static CALayer *desktop(CALayer **page, CALayer **moves) {
    CALayer *root = [CALayer layer];
    root.frame = CGRectMake(0, 0, DW, DH), root.contents = wallpaper();
    /* what is behind the menu bar in other colors, as the system's materials have it */
    CALayer *behind = [NSClassFromString(@"CABackdropLayer") layer];
    NSMutableArray *filters = [NSMutableArray new];
    for (NSString *n in @[ @"gaussianBlur", @"colorSaturate" ]) {
        id f = [NSClassFromString(@"CAFilter") performSelector:@selector(filterWithType:) withObject:n];
        if (f) [f setValue:[n isEqual:@"gaussianBlur"] ? @12 : @1.6 forKey:[n isEqual:@"gaussianBlur"] ? @"inputRadius" : @"inputAmount"], [filters addObject:f];
    }
    behind.frame = CGRectMake(0, DH - 30, DW, 30), behind.filters = filters, [root addSublayer:behind];
    CALayer *menu = plain(root, CGRectMake(0, DH - 30, DW, 30), words(@"Safari   File   Edit   View   History   Bookmarks   Window   Help", DW, 30, 1));
    menu.backgroundColor = CGColorCreateSRGB(.1, .2, .4, .5);
    /* the window: a shadow, and in it the page under a bar with glass */
    CALayer *shadow = plain(root, CGRectMake(55, 0, 1279, DH - 30), nil), *window = plain(shadow, shadow.bounds, nil);
    shadow.backgroundColor = grey(1, 1), shadow.cornerRadius = 16, shadow.cornerCurve = SMOOTH;
    shadow.shadowOpacity = .5, shadow.shadowRadius = 18, shadow.shadowOffset = CGSizeMake(0, -8);
    shadow.shadowPath = CGPathCreateWithRoundedRect(shadow.bounds, 16, 16, NULL); // as the window server's own
    window.masksToBounds = YES, window.cornerRadius = 16, window.cornerCurve = SMOOTH, window.backgroundColor = grey(1, 1);
    *page = plain(window, CGRectMake(0, DH - 30 - PAGE, 1270, PAGE), nil);
    for (int y = 0; y < PAGE; y += 500) plain(*page, CGRectMake(0, PAGE - y - 500, 1270, 500), cards(y, 500));
    CALayer *thumb = plain(window, CGRectMake(1265, 560, 10, 20), nil);
    thumb.backgroundColor = grey(.4, .6), thumb.cornerRadius = 5;
    pane(window, CGRectMake(0, DH - 30 - BAR, 1279, BAR), 0, 0);
    static const double buttons[][2] = {{96, 64}, {167, 74}, {376, 527}, {1159, 112}};
    for (int i = 0; i < 4; i++) {
        const CGRect at = CGRectMake(buttons[i][0], DH - 30 - BAR + 8, buttons[i][1], 36);
        pane(window, at, 18, 0), plain(window, CGRectInset(at, 10, 4), words(i == 2 ? @"127.0.0.1" : @"+  <", at.size.width - 20, 28, .1));
    }
    for (int i = 0; i < 3; i++) {
        CALayer *b = plain(window, CGRectMake(20 + 23 * i, DH - 30 - 33, 14, 14), nil);
        b.cornerRadius = 7, b.backgroundColor = CGColorCreateSRGB(i < 2, i > 0 ? .75 : .3, .2, 1);
    }
    if (system_()) { // something that moves behind both
        *moves = plain(root, CGRectMake(20, 100, 60, 40), (id)icon(3));
        pane(root, CGRectMake(500, 250, 260, 220), 26, 0);
    }
    pane(root, CGRectMake(5, 30, 48, 660), 14, 2);
    for (int i = 0; i < 17; i++) plain(root, CGRectMake(14, 40 + i * 38, 30, 30), (id)icon(i)).minificationFilter = i & 1 && !system_() ? kCAFilterTrilinear : kCAFilterLinear;
    return root;
}
static CARenderer *renderer(id<MTLCommandQueue> q, id<MTLTexture> x, CALayer **page, CALayer **moves) {
    CARenderer *r = [[CARenderer rendererWithMTLTexture:x options:@{kCARendererMetalCommandQueue : q}] retain];
    [CATransaction begin], [CATransaction setDisableActions:YES];
    r.layer = desktop(page, moves), r.bounds = CGRectMake(0, 0, DW, DH);
    [CATransaction commit], [CATransaction flush];
    return r;
}
static void step(CARenderer *r, id<MTLCommandQueue> q, CALayer *page, CALayer *moves, int i, BOOL whole) {
    [CATransaction begin], [CATransaction setDisableActions:YES];
    page.position = CGPointMake(page.position.x, DH - 30 - PAGE / 2 + i * 37 % 2200);
    moves.position = CGPointMake(40, 100 + i * 29 % 560);
    [CATransaction commit], [CATransaction flush];
    [r beginFrameAtTime:CACurrentMediaTime() timeStamp:NULL];
    if (whole) [r addUpdateRect:r.bounds];
    [r render], [r endFrame];
    id<MTLCommandBuffer> c = [q commandBuffer];
    [c commit], [c waitUntilCompleted];
}
static id<MTLTexture> target(id<MTLDevice> d) {
    MTLTextureDescriptor *t = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA16Float width:DW height:DH mipmapped:NO];
    t.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, t.storageMode = MTLStorageModeShared;
    return [d newTextureWithDescriptor:t];
}
static void pictures(id<MTLDevice> d, uint8_t *to) {
    id<MTLCommandQueue> q = [d newCommandQueue];
    id<MTLTexture> x = target(d);
    CALayer *page, *moves = nil;
    CARenderer *r = renderer(q, x, &page, &moves);
    __fp16 *h = malloc(DW * DH * 8);
    for (int i = 0; i < 4; i++) step(r, q, page, moves, i, YES), usleep(200000); // until the specialized shaders are there
    for (int i = 0; i < STEPS; i++) {
        step(r, q, page, moves, i * 5 + 4, !i);
        [x getBytes:h bytesPerRow:DW * 8 fromRegion:MTLRegionMake2D(0, 0, DW, DH) mipmapLevel:0];
        for (int k = 0; k < DW * DH * 4; k++) to[(size_t)i * DW * DH * 4 + (k & ~3) + (k % 4 < 3 ? 2 - k % 4 : 3)] = MAX(0, MIN(1, h[k])) * 255 + .5;
    }
    free(h);
}
static double seconds(struct timeval t) { return t.tv_sec + t.tv_usec / 1e6; }
static double used(void) {
    struct rusage u;
    getrusage(RUSAGE_SELF, &u);
    return (seconds(u.ru_utime) + seconds(u.ru_stime)) * 1e3;
}
static int by_size(const void *a, const void *b) { return *(double *)a < *(double *)b ? -1 : *(double *)a > *(double *)b; }
static void time_it(id<MTLDevice> d, int rounds) {
    id<MTLCommandQueue> q = [d newCommandQueue];
    CALayer *page, *moves = nil;
    CARenderer *r = renderer(q, target(d), &page, &moves);
    for (int i = 0; i < 4; i++) step(r, q, page, moves, i, YES), usleep(200000);
    double *v[4];
    for (int k = 0; k < 4; k++) v[k] = malloc(rounds * sizeof(double));
    for (int i = 0; i < rounds; i++) @autoreleasepool {
        const double t = CACurrentMediaTime() * 1e3, a = used(), c = cpu(), n = instructions();
        step(r, q, page, moves, i + 4, NO);
        v[0][i] = CACurrentMediaTime() * 1e3 - t, v[1][i] = used() - a, v[2][i] = cpu() - c, v[3][i] = instructions() - n;
    }
    for (int k = 0; k < 4; k++) qsort(v[k], rounds, sizeof(double), by_size);
    printf("a picture while scrolling, middle and least of %d: clock %.1f, %.1f ms; all threads %.1f, %.1f ms; the drawing thread %.1f, %.1f ms; %.1f, %.1f million instructions\n",
           rounds, v[0][rounds / 2], v[0][0], v[1][rounds / 2], v[1][0], v[2][rounds / 2], v[2][0], v[3][rounds / 2], v[3][0]);
}
int main(int argc, char **argv) {
    setvbuf(stdout, NULL, _IOLBF, 0), setprogname("WindowServer"); /* the CPU draws for no other program */
    @autoreleasepool {
        if (system_()) {
            [NSApplication sharedApplication], [NSUserDefaults.standardUserDefaults setVolatileDomain:@{@"NSGlassTintAmount" : @.5} forName:NSArgumentDomain];
            for (Class c in @[ NSWindow.class, NSScreen.class ]) method_setImplementation(class_getInstanceMethod(c, @selector(backingScaleFactor)), (IMP)one);
            method_setImplementation(class_getInstanceMethod(object_getClass(NSWorkspace.sharedWorkspace), @selector(accessibilityDisplayShouldReduceMotion)), (IMP)no);
        }
        NSBundle *b = argc > 1 ? [NSBundle bundleWithPath:@(argv[1])] : nil;
        id<MTLDevice> mac = MTLCreateSystemDefaultDevice(), ours = [b load] ? [[b.principalClass alloc] initWithAcceleratorPort:cpu_service()] : nil;
        if (!ours || !mac) return puts("no plug-in"), 2;
        same_answers(mac, ours);
        if (getenv("TIME")) return time_it(getenv("MAC") ? mac : ours, atoi(getenv("TIME"))), 0;
        uint8_t *x = calloc(STEPS, DW * DH * 4), *y = calloc(STEPS, DW * DH * 4);
        pictures(mac, x), pictures(ours, y);
        int bad = 0;
        for (int i = 0; i < STEPS; i++) {
            const uint8_t *p = x + (size_t)i * DW * DH * 4, *o = y + (size_t)i * DW * DH * 4;
            int off = 0, most = 0, low = 255, high = 0, x0 = DW, y0 = DH, x1 = 0, y1 = 0;
            for (int k = 0; k < DW * DH * 4; k++) {
                if (k % 4 == 3) continue;
                const int e = abs(p[k] - o[k]), px = k / 4 % DW, py = k / 4 / DW;
                most = MAX(most, e), low = MIN(low, p[k]), high = MAX(high, p[k]);
                if (e > 4) off++, x0 = MIN(x0, px), x1 = MAX(x1, px), y0 = MIN(y0, py), y1 = MAX(y1, py);
            }
            /* most of it lies in and next to the Dock, and was there before rows were drawn at once: a limit against more of it */
            const BOOL ok = off <= (system_() ? 40 : i ? 4000 : 8000) && most <= 100 && high - low > 100;
            bad += !ok, printf("%s step %d: %d values off by more than 4, at most %d", ok ? "ok  " : "FAIL", i, off, most);
            if (off) printf(", in %d,%d to %d,%d", x0, y0, x1, y1);
            puts("");
            if (getenv("WHERE")) { // the squares of 32 pixels with most of them
                static int in[DH / 32 + 1][DW / 32 + 1];
                memset(in, 0, sizeof(in));
                for (int k = 0; k < DW * DH * 4; k++) if (k % 4 < 3 && abs(p[k] - o[k]) > 4) in[k / 4 / DW / 32][k / 4 % DW / 32]++;
                for (int n = 0; n < 12; n++) {
                    int *best = &in[0][0];
                    for (int k = 0; k < (DH / 32 + 1) * (DW / 32 + 1); k++) if (in[0][k] > *best) best = &in[0][k];
                    if (*best) printf("  %d,%d: %d", (int)(best - in[0]) % (DW / 32 + 1) * 32, (int)(best - in[0]) / (DW / 32 + 1) * 32, *best), *best = 0;
                }
                puts("");
            }
            if (getenv("SAVE")) save_(getenv("SAVE"), [NSString stringWithFormat:@"desk-%d-mac", i], (uint8_t *)p, DW, DH), save_(getenv("SAVE"), [NSString stringWithFormat:@"desk-%d-ours", i], (uint8_t *)o, DW, DH);
        }
        if (!system_()) bad += other(2, argv, @{@"SYSTEM" : @"1"});
        printf("cpu_desktop%s: %s\n", system_() ? ", the system's glass" : "", bad ? "FAILED" : "PASSED");
        return bad != 0;
    }
}

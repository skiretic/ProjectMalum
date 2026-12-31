/* SPDX-License-Identifier: MIT */
/* How this Mac's GPU covers one white layer with continuous corners, in half floats, to find the shape of the corner from:
 * corner_shape PLUGIN.bundle NAME=NUMBER... FILE. The names: w, h, r (the layer), x, y (its place), s (scaled), a (turned), n (the
 * picture's size), field=1 (a CASDFLayer with a fill; with
 * least and most the distance itself, from least to most; oval: gradientOvalization), all=1 (red, green, blue and alpha), round=1, r1 to r4 (a radius for each corner; q1 to q4 its height),
 * mask (maskedCorners), border (black), blend=1 or 2 (lighten or darken, 16 x 16 pairs of colors),
 * first=1 (what is passed with the first picture, by the general shader), two=1 (one more field beside it, merged by smooth),
 * ours=1 (drawn by the plug-in), draws=1 (what is passed). FILE: n x n half floats, the coverage. What was found with it stands at the constants of supercircle.h. */
#define PARTS_ONLY
#include "ca_draws.m"
static double number_(int argc, char **argv, const char *name, double or_) {
    const size_t n = strlen(name);
    for (int i = 2; i < argc; i++) if (!strncmp(argv[i], name, n) && argv[i][n] == 61) return atof(argv[i] + n + 1);
    return or_;
}
static CGColorRef blend_color(int k) { /* 0 to 11 ordinary ones, 12 to 15 beyond white */
    static const float c[16][4] = {{0, 0, 0, 1}, {1, 1, 1, 1}, {.2, .5, .8, 1}, {.8, .5, .2, 1}, {.6, .3, .1, .5}, {.1, .9, .4, .5}, {.2, .5, .8, .25}, {.9, .1, .5, .75},
        {0, 0, 0, 0}, {1, 1, 1, .3}, {0, 0, 0, .6}, {.45, .55, .65, .9}, {2, .5, 1.5, 1}, {1.2, 3, .1, .5}, {-.2, .5, 1.1, 1}, {4, 4, 4, .7}};
    return CGColorCreate(CGColorSpaceCreateWithName(kCGColorSpaceExtendedSRGB), (CGFloat[]){c[k][0], c[k][1], c[k][2], c[k][3]});
}
int main(int argc, char **argv) {
    @autoreleasepool {
#define N(NAME, OR) number_(argc, argv, NAME, OR)
        setprogname("WindowServer");
        NSBundle *b = [NSBundle bundleWithPath:@(argv[1])];
        id<MTLDevice> mac = MTLCreateSystemDefaultDevice(), ours = [b load] ? [[b.principalClass alloc] initWithAcceleratorPort:cpu_service()] : nil;
        if (!ours || !mac) return puts("no plug-in"), 2;
        same_answers(mac, ours), copies = [NSMutableArray new], read_ = [NSMutableOrderedSet new], numbers = [NSMutableOrderedSet new], take(mac);
        const int n = N("n", 1024);
        const double w = N("w", 800), h = N("h", 800), r = N("r", 200), s = N("s", 1);
        if (N("ours", 0)) mac = ours;
        id<MTLCommandQueue> q = [mac newCommandQueue];
        MTLTextureDescriptor *t = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA16Float width:n height:n mipmapped:NO];
        t.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, t.storageMode = MTLStorageModeShared;
        id<MTLTexture> x = [mac newTextureWithDescriptor:t];
        CARenderer *c = [CARenderer rendererWithMTLTexture:x options:@{kCARendererMetalCommandQueue : q, kCARendererColorSpace : (id)CGColorSpaceCreateWithName(kCGColorSpaceSRGB)}];
        [CATransaction begin], [CATransaction setDisableActions:YES];
        CALayer *root = [CALayer layer], *l = [CALayer layer];
        root.frame = CGRectMake(0, 0, n, n), root.backgroundColor = CGColorCreateSRGB(0, 0, 0, 1), root.geometryFlipped = N("flip", 0);
        const CGRect at = CGRectMake(0, 0, w, h);
        CALayer *shape;
        if (N("field", 0)) {
            CALayer *e = [NSClassFromString(@"CASDFElementLayer") layer];
            l = [NSClassFromString(@"CASDFLayer") layer], e.frame = at, e.cornerRadius = r, e.cornerCurve = N("round", 0) ? kCACornerCurveCircular : kCACornerCurveContinuous;
            id f = [NSClassFromString(N("most", 0) ? @"CASDFOutputEffect" : @"CASDFFillEffect") new];
            if (N("most", 0)) [f setValue:@(N("least", 0)) forKey:@"minimum"], [f setValue:@(N("most", 0)) forKey:@"maximum"];
            else [f setValue:(id)CGColorCreateSRGB(1, 1, 1, 1) forKey:@"color"];
            [e setValue:@(N("oval", 0)) forKey:@"gradientOvalization"], [l setValue:f forKey:@"effect"], [l addSublayer:e], shape = e;
            if (N("two", 0)) {
                CALayer *m = [NSClassFromString(@"CASDFElementLayer") layer];
                m.frame = CGRectMake(w - 40, h / 2, 90, 90), m.cornerRadius = 26, m.cornerCurve = kCACornerCurveContinuous;
                [l addSublayer:m], [l setValue:@(N("smooth", 0)) forKey:@"smoothness"];
            }
        } else {
            l.cornerCurve = N("round", 0) ? kCACornerCurveCircular : kCACornerCurveContinuous, l.cornerRadius = r, l.backgroundColor = CGColorCreateSRGB(1, 1, 1, 1);
            if (N("mask", 0)) l.maskedCorners = (CACornerMask)N("mask", 0);
            l.borderWidth = N("border", 0), l.borderColor = CGColorCreateSRGB(0, 0, 0, 1);
            shape = l;
        }
        typedef struct { CGSize at[4]; } Radii;
        const double r1 = N("r1", -1), r2 = N("r2", r1), r3 = N("r3", r1), r4 = N("r4", r1);
        if (r1 >= 0) ((void (*)(id, SEL, Radii))objc_msgSend)(shape, @selector(setCornerRadii:), (Radii){{{r1, N("q1", r1)}, {r2, N("q2", r2)}, {r3, N("q3", r3)}, {r4, N("q4", r4)}}});
        l.anchorPoint = CGPointZero, l.bounds = at, l.position = CGPointMake(N("x", 8), N("y", 8));
        l.transform = CATransform3DRotate(CATransform3DMakeScale(s, s, 1), N("a", 0), 0, 0, 1);
        if (N("blend", 0)) { /* 16 x 16 fields: a color behind, and one over it as a small round fill with a blend mode. Color k of BLEND_COLORS: */
            root.backgroundColor = NULL, l.hidden = YES;
            for (int i = 0; i < 256; i++) {
                CALayer *behind = [CALayer layer], *over = [CALayer layer];
                behind.frame = CGRectMake(i % 16 * n / 16, i / 16 * n / 16, n / 16, n / 16), over.frame = CGRectInset(behind.frame, 2, 2);
                behind.backgroundColor = blend_color(i / 16), over.backgroundColor = blend_color(i % 16), over.cornerRadius = 6;
                over.compositingFilter = N("blend", 0) == 2 ? @"darkenBlendMode" : @"lightenBlendMode";
                [root addSublayer:behind], [root addSublayer:over];
            }
        }
        [root addSublayer:l];
        c.layer = root, c.bounds = CGRectMake(0, 0, n, n);
        [CATransaction commit], [CATransaction flush];
        for (int i = 0; i < 6; i++) @autoreleasepool {
            on = (i == 5 && N("draws", 0)) || (!i && N("first", 0));
            if (N("blend", 0)) [x replaceRegion:MTLRegionMake2D(0, 0, n, n) mipmapLevel:0 withBytes:calloc(n * n, 8) bytesPerRow:n * 8]; /* nothing clears it */
            [c beginFrameAtTime:CACurrentMediaTime() timeStamp:NULL], [c addUpdateRect:c.bounds], [c render], [c endFrame];
            id<MTLCommandBuffer> k = [q commandBuffer];
            [k commit], [k waitUntilCompleted], on = NO, usleep(30000);
            [CATransaction begin], [CATransaction setDisableActions:YES];
            if (N("blend", 0)) for (CALayer *k in root.sublayers) k.zPosition = 0, k.contentsScale = i % 2 ? 1 : 2, k.transform = CATransform3DMakeTranslation(0, 0, i % 2);
            else root.backgroundColor = CGColorCreateSRGB(0, 0, i % 2 ? 0 : 1e-3, 1);
            [CATransaction commit], [CATransaction flush];
        }
        const int all = N("all", 0) ? 4 : 1;
        __fp16 *p = malloc((size_t)n * n * 8), *o = malloc((size_t)n * n * 2 * all);
        [x getBytes:p bytesPerRow:n * 8 fromRegion:MTLRegionMake2D(0, 0, n, n) mipmapLevel:0];
        for (int i = 0; i < n * n * all; i++) o[i] = all == 4 ? p[i] : p[4 * i + 1];
        FILE *f = fopen(argv[argc - 1], "wb");
        return !f || fwrite(o, 2, (size_t)n * n * all, f) != (size_t)n * n * all || fclose(f);
    }
}

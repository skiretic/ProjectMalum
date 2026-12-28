/* Core Animation layers with round corners on this Mac's GPU and on the plug-in with the simulated one, as WindowServer
 * and the applications draw them: layers PLUGIN.bundle [FOLDER for the pictures].
 * layers - FOLDER: only the GPU that macOS has, for a run on the device. Compare the pictures with those of another. */
#import <AppKit/AppKit.h>
#import <Metal/Metal.h>
#import <QuartzCore/QuartzCore.h>
@interface NSObject (Device)
- (id)initWithAcceleratorPort:(mach_port_t)port;
@end
#ifdef ALONE /* without the simulated GPU */
static unsigned host_service(void) { return 0; }
static unsigned long host_jobs(void) { return 0; }
#else
unsigned host_service(void);
unsigned long host_jobs(void);
#endif
enum { W = 1024, H = 512, SCENES = 12 };
static CGColorRef grey(double g, double a) { return CGColorCreateGenericGray(g, a); }
static CGImageRef ring(void) { // a frame to be stretched in nine parts
    CGColorSpaceRef cs = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
    CGContextRef c = CGBitmapContextCreate(NULL, 41, 41, 8, 0, cs, kCGImageAlphaPremultipliedFirst | kCGBitmapByteOrder32Little);
    CGContextSetRGBStrokeColor(c, 1, 1, 1, .5);
    CGContextAddPath(c, CGPathCreateWithRoundedRect(CGRectMake(.5, .5, 40, 40), 18, 18, NULL)), CGContextStrokePath(c);
    return CGBitmapContextCreateImage(c);
}
static CALayer *scene(int n, double at) {
    CALayer *root = [CALayer layer], *l = [CALayer layer];
    root.frame = CGRectMake(0, 0, W, H), root.backgroundColor = CGColorCreateSRGB(.2, .35, .5, 1);
    l.frame = CGRectMake(20 + at, 15 + at, 270, 160), l.backgroundColor = grey(.16, 1);
    [root addSublayer:l];
    l.cornerRadius = 18;
    CALayer *in = [CALayer layer];
    in.frame = CGRectMake(120, 0, 150, 160), in.backgroundColor = grey(.3, 1);
    switch (n) {
    case 0: break;
    case 1: l.cornerCurve = kCACornerCurveContinuous; break;
    case 2: l.cornerCurve = kCACornerCurveContinuous, l.borderWidth = 1, l.borderColor = grey(1, .4); break;
    case 3: l.masksToBounds = YES, [l addSublayer:in]; break;
    case 4: l.masksToBounds = YES, l.cornerCurve = kCACornerCurveContinuous, [l addSublayer:in]; break;
    case 5: l.maskedCorners = kCALayerMaxXMaxYCorner, l.masksToBounds = YES, l.cornerCurve = kCACornerCurveContinuous, [l addSublayer:in]; break;
    case 6: l.cornerRadius = 0, l.contents = (id)ring(), l.contentsCenter = CGRectMake(20 / 41., 20 / 41., 1 / 41., 1 / 41.); break;
    case 7: l.shadowOpacity = .7, l.shadowRadius = 9, l.shadowOffset = CGSizeMake(0, -4); break;
    case 8: l.masksToBounds = YES, l.opacity = .6, l.cornerCurve = kCACornerCurveContinuous, [l addSublayer:in]; break;
    case 10: case 11: // System Settings' boxes: a thin white over dark, in a window with round corners
        l.frame = CGRectMake(96 + at, 40 + at, 741, 440), l.masksToBounds = n == 10, l.cornerCurve = kCACornerCurveContinuous, l.borderWidth = n - 10, l.borderColor = grey(1, .1);
        for (int i = 0; i < 4; i++) {
            CALayer *box = [CALayer layer];
            box.frame = CGRectMake(253, 12 + i * 107, 468, 97), box.backgroundColor = grey(1, .04), box.cornerRadius = i < 2 ? 16 : 18;
            box.cornerCurve = i & 1 ? kCACornerCurveContinuous : kCACornerCurveCircular;
            [l addSublayer:box];
        }
        break;
    case 9: l.backgroundColor = grey(1, .05), l.cornerCurve = kCACornerCurveContinuous; break;
    }
    return root;
}
static const char *names[] = {"round", "continuous", "border", "clip", "clip continuous", "one corner", "nine parts", "shadow", "clip in a group", "see-through", "boxes", "boxes and a frame"};
static void draw(id<MTLDevice> d, int n, double at, uint8_t *to) {
    id<MTLCommandQueue> q = [d newCommandQueue];
    MTLTextureDescriptor *t = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm width:W height:H mipmapped:NO];
    t.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, t.storageMode = MTLStorageModeShared;
    id<MTLTexture> x = [d newTextureWithDescriptor:t];
    CARenderer *r = [CARenderer rendererWithMTLTexture:x options:@{kCARendererMetalCommandQueue : q}];
    [CATransaction begin], [CATransaction setDisableActions:YES];
    r.layer = scene(n, at), r.bounds = CGRectMake(0, 0, W, H);
    [CATransaction commit], [CATransaction flush];
    [r beginFrameAtTime:CACurrentMediaTime() timeStamp:NULL], [r addUpdateRect:r.bounds], [r render], [r endFrame];
    id<MTLCommandBuffer> c = [q commandBuffer]; // after the renderer's
    [c commit], [c waitUntilCompleted];
    [x getBytes:to bytesPerRow:W * 4 fromRegion:MTLRegionMake2D(0, 0, W, H) mipmapLevel:0];
}
static void save(const char *folder, NSString *name, uint8_t *p) {
    CGContextRef c = CGBitmapContextCreate(p, W, H, 8, W * 4, CGColorSpaceCreateWithName(kCGColorSpaceSRGB), kCGImageAlphaNoneSkipFirst | kCGBitmapByteOrder32Little);
    NSBitmapImageRep *r = [[NSBitmapImageRep alloc] initWithCGImage:CGBitmapContextCreateImage(c)];
    [[r representationUsingType:NSBitmapImageFileTypePNG properties:@{}] writeToFile:[NSString stringWithFormat:@"%s/%@.png", folder, name] atomically:NO];
}
int main(int argc, char **argv) {
    setvbuf(stdout, NULL, _IOLBF, 0), setenv("MALUM_G77_APP", "1", 1);
    if (getenv("PROG")) setprogname(getenv("PROG")); /* PROG=WindowServer: its way through the plug-in; a few corner pixels are up to 19 off there */
    @autoreleasepool {
        static uint8_t x[W * H * 4], y[W * H * 4];
        if (argc > 2 && !strcmp(argv[1], "-")) {
            id<MTLDevice> d = MTLCreateSystemDefaultDevice();
            printf("%s\n", d ? d.name.UTF8String : "no device");
            for (int n = 0; d && n < 2 * SCENES; n++) draw(d, n / 2, n % 2 * .5, x), save(argv[2], [NSString stringWithFormat:@"%d-%g", n / 2, n % 2 * .5], x);
            return !d;
        }
        NSBundle *b = argc > 1 ? [NSBundle bundleWithPath:@(argv[1])] : nil;
        id ours = [b load] ? [[b.principalClass alloc] initWithAcceleratorPort:host_service()] : nil;
        if (!ours) return printf("no plug-in\n"), 2;
        int bad = 0;
        for (int n = 0; n < SCENES; n++)
            for (double at = 0; at < 1; at += .5) {
                const unsigned long before = host_jobs();
                draw(MTLCreateSystemDefaultDevice(), n, at, x), draw(ours, n, at, y);
                unsigned most = 0, off = 0, x0 = W, y0 = H, x1 = 0, y1 = 0;
                for (int i = 0; i < W * H; i++)
                    for (int c = 0; c < 3; c++) {
                        const unsigned v = abs(x[i * 4 + c] - y[i * 4 + c]), px = i % W, py = i / W;
                        most = MAX(most, v);
                        if (v > 4) off++, x0 = MIN(x0, px), x1 = MAX(x1, px), y0 = MIN(y0, py), y1 = MAX(y1, py);
                    }
                const bool good = !off && host_jobs() > before;
                bad += !good;
                printf("%s at %.1f: %lu jobs, %u values off by more than 4, at most %u", names[n], at, host_jobs() - before, off, most);
                if (off) printf(", in %u,%u to %u,%u", x0, y0, x1, y1);
                puts(good ? "" : "  WRONG");
                if (argc > 2) save(argv[2], [NSString stringWithFormat:@"%d-%g-mac", n, at], x), save(argv[2], [NSString stringWithFormat:@"%d-%g-ours", n, at], y);
            }
        printf("Core Animation: %s\n", bad ? "FAILED" : "PASSED");
        return bad != 0;
    }
}

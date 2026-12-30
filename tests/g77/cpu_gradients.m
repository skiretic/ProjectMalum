/* SPDX-License-Identifier: MIT */
/* Core Animation's gradients (straight, radial, conic) as MalumCpuMetal.bundle draws them, against this Mac's GPU, every
 * pixel: cpu_gradients PLUGIN.bundle. The login screen is darker around its middle: a radial one.
 * clang -dynamiclib -framework IOKit -install_name @rpath/libcpushim.dylib -o libcpushim.dylib tests/g77/cpu_shim.c
 * clang -fno-objc-arc -o cpu_gradients tests/g77/cpu_gradients.m libcpushim.dylib -Wl,-rpath,. -framework AppKit \
 *     -framework Metal -framework QuartzCore */
#import <AppKit/AppKit.h>
#import <Metal/Metal.h>
#import <QuartzCore/QuartzCore.h>
@interface NSObject (Device)
- (id)initWithAcceleratorPort:(mach_port_t)port;
@end
unsigned cpu_service(void);
enum { W = 256, H = 192, KINDS = 10, MOST = 3 };
static const char *names[KINDS] = {"straight", "across", "radial", "radial, off center", "oval", "conic", "conic, turned", "radial, masked", "conic over half floats", "login screen"};
static CALayer *scene(int kind, int light) {
    CALayer *root = [CALayer layer];
    root.frame = CGRectMake(0, 0, W, H), root.backgroundColor = CGColorCreateSRGB(.9, .8, .7, 1);
    CAGradientLayer *g = [CAGradientLayer layer];
    g.frame = root.frame;
    const double c = light;
    g.colors = @[ (id)CGColorCreateSRGB(c, c, c, 0), (id)CGColorCreateSRGB(c, .5, c, .5), (id)CGColorCreateSRGB(c, c, c, .8) ];
    g.locations = @[ @0, @.4, @1 ];
    static const double from[KINDS][4] = {{.5, 0, .5, 1}, {0, .5, 1, .5}, {.5, .5, 1, 1}, {.2, .9, 1.3, 1.6}, {.5, .5, 1, .7}, {.5, .5, .5, 0}, {.4, .6, 1, .9}, {.5, .5, 1, 1}, {.5, .5, 1, .5}, {.5, .5, 1, 1}};
    g.startPoint = CGPointMake(from[kind][0], from[kind][1]), g.endPoint = CGPointMake(from[kind][2], from[kind][3]);
    g.type = kind < 2 ? kCAGradientLayerAxial : kind < 5 || kind == 7 || kind == 9 ? kCAGradientLayerRadial : kCAGradientLayerConic;
    CALayer *top = g;
    if (kind == 7) { // the gradient's alpha masks a color
        top = [CALayer layer], top.frame = root.frame, top.backgroundColor = CGColorCreateSRGB(.1, .2, .6, 1), top.mask = g;
    }
    if (kind == 9) top.compositingFilter = @"darkenBlendMode"; // TimgBdrkXhfcun_IsrcCrd
    [root addSublayer:top];
    return root;
}
static void draw(id<MTLDevice> d, int kind, int light, float *out) {
    static __fp16 half[W * H * 4];
    static uint8_t bytes[W * H * 4];
    const BOOL halves = kind >= 8;
    MTLTextureDescriptor *t = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:halves ? MTLPixelFormatRGBA16Float : MTLPixelFormatBGRA8Unorm width:W height:H mipmapped:NO];
    t.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, t.storageMode = MTLStorageModeShared;
    id<MTLTexture> x = [d newTextureWithDescriptor:t];
    id<MTLCommandQueue> q = [d newCommandQueue];
    CARenderer *r = [CARenderer rendererWithMTLTexture:x options:@{kCARendererMetalCommandQueue : q}];
    r.layer = scene(kind, light), r.bounds = CGRectMake(0, 0, W, H);
    [CATransaction commit], [CATransaction flush];
    for (int i = 0; i < 3; i++) { // the last time surely with the specialized shader
        [r beginFrameAtTime:CACurrentMediaTime() timeStamp:NULL], [r addUpdateRect:r.bounds], [r render], [r endFrame];
        id<MTLCommandBuffer> c = [q commandBuffer];
        [c commit], [c waitUntilCompleted], usleep(200000);
    }
    [x getBytes:halves ? (void *)half : bytes bytesPerRow:W * (halves ? 8 : 4) fromRegion:MTLRegionMake2D(0, 0, W, H) mipmapLevel:0];
    for (int i = 0; i < W * H * 4; i++) out[i] = halves ? half[i] * 255 : bytes[i];
}
int main(int argc, char **argv) {
    setvbuf(stdout, NULL, _IOLBF, 0), setprogname("WindowServer"); // the CPU draws for no other program
    @autoreleasepool {
        NSBundle *b = argc > 1 ? [NSBundle bundleWithPath:@(argv[1])] : nil;
        id<MTLDevice> mac = MTLCreateSystemDefaultDevice(), ours = [b load] ? [[b.principalClass alloc] initWithAcceleratorPort:cpu_service()] : nil;
        if (!ours || !mac) return puts("no plug-in"), 2;
        int bad = 0;
        for (int kind = 0; kind < KINDS; kind++) for (int light = 0; light < 2; light++) @autoreleasepool {
            static float x[W * H * 4], y[W * H * 4];
            draw(mac, kind, light, x), draw(ours, kind, light, y);
            float most = 0, low = 1e9, high = -1e9;
            int off = 0;
            for (int i = 0; i < W * H * 4; i++) {
                const float e = fabsf(x[i] - y[i]);
                most = MAX(most, e), off += e > MOST, low = MIN(low, x[i]), high = MAX(high, x[i]);
            }
            const BOOL ok = !off && high - low > 20; // and there is a picture at all
            bad += !ok, printf("%s %s, %s: %d values off by more than %d, at most %.1f\n", ok ? "ok  " : "FAIL", names[kind], light ? "light" : "dark", off, MOST, most);
        }
        printf("cpu_gradients: %s\n", bad ? "FAILED" : "PASSED");
        return bad != 0;
    }
}

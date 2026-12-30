/* SPDX-License-Identifier: MIT */
/* RenderBox (what draws SwiftUI and the app icons) on the plug-in with the simulated GPU, against this Mac's own GPU.
 * renderbox PLUGIN.bundle [FOLDER for pictures that differ] */
#import <AppKit/AppKit.h>
#import <Metal/Metal.h>
#include <dlfcn.h>
#include <objc/message.h>
typedef struct { float r, g, b, a; } Color;
@interface NSObject (RenderBox)
- (id)initWithAcceleratorPort:(mach_port_t)port;
- (id)initWithDevice:(id)d;
- (id)device; - (void)setPixelFormat:(NSUInteger)f; - (void)setSize:(CGSize)s; - (void)setScale:(double)s; - (void)setTexture:(id)t; - (void)finish;
- (void)setErrorHandler:(id)h; - (void)setCompletedHandler:(id)h; - (BOOL)renderDisplayList:(id)l flags:(unsigned)f;
- (void)setPath:(CGPathRef)p;
- (void)setEOFill:(BOOL)eo;
- (void)setImage:(CGImageRef)i transform:(CGAffineTransform)t interpolation:(int)n tintColor:(Color)c flags:(unsigned)f;
- (void)setColor:(Color)c;
- (void)drawShape:(id)s fill:(id)f alpha:(float)a blendMode:(int)m;
- (void)clipShape:(id)s mode:(int)m;
- (void)save; - (void)restore; - (void)beginLayer;
- (void)drawLayerWithAlpha:(float)a blendMode:(int)m;
- (CGContextRef)beginCGContextWithAlpha:(float)a; - (void)endCGContext;
@end
unsigned host_service(void);
static const int W = 128;
static NSData *pixels(id rb, void (^draw)(id)) {
    id<MTLDevice> dev = [rb device];
    MTLTextureDescriptor *t = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:W height:W mipmapped:NO];
    t.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
    t.storageMode = MTLStorageModeShared;
    id<MTLTexture> to = [dev newTextureWithDescriptor:t];
    id list = [objc_getClass("RBDisplayList") new], d = [[objc_getClass("RBDrawable") alloc] initWithDevice:rb];
    draw(list);
    dispatch_semaphore_t done = dispatch_semaphore_create(0);
    __block bool failed = false;
    [d setPixelFormat:MTLPixelFormatRGBA8Unorm]; [d setSize:CGSizeMake(W, W)]; [d setScale:1]; [d setTexture:to];
    [d setErrorHandler:^{ failed = true; }];
    [d setCompletedHandler:^{ dispatch_semaphore_signal(done); }];
    [d renderDisplayList:list flags:0];
    [d finish];
    const bool late = dispatch_semaphore_wait(done, dispatch_time(DISPATCH_TIME_NOW, 10 * NSEC_PER_SEC));
    if (late || failed) printf("  %s\n", late ? "not finished" : "RenderBox reports an error");
    NSMutableData *m = [NSMutableData dataWithLength:W * W * 4];
    [to getBytes:m.mutableBytes bytesPerRow:W * 4 fromRegion:MTLRegionMake2D(0, 0, W, W) mipmapLevel:0];
    [d release], [list release], [to release];
    return failed || late ? nil : m;
}
static void save(NSData *d, NSString *path) {
    unsigned char *p = (unsigned char *)d.bytes;
    NSBitmapImageRep *r = [[NSBitmapImageRep alloc] initWithBitmapDataPlanes:&p pixelsWide:W pixelsHigh:W bitsPerSample:8 samplesPerPixel:4 hasAlpha:YES
        isPlanar:NO colorSpaceName:NSDeviceRGBColorSpace bytesPerRow:W * 4 bitsPerPixel:32];
    [[r representationUsingType:NSBitmapImageFileTypePNG properties:@{}] writeToFile:path atomically:YES];
}
static CGPathRef dots(int n, double r) {
    CGMutablePathRef p = CGPathCreateMutable();
    for (int i = 0; i < n; i++) CGPathAddEllipseInRect(p, NULL, CGRectMake(10 + i % 7 * 16, 10 + i / 7 * 16, 2 * r, 2 * r));
    return p;
}
static id shape(CGPathRef p, BOOL eo) {
    id s = [objc_getClass("RBShape") new];
    [s setPath:p]; [s setEOFill:eo];
    return s;
}
static id color(float r, float g, float b, float a) { id f = [objc_getClass("RBFill") new]; [f setColor:(Color){r, g, b, a}]; return f; }
static id image(CGImageRef i, double at, double size) { id f = [objc_getClass("RBFill") new]; [f setImage:i transform:CGAffineTransformMake(size, 0, 0, size, at, at) interpolation:2 tintColor:(Color){1, 1, 1, 1} flags:0]; return f; }
int main(int argc, char **argv) { setbuf(stdout, NULL); @autoreleasepool {
    setenv("MALUM_G77_APP", "1", 1);
    dlopen("/System/Library/PrivateFrameworks/RenderBox.framework/RenderBox", RTLD_NOW);
    NSBundle *b = [NSBundle bundleWithPath:@(argv[1])];
    NSError *e = nil;
    if (![b loadAndReturnError:&e]) { printf("no plug-in: %s\n", e.description.UTF8String); return 2; }
    id ours = [[b.principalClass alloc] initWithAcceleratorPort:host_service()];
    printf("plug-in device: %s\n", [[ours description] UTF8String]);
    if (!ours) return 2;
    Class D = objc_getClass("RBDevice");
    id mine = [[D alloc] initWithDevice:ours], apple = [[D alloc] initWithDevice:MTLCreateSystemDefaultDevice()];
    CGImageRef photo; { NSMutableData *m = [NSMutableData dataWithLength:64 * 64 * 4]; unsigned char *q = m.mutableBytes;
        for (int i = 0; i < 64 * 64; i++) q[4 * i] = i % 64 * 4, q[4 * i + 1] = i / 64 * 4, q[4 * i + 2] = 128, q[4 * i + 3] = 255;
        CGColorSpaceRef s = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
        CGContextRef c = CGBitmapContextCreate(q, 64, 64, 8, 256, s, kCGImageAlphaPremultipliedLast); photo = CGBitmapContextCreateImage(c); }
    CGPathRef round = CGPathCreateWithRoundedRect(CGRectMake(16, 16, 96, 96), 20, 20, NULL);
    CGMutablePathRef star = CGPathCreateMutable();
    for (int i = 0; i < 5; i++) { double a = i * 4 * M_PI / 5; (i ? CGPathAddLineToPoint : CGPathMoveToPoint)(star, NULL, 64 + 55 * sin(a), 64 - 55 * cos(a)); }
    CGPathCloseSubpath(star);
    NSArray *tests = @[
        @[@"rectangle", ^(id l) { [l drawShape:shape(CGPathCreateWithRect(CGRectMake(20, 20, 60, 40), NULL), NO) fill:color(1, 0, 0, 1) alpha:1 blendMode:0]; }],
        @[@"rounded", ^(id l) { [l drawShape:shape(round, NO) fill:color(0, 0, 1, 1) alpha:1 blendMode:0]; }],
        @[@"star", ^(id l) { [l drawShape:shape(star, NO) fill:color(0, 0, 0, 1) alpha:1 blendMode:0]; }],
        @[@"star even-odd", ^(id l) { [l drawShape:shape(star, YES) fill:color(0, 0, 0, 1) alpha:1 blendMode:0]; }],
        @[@"dot", ^(id l) { [l drawShape:shape(dots(1, 5), NO) fill:color(1, 0, 0, 1) alpha:1 blendMode:0]; }],
        @[@"dots 5", ^(id l) { [l drawShape:shape(dots(5, 5), NO) fill:color(0, 0, 0, 1) alpha:1 blendMode:0]; }],
        @[@"dots 25", ^(id l) { [l drawShape:shape(dots(25, 5), NO) fill:color(0, 0, 0, 1) alpha:1 blendMode:0]; }],
        @[@"dots 49", ^(id l) { [l drawShape:shape(dots(49, 6), NO) fill:color(0, 0, 0, .5) alpha:1 blendMode:0]; }],
        @[@"clip to dots", ^(id l) { [l save]; [l clipShape:shape(dots(25, 6), NO) mode:0]; [l drawShape:shape(round, NO) fill:color(0, 1, 0, 1) alpha:1 blendMode:0]; [l restore]; }],
        @[@"clip to star", ^(id l) { [l save]; [l clipShape:shape(star, NO) mode:0]; [l drawShape:shape(round, NO) fill:color(0, 1, 0, 1) alpha:1 blendMode:0]; [l restore]; }],
        @[@"layer", ^(id l) { [l save]; [l beginLayer]; [l drawShape:shape(dots(25, 6), NO) fill:color(1, 0, 1, 1) alpha:1 blendMode:0]; [l drawShape:shape(round, NO) fill:color(0, 1, 0, .5) alpha:1 blendMode:0]; [l drawLayerWithAlpha:.5 blendMode:0]; [l restore]; }],
        @[@"photo", ^(id l) { CGContextRef c = [l beginCGContextWithAlpha:1]; CGContextDrawImage(c, CGRectMake(16, 16, 96, 96), photo); [l endCGContext]; }],
        @[@"photo in rounded", ^(id l) { [l save]; [l clipShape:shape(round, NO) mode:0]; CGContextRef c = [l beginCGContextWithAlpha:1]; CGContextDrawImage(c, CGRectMake(16, 16, 96, 96), photo); [l endCGContext]; [l restore]; }],
        @[@"image fills rounded", ^(id l) { [l drawShape:shape(round, NO) fill:image(photo, 16, 96) alpha:1 blendMode:0]; }],
        @[@"image fills dots", ^(id l) { [l drawShape:shape(dots(49, 7), NO) fill:image(photo, 0, 128) alpha:1 blendMode:0]; }],
        @[@"photo in dots", ^(id l) { [l save]; [l clipShape:shape(dots(49, 7), NO) mode:0]; CGContextRef c = [l beginCGContextWithAlpha:1]; CGContextDrawImage(c, CGRectMake(0, 0, 128, 128), photo); [l endCGContext]; [l restore]; }],
    ];
    int wrong = 0;
    for (NSArray *t in tests) @autoreleasepool {
        NSData *a = pixels(apple, t[1]), *m = pixels(mine, t[1]);
        const unsigned char *x = a.bytes, *y = m.bytes;
        int worst = 0, off = 0, drawn = 0;
        for (int i = 0; a && m && i < W * W * 4; i++) { const int d = abs(x[i] - y[i]); worst = MAX(worst, d), off += d > 8, drawn += x[i] != 0; }
        const BOOL bad = !a || !m || !drawn || off > 40;
        wrong += bad;
        printf("%s %-18s apple %d ours %d, %d values drawn, %d off by more than 8, worst %d\n", bad ? "FAIL" : "ok  ", [t[0] UTF8String], !!a, !!m, drawn, off, worst);
        if (bad && argc > 2) { NSString *n = [@(argv[2]) stringByAppendingPathComponent:t[0]]; if (a) save(a, [n stringByAppendingString:@"-apple.png"]); if (m) save(m, [n stringByAppendingString:@"-ours.png"]); }
    }
    printf("%s\n", wrong ? "FAILED" : "PASSED: RenderBox draws the same as on this Mac's GPU");
    return wrong != 0;
} }

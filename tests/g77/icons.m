/* SPDX-License-Identifier: MIT */
/* App icons made by macOS's IconServices in this process, on this Mac's GPU and on the plug-in with the simulated one.
 * icons - FOLDER SIZE APP...              keeps this Mac's own in FOLDER
 * icons PLUGIN.bundle FOLDER SIZE APP...  compares the plug-in's with them. Two processes, as IconServices keeps its first device.
 * The pictures are Apple's: keep them private. */
#import <AppKit/AppKit.h>
#import <Metal/Metal.h>
#include <dlfcn.h>
#include <objc/message.h>
#include <objc/runtime.h>
@interface NSObject (Icons)
- (id)initWithAcceleratorPort:(mach_port_t)port;
- (id)initWithDevice:(id)d;
- (id)initWithBundleURL:(NSURL *)u;
- (id)initWithSize:(CGSize)s scale:(double)k;
- (void)setIcon:(id)i;
- (void)setImageDescriptor:(id)d;
- (id)generateImage;
- (CGImageRef)CGImage;
@end
unsigned host_service(void);
unsigned long host_jobs(void);
static id rb_device, mtl_device;
static id shared(id self, SEL _cmd, ...) { return rb_device; }
static id<MTLDevice> my_default(void) { return mtl_device ? [mtl_device retain] : MTLCreateSystemDefaultDevice(); }
__attribute__((used, section("__DATA,__interpose"))) static const struct { const void *mine, *theirs; } take = {(const void *)my_default, (const void *)MTLCreateSystemDefaultDevice};
static BOOL (*old_family)(id, SEL, NSInteger);
static BOOL asked(id self, SEL _cmd, NSInteger f) {
    char n[16]; snprintf(n, sizeof(n), "%ld", (long)f);
    const BOOL y = strstr(getenv("ASKED"), n) ? YES : old_family(self, _cmd, f);
    Dl_info i = {0}; dladdr(__builtin_return_address(0), &i);
    printf("family %ld: %d for %s\n", (long)f, y, i.dli_fname ? strrchr(i.dli_fname, '/') + 1 : "?");
    return y;
}
static void use(id mtl) {
    mtl_device = mtl;
    rb_device = [[objc_getClass("RBDevice") alloc] initWithDevice:mtl];
}
static NSBitmapImageRep *icon(NSString *app, int size) {
    id i = [[objc_getClass("ISBundleIcon") alloc] initWithBundleURL:[NSURL fileURLWithPath:app]];
    id r = [objc_getClass("ISGenerationRequest") new];
    [r setIcon:i];
    [r setImageDescriptor:[[objc_getClass("ISImageDescriptor") alloc] initWithSize:CGSizeMake(size, size) scale:1]];
    CGImageRef g = [[r generateImage] CGImage];
    if (!g) return nil;
    NSBitmapImageRep *b = [[NSBitmapImageRep alloc] initWithBitmapDataPlanes:NULL pixelsWide:size pixelsHigh:size bitsPerSample:8 samplesPerPixel:4 hasAlpha:YES
        isPlanar:NO colorSpaceName:NSDeviceRGBColorSpace bytesPerRow:size * 4 bitsPerPixel:32];
    CGColorSpaceRef s = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
    CGContextRef c = CGBitmapContextCreate(b.bitmapData, size, size, 8, size * 4, s, kCGImageAlphaPremultipliedLast);
    CGContextDrawImage(c, CGRectMake(0, 0, size, size), g);
    CGContextRelease(c); CGColorSpaceRelease(s);
    return b;
}
int main(int argc, char **argv) { setbuf(stdout, NULL); @autoreleasepool {
    if (argc < 5) return 2;
    setenv("MALUM_G77_APP", "1", 1);
    dlopen("/System/Library/PrivateFrameworks/RenderBox.framework/RenderBox", RTLD_NOW);
    dlopen("/System/Library/PrivateFrameworks/IconServices.framework/IconServices", RTLD_NOW);
    id ours = nil;
    if (strcmp(argv[1], "-")) {
        NSBundle *b = [NSBundle bundleWithPath:@(argv[1])];
        if (![b load] || !(ours = [[b.principalClass alloc] initWithAcceleratorPort:host_service()])) { printf("no plug-in\n"); return 2; }
    }
    if (getenv("ASKED")) { /* which families are asked for, and by whom; ASKED=3002,5001 answers yes to these */
        Class c = object_getClass(ours ? ours : MTLCreateSystemDefaultDevice());
        Method m = class_getInstanceMethod(c, @selector(supportsFamily:));
        old_family = (void *)method_setImplementation(m, (IMP)asked);
    }
    use(ours ? ours : MTLCreateSystemDefaultDevice());
    Class meta = object_getClass(objc_getClass("RBDevice"));
    for (NSString *n in @[@"sharedDefaultDevice", @"sharedDevice:", @"currentDevice", @"sharedDeviceForDisplay:", @"sharedLowPowerDevice"]) {
        Method m = class_getInstanceMethod(meta, NSSelectorFromString(n));
        if (m) method_setImplementation(m, (IMP)shared);
    }
    const int size = atoi(argv[3]);
    int wrong = 0;
    for (int i = 4; i < argc; i++) @autoreleasepool {
        NSString *app = @(argv[i]), *to = [@(argv[2]) stringByAppendingPathComponent:app.lastPathComponent.stringByDeletingPathExtension];
        const unsigned long before = host_jobs();
        NSBitmapImageRep *m = icon(app, size);
        const unsigned long jobs = host_jobs() - before;
        NSData *png = [m representationUsingType:NSBitmapImageFileTypePNG properties:@{}];
        if (!ours) { [[NSData dataWithBytes:m.bitmapData length:m ? size * size * 4 : 0] writeToFile:[to stringByAppendingString:@"-apple.raw"] atomically:YES]; [png writeToFile:[to stringByAppendingString:@"-apple.png"] atomically:YES]; wrong += !m; continue; }
        NSData *a = [NSData dataWithContentsOfFile:[to stringByAppendingString:@"-apple.raw"]];
        const unsigned char *x = a.bytes, *y = m.bitmapData;
        int off = 0, worst = 0, drawn = 0;
        for (int k = 0; y && a.length == size * size * 4 && k < size * size * 4; k++) { const int d = abs(x[k] - y[k]); worst = MAX(worst, d), off += d > 8, drawn += x[k] != 0; }
        const BOOL bad = !m || !drawn || !jobs || off > size * size / 100;
        wrong += bad;
        printf("%s %-24s %lu jobs, %d values, %d off by more than 8, worst %d\n", bad ? "FAIL" : "ok  ", app.lastPathComponent.UTF8String, jobs, drawn, off, worst);
        [png writeToFile:[to stringByAppendingString:@"-ours.png"] atomically:YES];
    }
    printf("%s\n", wrong ? "FAILED" : ours ? "PASSED: the icons are this Mac's" : "kept");
    return wrong != 0;
} }

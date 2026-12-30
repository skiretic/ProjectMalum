/* SPDX-License-Identifier: MIT */
/* Core Image on this Mac's GPU and on the plug-in with the simulated one: coreimage PLUGIN.bundle. The chain is that of
 * MapKit's gradients (blur, gradient mask, blend); Maps ends itself when it comes back without a picture. */
#import <CoreImage/CoreImage.h>
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
@interface NSObject (Device)
- (id)initWithAcceleratorPort:(mach_port_t)port;
@end
unsigned host_service(void);
unsigned long host_jobs(void);
enum { W = 200, H = 300 };
static CIImage *chain(int n) {
    CGColorSpaceRef cs = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
    CGContextRef g = CGBitmapContextCreate(NULL, W, H, 8, 0, cs, kCGImageAlphaPremultipliedLast);
    CGContextSetRGBFillColor(g, .8, .3, .1, 1), CGContextFillRect(g, CGRectMake(0, 0, W, H));
    CGContextSetRGBFillColor(g, .1, .3, .8, 1), CGContextFillRect(g, CGRectMake(40, 40, 90, 200));
    CIImage *i = [CIImage imageWithCGImage:CGBitmapContextCreateImage(g)];
    CIImage *blur = [[i imageByClampingToExtent] imageByApplyingGaussianBlurWithSigma:20];
    CIFilter *l = [CIFilter filterWithName:@"CILinearGradient"];
    [l setValue:[CIVector vectorWithX:0 Y:H] forKey:@"inputPoint0"], [l setValue:[CIVector vectorWithX:0 Y:0] forKey:@"inputPoint1"];
    CIFilter *m = [CIFilter filterWithName:@"CIBlendWithMask"];
    [m setValue:i forKey:@"inputImage"], [m setValue:blur forKey:@"inputBackgroundImage"], [m setValue:l.outputImage forKey:@"inputMaskImage"];
    CIFilter *c = [CIFilter filterWithName:@"CIColorControls"];
    [c setValue:m.outputImage forKey:@"inputImage"], [c setValue:@1.4 forKey:@"inputSaturation"];
    CIImage *all[] = {i, blur, l.outputImage, m.outputImage, c.outputImage};
    return all[n];
}
static bool draw(id<MTLDevice> d, CIImage *i, uint8_t *to) {
    CIContext *c = [CIContext contextWithMTLDevice:d options:@{kCIContextWorkingColorSpace : NSNull.null}];
    CGImageRef r = [c createCGImage:i fromRect:CGRectMake(0, 0, W, H)];
    if (!r) return false;
    CGContextRef g = CGBitmapContextCreate(to, W, H, 8, W * 4, CGImageGetColorSpace(r), kCGImageAlphaPremultipliedLast);
    if (!g) return false;
    CGContextDrawImage(g, CGRectMake(0, 0, W, H), r), CGContextRelease(g), CGImageRelease(r);
    return true;
}
int main(int argc, char **argv) {
    setvbuf(stdout, NULL, _IOLBF, 0), setenv("MALUM_G77_APP", "1", 1);
    @autoreleasepool {
        NSBundle *b = argc > 1 ? [NSBundle bundleWithPath:@(argv[1])] : nil;
        id ours = [b load] ? [[b.principalClass alloc] initWithAcceleratorPort:host_service()] : nil;
        if (!ours) return printf("no plug-in\n"), 2;
        const char *names[] = {"picture", "blur", "gradient", "blend", "colour"};
        static uint8_t x[W * H * 4], y[W * H * 4];
        int bad = 0;
        for (int n = 0; n < 5; n++) {
            memset(x, 0, sizeof(x)), memset(y, 0, sizeof(y));
            const unsigned long before = host_jobs();
            const bool a = draw(MTLCreateSystemDefaultDevice(), chain(n), x), o = draw(ours, chain(n), y);
            unsigned most = 0, off = 0;
            for (int i = 0; i < W * H * 4; i++) { const unsigned d = abs(x[i] - y[i]); most = d > most ? d : most, off += d > 2; }
            const bool good = a && o && !off && (!n || host_jobs() > before); /* the plain picture needs no GPU */
            bad += !good;
            printf("%s: this Mac %s, ours %s, %lu jobs, %u values off by more than 2, at most %u%s\n", names[n], a ? "yes" : "NIL", o ? "yes" : "NIL", host_jobs() - before, off, most, good ? "" : "  WRONG");
        }
        printf("Core Image: %s\n", bad ? "FAILED" : "PASSED");
        return bad != 0;
    }
}

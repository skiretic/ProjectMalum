// SPDX-License-Identifier: MIT
/* Core Image in a program that gets no Metal device: PLUGIN=MalumCpuMetal.bundle no_gpu. The pictures are those that MapKit
 * paints behind its collections: a blur, a gradient as mask, blended. Maps ends itself when it gets none.
 * no_gpu reference FOLDER, on a Mac with its GPU and without the library: draws what they are compared with.
 * clang -dynamiclib -framework Foundation -framework Metal -install_name @rpath/libnogpu.dylib -o libnogpu.dylib \
 *     tests/g77/no_gpu_shim.m
 * clang -fno-objc-arc -o no_gpu tests/g77/no_gpu.m -framework CoreGraphics -framework CoreImage -framework Foundation \
 *     -framework Metal
 * ./no_gpu reference . && PLUGIN=MalumCpuMetal.bundle DYLD_INSERT_LIBRARIES=libnogpu.dylib ./no_gpu check . */
#import <CoreImage/CoreImage.h>
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
enum { W = 200, H = 300, KINDS = 5, MOST = 4 };
static const char *names[KINDS] = {"picture", "blur", "gradient", "masked", "colors"};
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
int main(int argc, char **argv) {
    setvbuf(stdout, NULL, _IOLBF, 0);
    if (argc < 3) return puts("no_gpu reference FOLDER | check FOLDER"), 2;
    const BOOL save = !strcmp(argv[1], "reference");
    @autoreleasepool {
        /* the first question for a device comes from Core Image itself, as in a program that uses nothing else */
        CIContext *first = [CIContext contextWithOptions:@{kCIContextWorkingColorSpace : NSNull.null}], *second = [CIContext context];
        id<MTLDevice> d = MTLCreateSystemDefaultDevice();
        if (save != (d != nil)) return printf("%s\n", save ? "no GPU for the reference" : "there is a GPU"), 2;
        if (!first || !second) return printf("no_gpu: no context (first %d, second %d) FAILED\n", first != nil, second != nil), 1;
        int bad = 0;
        for (int n = 0; n < KINDS; n++) {
            static uint8_t x[W * H * 4], y[W * H * 4];
            CGImageRef r = [first createCGImage:chain(n) fromRect:CGRectMake(0, 0, W, H)];
            CGContextRef c = CGBitmapContextCreate(x, W, H, 8, W * 4, CGColorSpaceCreateWithName(kCGColorSpaceSRGB), kCGImageAlphaPremultipliedLast);
            memset(x, 0, sizeof(x));
            if (r) CGContextDrawImage(c, CGRectMake(0, 0, W, H), r);
            char path[1024];
            snprintf(path, sizeof(path), "%s/no_gpu-%d.raw", argv[2], n);
            FILE *f = fopen(path, save ? "wb" : "rb");
            if (!f || (save ? fwrite(x, 1, sizeof(x), f) : fread(y, 1, sizeof(y), f)) != sizeof(x)) return printf("%s: no file\n", path), 2;
            fclose(f);
            if (save) continue;
            int off = 0, most = 0;
            for (int i = 0; i < W * H * 4; i++) off += abs(x[i] - y[i]) > MOST, most = MAX(most, abs(x[i] - y[i]));
            bad += !r || off;
            printf("%s %s: %s, %d values off by more than %d, at most %d\n", r && !off ? "ok  " : "FAIL", names[n], r ? "a picture" : "NO PICTURE", off, MOST, most);
        }
        if (!save) printf("no_gpu: %s\n", bad ? "FAILED" : "PASSED");
        return bad != 0;
    }
}

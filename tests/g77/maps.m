/* SPDX-License-Identifier: MIT */
/* A map drawn by MapKit (VectorKit, the renderer of Maps) without a window: maps PLUGIN.bundle|- OUT.rgba. With "-" this Mac's GPU draws it. */
#import <MapKit/MapKit.h>
#import <Metal/Metal.h>
#include <IOKit/IOKitLib.h>
#include <stdio.h>
extern id<MTLDevice> our_device;
extern io_service_t host_service(void);
extern unsigned long host_jobs(void);
@interface NSObject (PlugIn)
- (id)initWithAcceleratorPort:(io_service_t)port;
@end

/* a pass with a size and no attachments: its fragments write to a buffer */
static bool size_only(id<MTLDevice> d) {
    NSError *e = nil;
    id<MTLLibrary> l = [MTLCreateSystemDefaultDevice() newLibraryWithSource:@"#include <metal_stdlib>\nusing namespace metal;\n"
        "vertex float4 v(uint i [[vertex_id]]) { return float4(i == 1 ? 3 : -1, i == 2 ? 3 : -1, 0, 1); }\n"
        "fragment void f(float4 p [[position]], device uint *o [[buffer(0)]]) { o[uint(p.y) * 64 + uint(p.x)] = 7; }" options:nil error:&e];
    if (!l) return printf("size only: %s\n", e.description.UTF8String), false;
    MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
    pd.vertexFunction = [l newFunctionWithName:@"v"], pd.fragmentFunction = [l newFunctionWithName:@"f"];
    id<MTLRenderPipelineState> p = [d newRenderPipelineStateWithDescriptor:pd error:&e];
    if (!p) return printf("size only: %s\n", e.description.UTF8String), false;
    id<MTLBuffer> b = [d newBufferWithLength:64 * 64 * 4 options:0];
    MTLRenderPassDescriptor *r = [MTLRenderPassDescriptor new];
    r.renderTargetWidth = r.renderTargetHeight = 64, r.defaultRasterSampleCount = 1;
    id<MTLCommandBuffer> c = [[d newCommandQueue] commandBuffer];
    id<MTLRenderCommandEncoder> n = [c renderCommandEncoderWithDescriptor:r];
    [n setRenderPipelineState:p], [n setFragmentBuffer:b offset:0 atIndex:0], [n drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3], [n endEncoding];
    [c commit], [c waitUntilCompleted];
    int hit = 0;
    for (int i = 0; i < 64 * 64; i++) hit += ((uint32_t *)b.contents)[i] == 7;
    printf("size only: %d of 4096 pixels, %s\n", hit, c.error ? c.error.description.UTF8String : "no error");
    return hit == 4096 && !c.error;
}

int main(int argc, char **argv) {
    if (argc < 3) return printf("maps PLUGIN.bundle|- OUT.rgba\n"), 2;
    @autoreleasepool {
        id<MTLDevice> d = MTLCreateSystemDefaultDevice();
        if (*argv[1] != '-') {
            NSBundle *b = [NSBundle bundleWithPath:@(argv[1])];
            d = [b load] ? [[b.principalClass alloc] initWithAcceleratorPort:host_service()] : nil;
            if (!d) return printf("no plug-in\n"), 2;
        }
        const bool ok = size_only(d);
        if (*argv[1] != '-') our_device = d;
        MKMapSnapshotOptions *o = [MKMapSnapshotOptions new];
        const double span = getenv("SPAN") ? atof(getenv("SPAN")) : 1500; // metres
        o.region = MKCoordinateRegionMakeWithDistance(CLLocationCoordinate2DMake(48.8584, 2.2945), span, span); // the Eiffel Tower
        if (getenv("REAL")) // as the Maps application: with heights
            o.preferredConfiguration = [[MKStandardMapConfiguration alloc] initWithElevationStyle:MKMapElevationStyleRealistic];
        if (getenv("SAT")) o.preferredConfiguration = [[MKImageryMapConfiguration alloc] initWithElevationStyle:MKMapElevationStyleRealistic];
        const double side = getenv("SIDE") ? atof(getenv("SIDE")) : 512;
        o.size = NSMakeSize(side, side);
        __block int done = 0;
        MKMapSnapshotter *s = [[MKMapSnapshotter alloc] initWithOptions:o];
        [s startWithCompletionHandler:^(MKMapSnapshot *m, NSError *e) {
            if (!m) { printf("map: %s\n", e.description.UTF8String); done = 2; return; }
            CGImageRef i = [m.image CGImageForProposedRect:NULL context:nil hints:nil];
            const size_t w = CGImageGetWidth(i), h = CGImageGetHeight(i);
            uint8_t *t = calloc(h, w * 4);
            CGContextRef c = CGBitmapContextCreate(t, w, h, 8, w * 4, CGColorSpaceCreateDeviceRGB(), kCGImageAlphaPremultipliedLast);
            CGContextDrawImage(c, CGRectMake(0, 0, w, h), i);
            FILE *f = fopen(argv[2], "wb"); fwrite(t, w * 4, h, f), fclose(f);
            printf("map: %zux%zu\n", w, h), done = 1;
        }];
        NSDate *end = [NSDate dateWithTimeIntervalSinceNow:240];
        while (!done && end.timeIntervalSinceNow > 0) [[NSRunLoop currentRunLoop] runMode:NSDefaultRunLoopMode beforeDate:[NSDate dateWithTimeIntervalSinceNow:.1]];
        printf("%s, %lu jobs\n", done == 1 ? "drawn" : done ? "FAILED" : "FAILED: no answer in 240 s", host_jobs());
        return done != 1 || !ok;
    }
}

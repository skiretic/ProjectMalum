// surface_imports PLUGIN.bundle [ROUNDS]: a surface's texture gets its place in the GPU's addresses when the first pass or view needs
// it. Several threads need a new one at the same time here. The kernel must have given out one place for each texture, and have all of
// them back at the end, also those of buffers over a surface. Built by drivers/experimental/mali-g77/metal/build.sh host; tests/g77/iokit_host.cpp is the kernel.
// SPDX-License-Identifier: Apache-2.0
#import <Foundation/Foundation.h>
#import <IOSurface/IOSurface.h>
#import <Metal/Metal.h>
#include <dispatch/dispatch.h>
#include <stdlib.h>
extern unsigned host_service(void);
extern void host_live(uint64_t *bytes, unsigned *buffers);
@interface NSObject (Plugin)
- (id)initWithAcceleratorPort:(unsigned)port;
@end
@protocol Surfaces
- (id)newBufferWithIOSurface:(IOSurfaceRef)s;
@end
enum { THREADS = 6 };

static unsigned live(void) {
    uint64_t bytes;
    unsigned buffers;
    host_live(&bytes, &buffers);
    return buffers;
}

int main(int argc, char **argv) {
    setenv("MALUM_G77_APP", "1", 0);
    const int rounds = argc > 2 ? atoi(argv[2]) : 400;
    unsigned before = 0, twice = 0;
    NSBundle *b = argc > 1 ? [NSBundle bundleWithPath:@(argv[1])] : nil;
    id<MTLDevice> d = [b load] ? [[b.principalClass alloc] initWithAcceleratorPort:host_service()] : nil;
    if (!d) return puts("no plug-in"), 2;
    IOSurfaceRef s = IOSurfaceCreate((CFDictionaryRef) @{@"IOSurfaceWidth" : @64, @"IOSurfaceHeight" : @64, @"IOSurfaceBytesPerElement" : @4, @"IOSurfacePixelFormat" : @(0x42475241)});
    MTLTextureDescriptor *t = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm width:64 height:64 mipmapped:NO];
    t.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead | MTLTextureUsagePixelFormatView;
    before = live();
    for (int i = 0; i < rounds; i++) {
        @autoreleasepool {
            id<MTLTexture> x = [d newTextureWithDescriptor:t iosurface:s plane:0];
            const unsigned had = live();
            dispatch_apply(THREADS, dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^(size_t k) {
                [[x newTextureViewWithPixelFormat:MTLPixelFormatRGBA8Unorm] release];
            });
            const unsigned got = live() - had;
            twice += got != 1;
            [x release];
        }
    }
    for (int i = 0; i < rounds; i++) [[(NSObject<Surfaces> *)d newBufferWithIOSurface:s] release];
    const int kept = (int)(live() - before);
    printf("surface_imports: %d textures, each used by %d threads at once: %u with more than one place, %d places kept: %s\n", rounds, THREADS, twice, kept, twice || kept ? "FAILED" : "PASSED");
    return twice || kept;
}

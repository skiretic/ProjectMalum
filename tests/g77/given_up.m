/* SPDX-License-Identifier: MIT */
/* Who gets a Metal device once the driver has given the GPU up: given_up PLUGIN.bundle [SCENE]. Each scene is a program of its own.
 * A new program gets none, as in a start without a GPU, and Core Image is told to use the CPU. A pause after a few failed jobs ends by itself,
 * so it must not take the device away. A program that runs already hears of each command buffer that failed, and stops asking the driver.
 * WindowServer always gets its device: the plug-in draws the desktop with the CPU then, in the GPU's memory. */
#import <CoreImage/CoreImage.h>
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include <dlfcn.h>
#include <mach/mach.h>
#include <objc/runtime.h>
#include <stdlib.h>
mach_port_t host_service(void);
unsigned long host_jobs(void), host_refused(void);
void host_spoil(unsigned which), host_give_up(void);
@interface NSObject (Plugin)
- (id)initWithAcceleratorPort:(mach_port_t)port;
@end
enum { S = 64, SCENES = 5, SENT = 40 };
static const char *names[SCENES] = {"a GPU that works", "a pause after failed jobs", "a new program, given up", "a program that runs already", "WindowServer, given up"};
static NSBundle *plugin;
static id<MTLDevice> device(void) { return [[plugin.principalClass alloc] initWithAcceleratorPort:host_service()]; }

/* a pass that only clears; its command buffer has ended */
static id<MTLCommandBuffer> clear(id<MTLCommandQueue> q, id<MTLTexture> t) {
    MTLRenderPassDescriptor *r = [MTLRenderPassDescriptor renderPassDescriptor];
    r.colorAttachments[0].texture = t, r.colorAttachments[0].loadAction = MTLLoadActionClear, r.colorAttachments[0].storeAction = MTLStoreActionStore, r.colorAttachments[0].clearColor = MTLClearColorMake(0, 1, 0, 1);
    id<MTLCommandBuffer> b = [q commandBuffer];
    [[b renderCommandEncoderWithDescriptor:r] endEncoding], [b commit], [b waitUntilCompleted];
    return b;
}
static bool failed(id<MTLCommandBuffer> b) { return b.status == MTLCommandBufferStatusError && b.error; }
static bool core_image_on_cpu(void) {
    Dl_info i = {0};
    Method m = class_getClassMethod([CIContext class], NSSelectorFromString(@"internalGLContextWithOptions:"));
    return m && dladdr((const void *)method_getImplementation(m), &i) && i.dli_fname && strstr(i.dli_fname, "MalumG77Metal");
}
#define NEED(x) do { if (!(x)) return printf("%s: not so: %s\n", names[scene], #x), 1; } while (0)
static int one(int scene) {
    if (scene == 4) setprogname("WindowServer");
    if (scene == 2 || scene == 4) host_give_up();
    id<MTLDevice> d = device();
    if (scene == 2) {
        NEED(!d);
        NEED(core_image_on_cpu());
        return 0;
    }
    NEED(d);
    if (scene == 4) return 0;
    MTLTextureDescriptor *e = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:S height:S mipmapped:NO];
    e.usage = MTLTextureUsageRenderTarget, e.storageMode = MTLStorageModeShared;
    id<MTLCommandQueue> q = [d newCommandQueue];
    id<MTLTexture> t = [d newTextureWithDescriptor:e];
    NEED(clear(q, t).status == MTLCommandBufferStatusCompleted);
    if (scene == 0) return 0;
    if (scene == 1) {
        for (int i = 0; i < 4; i++) {
            host_spoil(0);
            NEED(failed(clear(q, t)));
        }
        host_spoil(~0u);
        const unsigned long jobs = host_jobs();
        NEED(failed(clear(q, t)) && host_jobs() == jobs); /* that is the pause */
        NEED(device());
        return 0;
    }
    host_give_up();
    for (int i = 0; i < SENT; i++) NEED(failed(clear(q, t)));
    printf("%s: %d command buffers failed, the driver was asked %lu times\n", names[scene], SENT, host_refused());
    NEED(host_refused() == 1);
    NEED(!device());
    return 0;
}
int main(int argc, char **argv) {
    setvbuf(stdout, NULL, _IOLBF, 0), setenv("MALUM_G77_APP", "1", 0);
    if (argc < 2) return 2;
    @autoreleasepool {
        if (argc > 2) {
            plugin = [NSBundle bundleWithPath:@(argv[1])];
            return [plugin load] ? one(atoi(argv[2])) : 2;
        }
        int bad = 0;
        for (int s = 0; s < SCENES; s++) {
            NSTask *t = [NSTask new];
            t.executableURL = [NSURL fileURLWithPath:@(argv[0])], t.arguments = @[ @(argv[1]), @(s).stringValue ];
            [t launchAndReturnError:NULL], [t waitUntilExit];
            const int r = t.terminationReason == NSTaskTerminationReasonExit ? t.terminationStatus : 99;
            printf("%s %s%s\n", r ? "FAIL" : "ok  ", names[s], r == 99 ? ": it crashed" : r == 2 ? ": no plug-in" : "");
            bad += r != 0;
        }
        printf("given_up: %s, %d of %d scenes right\n", bad ? "FAILED" : "PASSED", SCENES - bad, SCENES);
        return bad != 0;
    }
}

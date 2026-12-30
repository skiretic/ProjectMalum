/* SPDX-License-Identifier: MIT */
/* recorded: work that is recorded while it is encoded and runs at the commit, where that could go wrong: signals and waits in
 * one command buffer and over two, a wait for a value that comes after the commit, a parallel encoder, a command buffer that is
 * never committed, all bindings by array, a kernel, and what the processor writes last. Then: is everything let go afterwards?
 *   recorded PLUGIN.bundle|-     "-": this Mac's GPU */
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include <mach/mach.h>
#include <objc/runtime.h>
#ifdef DEVICE
#include <IOKit/IOKitLib.h>
static mach_port_t host_service(void) { return IOServiceGetMatchingService(0, IOServiceMatching("IOAccelerator")); }
#else
mach_port_t host_service(void);
#endif
@interface NSObject (Plugin)
- (id)initWithAcceleratorPort:(mach_port_t)port;
@end
static NSString *const src = @"#include <metal_stdlib>\nusing namespace metal; struct V{float4 p[[position]];};\n"
    "vertex V vs(uint i[[vertex_id]], constant float4 *r[[buffer(0)]]){V o;o.p=float4(i&1?r->z:r->x,i&2?r->w:r->y,0,1);return o;}\n"
    "fragment float4 fs(V v[[stage_in]], constant float4 *c[[buffer(0)]]){return *c;}\n"
    "fragment float4 pick(V v[[stage_in]], texture2d<float> a[[texture(0)]], texture2d<float> b[[texture(1)]], sampler s[[sampler(0)]]){return a.sample(s,.5)+b.sample(s,.5);}\n"
    "kernel void add(device uint *a[[buffer(0)]], constant uint &n[[buffer(1)]], uint i[[thread_position_in_grid]]){a[i]=a[i]*3+n;}";
static id<MTLDevice> d; static id<MTLCommandQueue> q; static id<MTLRenderPipelineState> fill, pick; static id<MTLComputePipelineState> add;
static int bad;
static id<MTLTexture> target(void) {
    MTLTextureDescriptor *t = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:16 height:16 mipmapped:NO];
    t.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead; t.storageMode = MTLStorageModeShared;
    id<MTLTexture> x = [[d newTextureWithDescriptor:t] autorelease]; uint32_t zero[256] = {0};
    [x replaceRegion:MTLRegionMake2D(0, 0, 16, 16) mipmapLevel:0 withBytes:zero bytesPerRow:64]; return x;
}
static uint32_t pixel(id<MTLTexture> t, int x, int y) { uint32_t p; [t getBytes:&p bytesPerRow:4 fromRegion:MTLRegionMake2D(x, y, 1, 1) mipmapLevel:0]; return p; }
static MTLRenderPassDescriptor *pass(id<MTLTexture> t, int load) {
    MTLRenderPassDescriptor *p = [MTLRenderPassDescriptor renderPassDescriptor]; p.colorAttachments[0].texture = t;
    p.colorAttachments[0].loadAction = load ? MTLLoadActionLoad : MTLLoadActionClear; p.colorAttachments[0].storeAction = MTLStoreActionStore; return p;
}
static void box(id<MTLRenderCommandEncoder> e, float x, float z, int r, int g, int b) {
    const float at[4] = {x, -1, z, 1}, c[4] = {r / 255.f, g / 255.f, b / 255.f, 1};
    [e setRenderPipelineState:fill]; [e setVertexBytes:at length:16 atIndex:0]; [e setFragmentBytes:c length:16 atIndex:0];
    [e drawPrimitives:MTLPrimitiveTypeTriangleStrip vertexStart:0 vertexCount:4];
}
static void draw(id<MTLCommandBuffer> cb, id<MTLTexture> t, int load, float x, float z, int r) {
    id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:pass(t, load)]; box(e, x, z, r, 0, 0); [e endEncoding];
}
static void copy(id<MTLCommandBuffer> cb, id<MTLBuffer> a, id<MTLBuffer> b) {
    id<MTLBlitCommandEncoder> e = [cb blitCommandEncoder]; [e copyFromBuffer:a sourceOffset:0 toBuffer:b destinationOffset:0 size:64]; [e endEncoding];
}
static void check(const char *what, uint64_t is, uint64_t want) { const int ok = is == want; bad += !ok; printf("%s %s: %llx, want %llx\n", ok ? "ok  " : "FAIL", what, is, want); }
static int over(id<MTLCommandBuffer> cb) { for (int i = 0; i < 3000 && cb.status < MTLCommandBufferStatusCompleted; i++) usleep(1000); if (cb.error) printf("     %s\n", cb.error.localizedDescription.UTF8String); return (int)cb.status; }
/* Command buffers that use a buffer of their own through frequent and rare calls; how many of those buffers outlive them. */
static _Atomic int g_alive;
@interface Life : NSObject
@end
@implementation Life
- (id)init { g_alive++; return [super init]; }
- (void)dealloc { g_alive--; [super dealloc]; }
@end
static id<MTLBuffer> counted(void) {
    static const char key; id<MTLBuffer> b = [[d newBufferWithLength:256 options:0] autorelease];
    objc_setAssociatedObject(b, &key, [[Life new] autorelease], OBJC_ASSOCIATION_RETAIN); return b;
}
static void lives(const char *what, int kind) {
    const int before = g_alive;
    for (int i = 0; i < 100; i++) @autoreleasepool {
        id<MTLBuffer> b = counted(), o = counted(); id<MTLTexture> t = target(); id<MTLCommandBuffer> x = [q commandBuffer]; const NSUInteger at[1] = {0};
        if (kind == 0) { id<MTLRenderCommandEncoder> e = [x renderCommandEncoderWithDescriptor:pass(t, 0)]; box(e, -1, 1, 9, 0, 0); [e setVertexBuffer:b offset:0 atIndex:1]; [e endEncoding]; }
        if (kind == 1) { id<MTLRenderCommandEncoder> e = [x renderCommandEncoderWithDescriptor:pass(t, 0)]; [e pushDebugGroup:@"rare"]; [e setVertexBuffers:&b offsets:at withRange:NSMakeRange(1, 1)]; box(e, -1, 1, 9, 0, 0); [e popDebugGroup]; [e endEncoding]; }
        if (kind == 2) copy(x, b, o);
        if (kind == 3) { id<MTLComputeCommandEncoder> e = [x computeCommandEncoder]; const uint32_t n = 1; [e setComputePipelineState:add]; [e setBuffers:&b offsets:at withRange:NSMakeRange(0, 1)]; [e setBytes:&n length:4 atIndex:1]; [e dispatchThreads:MTLSizeMake(8, 1, 1) threadsPerThreadgroup:MTLSizeMake(8, 1, 1)]; [e endEncoding]; }
        if (kind == 4) { id<MTLParallelRenderCommandEncoder> pe = [x parallelRenderCommandEncoderWithDescriptor:pass(t, 0)]; id<MTLRenderCommandEncoder> e = [pe renderCommandEncoder]; [e setVertexBuffers:&b offsets:at withRange:NSMakeRange(1, 1)]; box(e, -1, 1, 9, 0, 0); [e endEncoding]; [pe endEncoding]; }
        if (kind != 5) [x commit], [x waitUntilCompleted];
        else { id<MTLBlitCommandEncoder> e = [x blitCommandEncoder]; [e pushDebugGroup:@"rare"]; [e copyFromBuffer:b sourceOffset:0 toBuffer:o destinationOffset:0 size:64]; [e popDebugGroup]; [e endEncoding]; }
    }
    for (int i = 0; i < 1000 && g_alive > before + 4; i++) usleep(1000);
    const int left = g_alive - before, ok = left <= 4; bad += !ok; printf("%s let go, %s: %d of 200 buffers are left\n", ok ? "ok  " : "FAIL", what, left);
}
int main(int c, char **v) { @autoreleasepool {
    alarm(60); setvbuf(stdout, NULL, _IOLBF, 0);
    if (c > 1 && v[1][0] != '-') { NSBundle *b = [NSBundle bundleWithPath:@(v[1])]; if (![b load]) return 2; d = [[[b principalClass] alloc] initWithAcceleratorPort:host_service()]; }
    else d = MTLCreateSystemDefaultDevice();
    if (!d) { puts("no device"); return 2; }
    NSError *err = nil; id<MTLLibrary> l = [d newLibraryWithSource:src options:nil error:&err]; if (!l) { printf("no library: %s\n", err.localizedDescription.UTF8String); return 2; }
    MTLRenderPipelineDescriptor *p = [[MTLRenderPipelineDescriptor new] autorelease]; p.vertexFunction = [l newFunctionWithName:@"vs"]; p.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
    p.fragmentFunction = [l newFunctionWithName:@"fs"]; fill = [d newRenderPipelineStateWithDescriptor:p error:&err]; p.fragmentFunction = [l newFunctionWithName:@"pick"]; pick = [d newRenderPipelineStateWithDescriptor:p error:&err];
    add = [d newComputePipelineStateWithFunction:[l newFunctionWithName:@"add"] error:&err]; if (!fill || !pick || !add) { puts("no pipeline"); return 2; }
    q = [d newCommandQueue];
    id<MTLBuffer> a = [d newBufferWithLength:64 options:0], b = [d newBufferWithLength:64 options:0], k = [d newBufferWithLength:64 options:0]; uint32_t *pa = a.contents, *pb = b.contents, *pk = k.contents;
    for (int round = 0; round < 20 && !bad; round++) @autoreleasepool {
        id<MTLSharedEvent> e = [[d newSharedEvent] autorelease]; id<MTLCommandBuffer> x, y;
        /* a signal, and a wait for it in the same command buffer */
        id<MTLTexture> t = target(); x = [q commandBuffer]; draw(x, t, 0, -1, 1, 10); [x encodeSignalEvent:e value:1]; [x encodeWaitForEvent:e value:1]; draw(x, t, 1, 0, 1, 20);
        check("no signal before the commit", e.signaledValue, 0); [x commit]; check("own signal, status", over(x), 4); check("own signal, left", pixel(t, 2, 8), 0xff00000a); check("own signal, right", pixel(t, 12, 8), 0xff000014);
        /* a wait for a value that the processor signals later; bytes written before the commit; a second command buffer behind it */
        t = target(); pa[0] = 1; pb[0] = pk[0] = 0; x = [q commandBuffer]; copy(x, a, b); [x encodeWaitForEvent:e value:5]; copy(x, b, k); draw(x, t, 0, -1, 1, 30); [x encodeSignalEvent:e value:6];
        y = [q commandBuffer]; draw(y, t, 1, 0, 1, 40); pa[0] = 0x77 + round; [x commit]; [y commit]; usleep(3000);
        check("waits, the later one too", x.status < 4 && y.status < 4, 1); check("not signaled yet", e.signaledValue < 6, 1); e.signaledValue = 5;
        check("late wait, status", over(x), 4); check("the one behind it, status", over(y), 4); check("late wait, signaled", e.signaledValue, 6); check("late wait, copied twice", pk[0], 0x77 + round);
        check("late wait, left", pixel(t, 2, 8), 0xff00001e); check("behind it, right", pixel(t, 12, 8), 0xff000028);
        /* thrown away */
        t = target(); @autoreleasepool { x = [q commandBuffer]; draw(x, t, 0, -1, 1, 50); } x = [q commandBuffer]; [x commit]; over(x); check("never committed", pixel(t, 8, 8), 0);
        /* parallel: in order, each with fresh state */
        t = target(); x = [q commandBuffer]; id<MTLParallelRenderCommandEncoder> pe = [x parallelRenderCommandEncoderWithDescriptor:pass(t, 0)]; id<MTLRenderCommandEncoder> r[3]; for (int i = 0; i < 3; i++) r[i] = [pe renderCommandEncoder];
        [r[0] setScissorRect:(MTLScissorRect){0, 0, 8, 16}]; for (int i = 2; i >= 0; i--) { if (i < 2) box(r[i], i ? 0 : -1, 1, 60 + i, 0, 0); else box(r[i], -1, -.5, 62, 0, 0); [r[i] endEncoding]; } [pe endEncoding]; [x commit]; check("parallel, status", over(x), 4);
        check("parallel, last one", pixel(t, 1, 8), 0xff00003e); check("parallel, first one", pixel(t, 6, 8), 0xff00003c); check("parallel, second one", pixel(t, 12, 8), 0xff00003d);
        /* arrays; textures drawn just before; a kernel; then the processor's bytes */
        id<MTLTexture> t1 = target(), t2 = target(); t = target(); pa[1] = 5; x = [q commandBuffer]; draw(x, t1, 0, -1, 1, 70); draw(x, t2, 0, -1, 1, 7);
        MTLSamplerDescriptor *sd = [[MTLSamplerDescriptor new] autorelease]; id<MTLSamplerState> ss = [[d newSamplerStateWithDescriptor:sd] autorelease]; id<MTLRenderCommandEncoder> n = [x renderCommandEncoderWithDescriptor:pass(t, 0)]; [n pushDebugGroup:@"arrays"]; [n setLabel:@"arrays"];
        id<MTLTexture> ts[2] = {t1, t2}; id<MTLSamplerState> sss[1] = {ss}; const float at[4] = {-1, -1, 1, 1}; memcpy((char *)a.contents + 32, at, 16); id<MTLBuffer> bs[1] = {a}; const NSUInteger os[1] = {32};
        [n setRenderPipelineState:pick]; [n setFragmentTextures:ts withRange:NSMakeRange(0, 2)]; [n setFragmentSamplerStates:sss withRange:NSMakeRange(0, 1)]; [n setVertexBuffers:bs offsets:os withRange:NSMakeRange(0, 1)]; ts[0] = nil; sss[0] = nil; bs[0] = nil;
        [n drawPrimitives:MTLPrimitiveTypeTriangleStrip vertexStart:0 vertexCount:4]; [n popDebugGroup]; [n endEncoding];
        id<MTLComputeCommandEncoder> ce = [x computeCommandEncoder]; [ce setComputePipelineState:add]; [ce setBuffer:a offset:0 atIndex:0]; for (uint32_t i = 1; i < 3; i++) { [ce setBytes:&i length:4 atIndex:1]; [ce dispatchThreads:MTLSizeMake(8, 1, 1) threadsPerThreadgroup:MTLSizeMake(8, 1, 1)]; } [ce endEncoding];
        pa[1] = 6; [x commit]; check("arrays and a kernel, status", over(x), 4); check("arrays", pixel(t, 8, 8), 0xff00004d); check("kernel", pa[1], (6 * 3 + 1) * 3 + 2);
    }
    lives("frequent calls", 0); lives("rare calls", 1); lives("copies", 2); lives("a kernel", 3); lives("parallel", 4); lives("never committed", 5);
    printf("recorded: %s\n", bad ? "FAILED" : "PASSED"); return bad != 0; } }

/* tiled: textures that are sampled for many passes, so that the plug-in makes copies of them in tiles (mfcs/tiled_textures.inc), and everything
 * that may change them or their use in between: uploads, blits, kernels, passes, views, heaps, buffers, new textures in the place of old ones.
 *   tiled PLUGIN.bundle|- OUT [REFERENCE]     writes all pictures to OUT and compares them with those of another run, bit for bit
 * With MALUM_TILED=0, 1 (tiles) and 3 (compressed) the pictures must be the same. On the software GPU it also tells how many draws read a copy:
 * TILED_LEAST=n fails with fewer. "-": this Mac's GPU, whose filters differ in the last bits.
 * SPDX-License-Identifier: MIT */
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include <dlfcn.h>
#ifdef DEVICE
#include <IOKit/IOKitLib.h>
static mach_port_t host_service(void) { return IOServiceGetMatchingService(0, IOServiceMatching("IOAccelerator")); }
#else
mach_port_t host_service(void);
#endif
@interface NSObject (Plugin)
- (id)initWithAcceleratorPort:(mach_port_t)port;
@end
enum { SIDE = 48, PASSES = 12 /* more than TILED_AFTER */ };
static NSString *const src = @"#include <metal_stdlib>\nusing namespace metal;\n"
    "struct V{float4 at[[position]];float2 p;float4 c;};\n"
    "vertex V v(uint i[[vertex_id]]){V o;float2 p=float2(i&1,i>>1)*2;o.at=float4(p*2-1,0,1);o.p=p;o.c=0;return o;}\n"
    "vertex V vt(uint i[[vertex_id]],texture2d<float> t[[texture(0)]]){V o;float2 p=float2(i&1,i>>1)*2;o.at=float4(p*2-1,0,1);o.p=p;o.c=t.read(uint2(i*5,i*3));return o;}\n"
    "constexpr sampler s(filter::linear,mip_filter::linear,address::repeat);\n"
    "static float2 turn(float2 p){return float2(p.x*.8-p.y*.6,p.x*.6+p.y*.8)*1.3;}\n"
    "fragment float4 f2(V in[[stage_in]],texture2d<float> t[[texture(0)]]){return t.sample(s,turn(in.p));}\n"
    "fragment float4 fc(V in[[stage_in]],texture2d<float> t[[texture(0)]]){return t.sample(s,turn(in.p))+in.c;}\n"
    "fragment float4 fi(V in[[stage_in]],texture2d<uint> t[[texture(0)]]){return float4(t.read(uint2(in.p*float2(t.get_width(),t.get_height())*.999))&255u)/255.;}\n"
    "fragment float4 fq(V in[[stage_in]],texturecube<float> t[[texture(0)]]){float2 a=in.p*float2(6.28,3.14);return t.sample(s,float3(cos(a.x)*sin(a.y),cos(a.y),sin(a.x)*sin(a.y)));}\n"
    /* the texture unit, single pixels, a gather and the size, of the same texture */
    "fragment float4 fm(V in[[stage_in]],texture2d<float> t[[texture(0)]]){float2 u=turn(in.p);return t.sample(s,u)*.4+t.read(uint2(in.p*float2(t.get_width(1),t.get_height(1))*.999),1)*.3+t.gather(s,u)*.2+t.sample(s,u,level(2),int2(3,-2))*.1;}\n"
    "fragment float4 f4(V in[[stage_in]],texture2d<float> a[[texture(0)]],texture2d<float> b[[texture(1)]],texture2d<float> c[[texture(2)]],texture2d<float> d[[texture(3)]]){float2 u=turn(in.p);return (a.sample(s,u)+b.sample(s,u)+c.sample(s,u)+d.sample(s,u))/4;}\n"
    "kernel void k(uint2 i[[thread_position_in_grid]],texture2d<float,access::write> t[[texture(0)]]){t.write(float4(i.x%7/7.,i.y%5/5.,.5,1),i);}\n"
    "fragment float4 paint(V in[[stage_in]]){return float4(in.p*.5,fract(in.p.x*9),1);}\n";
static id<MTLDevice> d;
static id<MTLCommandQueue> q;
static id<MTLLibrary> lib;
static NSMutableDictionary *pipes;
static NSMutableData *all;
static NSData *ref;
static int bad;
static unsigned seed = 1;

static id<MTLRenderPipelineState> pipeline(NSString *vs, NSString *fs, MTLPixelFormat f) {
    NSString *key = [NSString stringWithFormat:@"%@ %@ %d", vs, fs, (int)f];
    id<MTLRenderPipelineState> p = pipes[key];
    if (p) return p;
    MTLRenderPipelineDescriptor *x = [[[MTLRenderPipelineDescriptor alloc] init] autorelease];
    x.vertexFunction = [[lib newFunctionWithName:vs] autorelease], x.fragmentFunction = [[lib newFunctionWithName:fs] autorelease];
    x.colorAttachments[0].pixelFormat = f;
    NSError *e = nil;
    p = [[d newRenderPipelineStateWithDescriptor:x error:&e] autorelease];
    if (!p) printf("no pipeline %s: %s\n", key.UTF8String, e.localizedDescription.UTF8String), exit(2);
    return pipes[key] = p;
}
static id<MTLTexture> target(void) {
    static id<MTLTexture> t;
    if (t) return t;
    MTLTextureDescriptor *x = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:SIDE height:SIDE mipmapped:NO];
    x.storageMode = MTLStorageModeShared, x.usage = MTLTextureUsageRenderTarget;
    return t = [d newTextureWithDescriptor:x];
}
static void draw(id<MTLCommandBuffer> cb, id<MTLTexture> to, NSString *vs, NSString *fs, NSArray *textures) {
    MTLRenderPassDescriptor *r = [MTLRenderPassDescriptor renderPassDescriptor];
    r.colorAttachments[0].texture = to, r.colorAttachments[0].loadAction = MTLLoadActionClear, r.colorAttachments[0].storeAction = MTLStoreActionStore;
    id<MTLRenderCommandEncoder> c = [cb renderCommandEncoderWithDescriptor:r];
    [c setRenderPipelineState:pipeline(vs, fs, to.pixelFormat)];
    for (NSUInteger i = 0; i < textures.count; i++) {
        [c setFragmentTexture:textures[i] atIndex:i];
        if ([vs isEqual:@"vt"]) [c setVertexTexture:textures[i] atIndex:i];
    }
    [c drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3], [c endEncoding];
}
static void done(id<MTLCommandBuffer> cb, const char *what) {
    [cb commit], [cb waitUntilCompleted];
    if (cb.status != MTLCommandBufferStatusCompleted) printf("FAILED %s: %s\n", what, cb.error.localizedDescription.UTF8String), bad++;
}
/* the picture that the GPU has made, next to the one of the other run */
static void keep(const char *what, int n) {
    static uint8_t v[SIDE * SIDE * 4];
    [target() getBytes:v bytesPerRow:SIDE * 4 fromRegion:MTLRegionMake2D(0, 0, SIDE, SIDE) mipmapLevel:0];
    if (ref) {
        const uint8_t *o = ref.length >= all.length + sizeof(v) ? (const uint8_t *)ref.bytes + all.length : NULL;
        int off = 0;
        for (size_t i = 0; o && i < sizeof(v); i++) off += v[i] != o[i];
        if (!o || off) printf("DIFFERENT %s, pass %d: %d bytes\n", what, n, off), bad++;
    }
    [all appendBytes:v length:sizeof(v)];
}
static void passes(const char *what, NSString *vs, NSString *fs, NSArray *textures, int n) {
    for (int i = 0; i < n; i++) @autoreleasepool {
        id<MTLCommandBuffer> cb = [q commandBuffer];
        draw(cb, target(), vs, fs, textures), done(cb, what), keep(what, i);
    }
}
static int bytes_of(MTLPixelFormat f) {
    switch ((int)f) {
    case MTLPixelFormatR8Unorm: case MTLPixelFormatR8Uint: return 1;
    case MTLPixelFormatRG8Unorm: case MTLPixelFormatR16Float: case MTLPixelFormatR16Uint: return 2;
    case MTLPixelFormatRGBA16Float: case MTLPixelFormatRG32Float: return 8;
    case MTLPixelFormatRGBA32Float: return 16;
    default: return 4;
    }
}
static void fill(id<MTLTexture> t, NSUInteger level, NSUInteger slice, MTLRegion r) {
    const int n = bytes_of(t.pixelFormat), row = r.size.width * n;
    uint8_t *b = malloc(row * r.size.height);
    const bool half = t.pixelFormat == MTLPixelFormatR16Float || t.pixelFormat == MTLPixelFormatRGBA16Float, whole = t.pixelFormat == MTLPixelFormatRG32Float || t.pixelFormat == MTLPixelFormatRGBA32Float;
    for (int i = 0; i < row * (int)r.size.height; i++) b[i] = rand_r(&seed) >> 8;
    if (half) for (int i = 0; i < row * (int)r.size.height / 2; i++) ((__fp16 *)b)[i] = (rand_r(&seed) >> 8 & 255) / 255.f;
    if (whole) for (int i = 0; i < row * (int)r.size.height / 4; i++) ((float *)b)[i] = (rand_r(&seed) >> 8 & 255) / 255.f;
    [t replaceRegion:r mipmapLevel:level slice:slice withBytes:b bytesPerRow:row bytesPerImage:row * r.size.height], free(b);
}
static void fill_all(id<MTLTexture> t) {
    for (NSUInteger s = 0; s < (t.textureType == MTLTextureTypeCube ? 6 : 1); s++) for (NSUInteger l = 0; l < t.mipmapLevelCount; l++)
        fill(t, l, s, MTLRegionMake2D(0, 0, MAX(t.width >> l, 1), MAX(t.height >> l, 1)));
}
static MTLTextureDescriptor *desc(MTLPixelFormat f, int w, int h, bool levels, bool cube) {
    MTLTextureDescriptor *t = cube ? [MTLTextureDescriptor textureCubeDescriptorWithPixelFormat:f size:w mipmapped:levels] : [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:f width:w height:h mipmapped:levels];
    t.storageMode = MTLStorageModeShared, t.usage = MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite | MTLTextureUsageRenderTarget | MTLTextureUsagePixelFormatView;
    return t;
}
static id<MTLTexture> make(MTLPixelFormat f, int w, int h, bool levels, bool cube) {
    id<MTLTexture> t = [[d newTextureWithDescriptor:desc(f, w, h, levels, cube)] autorelease];
    fill_all(t);
    return t;
}
int main(int argc, char **argv) {
    setvbuf(stdout, NULL, _IOLBF, 0), setenv("MALUM_G77_APP", "1", 0);
    if (argc < 3) return printf("see the top of tiled.m\n"), 2;
    @autoreleasepool {
        NSError *e = nil;
        if (strcmp(argv[1], "-")) {
            NSBundle *b = [NSBundle bundleWithPath:@(argv[1])];
            if (![b loadAndReturnError:&e]) return printf("%s\n", e.description.UTF8String), 2;
            d = [[b.principalClass alloc] initWithAcceleratorPort:host_service()];
        } else d = MTLCreateSystemDefaultDevice();
        if (!(lib = [d newLibraryWithSource:src options:nil error:&e])) return printf("no library: %s\n", e.localizedDescription.UTF8String), 2;
        q = [d newCommandQueue], pipes = [NSMutableDictionary new], all = [NSMutableData new];
        ref = argc > 3 ? [[NSData dataWithContentsOfFile:@(argv[3])] retain] : nil;
        if (argc > 3 && !ref) return printf("no %s\n", argv[3]), 2;
        id<MTLComputePipelineState> k = [d newComputePipelineStateWithFunction:[[lib newFunctionWithName:@"k"] autorelease] error:&e];

        static const struct { MTLPixelFormat f; const char *name; NSString *fs; } formats[] = {
            {MTLPixelFormatRGBA8Unorm, "RGBA8", @"f2"}, {MTLPixelFormatRGBA8Unorm_sRGB, "RGBA8 sRGB", @"f2"}, {MTLPixelFormatBGRA8Unorm, "BGRA8", @"f2"}, {MTLPixelFormatBGRA8Unorm_sRGB, "BGRA8 sRGB", @"f2"},
            {MTLPixelFormatR8Unorm, "R8", @"f2"}, {MTLPixelFormatRG8Unorm, "RG8", @"f2"}, {MTLPixelFormatRGB10A2Unorm, "RGB10A2", @"f2"}, {MTLPixelFormatR16Float, "R16F", @"f2"},
            {MTLPixelFormatRGBA16Float, "RGBA16F", @"f2"}, {MTLPixelFormatRG32Float, "RG32F", @"f2"}, {MTLPixelFormatRGBA32Float, "RGBA32F", @"f2"}, {MTLPixelFormatRGB9E5Float, "RGB9E5", @"f2"}, {MTLPixelFormatR8Uint, "R8UI", @"fi"}, {MTLPixelFormatR32Uint, "R32UI", @"fi"}};
        static const struct { int w, h; bool levels, cube; } sizes[] = {{256, 256}, {256, 256, true}, {201, 177}, {201, 177, true}, {131, 514, true}, {1023, 33, true}, {128, 128, true, true}, {129, 129, false, true}};
        char what[100];
        for (size_t f = 0; f < sizeof(formats) / sizeof(*formats); f++) for (size_t z = 0; z < sizeof(sizes) / sizeof(*sizes); z++) @autoreleasepool {
            const bool integer = [formats[f].fs isEqual:@"fi"];
            if ((integer && (sizes[z].cube || sizes[z].levels)) || (formats[f].f == MTLPixelFormatRGB9E5Float && sizes[z].cube)) continue;
            snprintf(what, sizeof(what), "%s %dx%d%s%s", formats[f].name, sizes[z].w, sizes[z].h, sizes[z].levels ? ", levels" : "", sizes[z].cube ? ", cube" : "");
            MTLTextureDescriptor *t = desc(formats[f].f, sizes[z].w, sizes[z].h, sizes[z].levels, sizes[z].cube);
            if (formats[f].f == MTLPixelFormatRGB9E5Float) t.usage = MTLTextureUsageShaderRead;
            id<MTLTexture> x = [[d newTextureWithDescriptor:t] autorelease];
            fill_all(x), passes(what, @"v", sizes[z].cube ? @"fq" : formats[f].fs, @[x], PASSES);
        }

        /* every way to change a texture that has a copy: the very next pass must see it, and so must the ones after the next copy */
        const int before = PASSES, after = PASSES;
        for (int way = 0; way < 11; way++) @autoreleasepool {
            static const char *const ways[] = {"all pixels from the CPU", "some pixels from the CPU", "one level from the CPU", "a blit from a buffer", "a blit from a texture", "a kernel", "a pass", "a pass, through a view", "new levels", "a fill of its heap", "a pass in the same command buffer"};
            id<MTLTexture> t = make(MTLPixelFormatRGBA8Unorm, 256, 200, true, false);
            snprintf(what, sizeof(what), "before %s", ways[way]);
            passes(what, @"v", @"f2", @[t], before);
            snprintf(what, sizeof(what), "after %s", ways[way]);
            id<MTLCommandBuffer> cb = [q commandBuffer];
            id<MTLBlitCommandEncoder> b;
            switch (way) {
            case 0: fill_all(t); break;
            case 1: fill(t, 0, 0, MTLRegionMake2D(37, 41, 90, 77)); break;
            case 2: fill(t, 1, 0, MTLRegionMake2D(0, 0, 128, 100)); break;
            case 3: {
                id<MTLBuffer> from = [[d newBufferWithLength:256 * 4 * 200 options:MTLResourceStorageModeShared] autorelease];
                for (int i = 0; i < 256 * 4 * 200; i++) ((uint8_t *)from.contents)[i] = rand_r(&seed) >> 8;
                b = [cb blitCommandEncoder], [b copyFromBuffer:from sourceOffset:0 sourceBytesPerRow:1024 sourceBytesPerImage:1024 * 200 sourceSize:MTLSizeMake(256, 200, 1) toTexture:t destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(0, 0, 0)], [b endEncoding];
                break;
            }
            case 4: b = [cb blitCommandEncoder], [b copyFromTexture:make(MTLPixelFormatRGBA8Unorm, 256, 200, true, false) toTexture:t], [b endEncoding]; break;
            case 5: {
                id<MTLComputeCommandEncoder> c = [cb computeCommandEncoder];
                [c setComputePipelineState:k], [c setTexture:t atIndex:0], [c dispatchThreadgroups:MTLSizeMake(16, 10, 1) threadsPerThreadgroup:MTLSizeMake(8, 8, 1)], [c endEncoding];
                break;
            }
            case 6: draw(cb, t, @"v", @"paint", @[]); break;
            case 7: draw(cb, [[t newTextureViewWithPixelFormat:MTLPixelFormatRGBA8Unorm_sRGB textureType:MTLTextureType2D levels:NSMakeRange(0, 1) slices:NSMakeRange(0, 1)] autorelease], @"v", @"paint", @[]); break;
            case 8: b = [cb blitCommandEncoder], [b generateMipmapsForTexture:t], [b endEncoding]; break;
            case 9: b = [cb blitCommandEncoder], [b copyFromTexture:t sourceSlice:0 sourceLevel:1 sourceOrigin:MTLOriginMake(0, 0, 0) sourceSize:MTLSizeMake(100, 90, 1) toTexture:t destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(50, 60, 0)], [b endEncoding]; break;
            case 10: draw(cb, target(), @"v", @"f2", @[t]), draw(cb, t, @"v", @"paint", @[]), draw(cb, target(), @"v", @"f2", @[t]); break;
            }
            done(cb, what);
            if (way == 10) keep(what, -1);
            passes(what, @"v", @"f2", @[t], after);
        }

        /* the same texture seen in other ways at the same time */
        @autoreleasepool {
            id<MTLTexture> t = make(MTLPixelFormatRGBA8Unorm, 256, 256, true, false);
            id<MTLTexture> srgb = [[t newTextureViewWithPixelFormat:MTLPixelFormatRGBA8Unorm_sRGB] autorelease];
            id<MTLTexture> small = [[t newTextureViewWithPixelFormat:MTLPixelFormatRGBA8Unorm textureType:MTLTextureType2D levels:NSMakeRange(1, 4) slices:NSMakeRange(0, 1)] autorelease];
            id<MTLTexture> other = [[t newTextureViewWithPixelFormat:MTLPixelFormatBGRA8Unorm] autorelease];
            passes("views", @"v", @"f4", @[t, srgb, small, other], PASSES);
            fill(small, 0, 0, MTLRegionMake2D(3, 5, 100, 90)), passes("views, changed through one", @"v", @"f4", @[t, srgb, small, other], PASSES);
            passes("sampled, read and gathered", @"v", @"fm", @[t], PASSES);
            passes("also in the vertex shader", @"vt", @"fc", @[t], PASSES);
            fill_all(t), passes("also in the vertex shader, changed", @"vt", @"fc", @[t], PASSES);
        }
        /* one texture after another, in the same memory */
        for (int i = 0; i < 6; i++) @autoreleasepool {
            id<MTLTexture> t = [d newTextureWithDescriptor:desc(MTLPixelFormatBGRA8Unorm, 200, 200, false, false)];
            fill_all(t), passes("one after another", @"v", @"f2", @[t], PASSES), [t release];
        }
        @autoreleasepool {
            MTLHeapDescriptor *hd = [[[MTLHeapDescriptor alloc] init] autorelease];
            hd.size = 4 << 20, hd.storageMode = MTLStorageModeShared;
            id<MTLHeap> heap = [[d newHeapWithDescriptor:hd] autorelease];
            for (int i = 0; heap && i < 3; i++) @autoreleasepool { /* textures in a heap, each in the place of the one before */
                id<MTLTexture> t = [heap newTextureWithDescriptor:desc(MTLPixelFormatRGBA8Unorm, 256, 256, i == 1, false)];
                if (!t) break;
                fill_all(t), passes("in a heap", @"v", @"f2", @[t], PASSES), [t makeAliasable], [t release];
            }
            id<MTLBuffer> buffer = [[d newBufferWithLength:1024 * 200 options:MTLResourceStorageModeShared] autorelease];
            MTLTextureDescriptor *t = desc(MTLPixelFormatRGBA8Unorm, 256, 200, false, false);
            t.usage = MTLTextureUsageShaderRead;
            id<MTLTexture> x = [[buffer newTextureWithDescriptor:t offset:0 bytesPerRow:1024] autorelease];
            for (int n = 0; n < 2; n++) { /* the program writes to the buffer without telling anyone */
                for (int i = 0; i < 1024 * 200; i++) ((uint8_t *)buffer.contents)[i] = rand_r(&seed) >> 8;
                passes("in a buffer", @"v", @"f2", @[x], PASSES);
            }
        }
        /* more than the plug-in copies in a pass, and more than it keeps at a time */
        @autoreleasepool {
            NSMutableArray *many = [NSMutableArray array];
            for (int i = 0; i < 36; i++) {
                [many addObject:[[d newTextureWithDescriptor:desc(MTLPixelFormatRGBA8Unorm, 1200, 1300, false, false)] autorelease]];
                fill(many[i], 0, 0, MTLRegionMake2D(0, 0, 1200, 60));
            }
            for (int round = 0; round < 12; round++) @autoreleasepool {
                id<MTLCommandBuffer> cb = [q commandBuffer];
                MTLRenderPassDescriptor *r = [MTLRenderPassDescriptor renderPassDescriptor];
                r.colorAttachments[0].texture = target(), r.colorAttachments[0].loadAction = MTLLoadActionClear, r.colorAttachments[0].storeAction = MTLStoreActionStore;
                id<MTLRenderCommandEncoder> c = [cb renderCommandEncoderWithDescriptor:r];
                [c setRenderPipelineState:pipeline(@"v", @"f2", MTLPixelFormatRGBA8Unorm)];
                for (int i = 0; i < 36; i++)
                    [c setViewport:(MTLViewport){i % 6 * 8, i / 6 * 8, 8, 8, 0, 1}], [c setScissorRect:(MTLScissorRect){i % 6 * 8, i / 6 * 8, 8, 8}], [c setFragmentTexture:many[i] atIndex:0], [c drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
                [c endEncoding], done(cb, "36 large ones"), keep("36 large ones", round);
            }
        }
        [all writeToFile:@(argv[2]) atomically:NO];
    }
    uint64_t (*reads)(int) = (uint64_t (*)(int))dlsym(RTLD_DEFAULT, "host_plane_reads");
    const uint64_t rows = reads ? reads(0) : 0, tiles = reads ? reads(1) : 0, afbc = reads ? reads(2) : 0;
    const char *least = getenv("TILED_LEAST");
    if (reads) printf("read from rows: %llu quads, from tiles: %llu, compressed: %llu\n", rows, tiles, afbc);
    if (least && tiles + afbc < strtoull(least, NULL, 0)) printf("FAILED: copies were hardly used\n"), bad++;
    return printf("tiled: %s, %zu pictures\n", bad ? "FAILED" : "PASSED", all.length / (SIDE * SIDE * 4)), bad != 0;
}

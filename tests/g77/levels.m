/* SPDX-License-Identifier: MIT */
/* levels: textures with mipmap levels and cube maps, by every filter, with limits of the level, a bias, a level or a gradient given by the shader, odd sizes,
 * several formats, and views that begin at another level.
 *   levels PLUGIN.bundle|- OUT [REFERENCE [REFERENCE]]     writes all pictures to OUT and compares them with those of other runs ("-": this Mac's GPU) */
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#ifdef DEVICE
#include <IOKit/IOKitLib.h>
static mach_port_t host_service(void) { return IOServiceGetMatchingService(0, IOServiceMatching("IOAccelerator")); }
#else
mach_port_t host_service(void);
#endif
@interface NSObject (Plugin)
- (id)initWithAcceleratorPort:(mach_port_t)port;
@end
enum { SIDE = 128, WAYS = 5 };
static NSString *const src = @"#include <metal_stdlib>\nusing namespace metal;\n"
    "struct V{float4 at[[position]];float2 p;};\n"
    "vertex V v(uint i[[vertex_id]]){V o;float2 p=float2(i&1,i>>1)*2;o.at=float4(p*2-1,0,1);o.p=p;return o;}\n"
    /* from one texel in 8 pixels to 16 texels in a pixel, and more in one direction than in the other */
    "static float2 place(float2 p){return float2(p.x*p.x*(3+13*p.y)+.013,p.y*(.4+5*p.x)-.21);}\n"
    "#define F(n,how) fragment float4 n(V in[[stage_in]],texture2d<float> t[[texture(0)]],sampler s[[sampler(0)]]){float2 u=place(in.p);return how;}\n"
    "F(f0,t.sample(s,u)) F(f1,t.sample(s,u,bias(1.3))) F(f2,t.sample(s,u,level(in.p.x*7-.5))) F(f3,t.sample(s,u,gradient2d(float2(in.p.x*.2,0),float2(.01,in.p.y*.3)))) F(f4,t.read(uint2(in.p*4),uint(in.p.x*3)))\n"
    "#define G(n,how) fragment float4 n(V in[[stage_in]],texturecube<float> t[[texture(0)]],sampler s[[sampler(0)]]){float2 a=in.p*float2(6.28,3.14);float3 u=float3(cos(a.x)*sin(a.y),cos(a.y),sin(a.x)*sin(a.y))*(1+in.p.x);return how;}\n"
    "G(g0,t.sample(s,u)) G(g1,t.sample(s,u,bias(2.3))) G(g2,t.sample(s,u,level(in.p.x*6-.5))) G(g3,t.sample(s,u,gradientcube(float3(in.p.x*.2,0,0),float3(0,in.p.y*.2,.01))))\n";
static const struct { const char *name; MTLPixelFormat format; int w, h, from, bytes; bool cube; } textures[] = {
    {"RGBA8", MTLPixelFormatRGBA8Unorm, 64, 64, 0, 4}, {"sRGB", MTLPixelFormatRGBA8Unorm_sRGB, 128, 32, 0, 4}, {"BGRA8 odd", MTLPixelFormatBGRA8Unorm, 100, 37, 0, 4},
    {"R8 odd", MTLPixelFormatR8Unorm, 33, 65, 0, 1}, {"RGBA16F", MTLPixelFormatRGBA16Float, 64, 64, 0, 8}, {"from 2", MTLPixelFormatRGBA8Unorm, 256, 256, 2, 4},
    {"cube", MTLPixelFormatRGBA8Unorm, 32, 32, 0, 4, true}, {"cube sRGB", MTLPixelFormatBGRA8Unorm_sRGB, 64, 64, 0, 4, true}, {"cube from 1", MTLPixelFormatRGBA8Unorm, 64, 64, 1, 4, true}};
static const struct { const char *name; int min, mag, mip; float lo, hi; int wrap; } samplers[] = {
    {"nearest", 0, 0, 0, 0, 100, 2}, {"linear, one level", 1, 1, 0, 0, 100, 2}, {"nearest, nearest level", 0, 0, 1, 0, 100, 2}, {"linear, nearest level", 1, 1, 1, 0, 100, 0},
    {"trilinear", 1, 1, 2, 0, 100, 2}, {"trilinear, 1.5 to 3", 1, 1, 2, 1.5, 3, 3}, {"trilinear, 2 only", 1, 1, 2, 2, 2, 0}, {"small ones linear", 1, 0, 2, 0, 100, 2}, {"nearest between linear levels", 0, 1, 2, 0, 2.25, 2}};
enum { TEXTURES = sizeof(textures) / sizeof(*textures), SAMPLERS = sizeof(samplers) / sizeof(*samplers) };
static id<MTLDevice> d;
static id<MTLTexture> make(int i) {
    const int w = textures[i].w, h = textures[i].h, n = textures[i].bytes;
    MTLTextureDescriptor *t = textures[i].cube ? [MTLTextureDescriptor textureCubeDescriptorWithPixelFormat:textures[i].format size:w mipmapped:YES]
                                               : [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:textures[i].format width:w height:h mipmapped:YES];
    t.storageMode = MTLStorageModeShared, t.usage = MTLTextureUsageShaderRead;
    id<MTLTexture> x = [[d newTextureWithDescriptor:t] autorelease];
    unsigned seed = 7 + i;
    for (unsigned l = 0; l < t.mipmapLevelCount; l++) for (int side = 0; side < (textures[i].cube ? 6 : 1); side++) {
        const int lw = MAX(w >> l, 1), lh = MAX(h >> l, 1);
        uint8_t *b = malloc(lw * lh * n);
        for (int p = 0; p < lw * lh; p++) for (int c = 0; c < (n == 8 ? 4 : n); c++) { /* each level and side has its own color, with blocks and some noise */
            const int v = (((l * 61 + side * 37 + c * 85) & 191) + (((p % lw) >> 2 ^ (p / lw) >> 2) & 1) * 40 + rand_r(&seed) % 24);
            if (n == 8) ((__fp16 *)b)[4 * p + c] = v / 200.0f; else b[n * p + c] = v;
        }
        [x replaceRegion:MTLRegionMake2D(0, 0, lw, lh) mipmapLevel:l slice:side withBytes:b bytesPerRow:lw * n bytesPerImage:lw * lh * n], free(b);
    }
    if (textures[i].from) x = [[x newTextureViewWithPixelFormat:textures[i].format textureType:t.textureType levels:NSMakeRange(textures[i].from, t.mipmapLevelCount - textures[i].from) slices:NSMakeRange(0, textures[i].cube ? 6 : 1)] autorelease];
    return x;
}
int main(int argc, char **argv) {
    setvbuf(stdout, NULL, _IOLBF, 0), setenv("MALUM_G77_APP", "1", 0);
    if (argc < 3) return printf("see the top of levels.m\n"), 2;
    int bad = 0;
    @autoreleasepool {
        NSError *e = nil;
        if (strcmp(argv[1], "-")) {
            NSBundle *b = [NSBundle bundleWithPath:@(argv[1])];
            if (![b loadAndReturnError:&e]) return printf("%s\n", e.description.UTF8String), 2;
            d = [[b.principalClass alloc] initWithAcceleratorPort:host_service()];
        } else d = MTLCreateSystemDefaultDevice();
        id<MTLLibrary> l = [d newLibraryWithSource:src options:nil error:&e];
        if (!l) return printf("no library: %s\n", e.localizedDescription.UTF8String), 2;
        id<MTLCommandQueue> q = [d newCommandQueue];
        NSMutableData *all = [NSMutableData data];
        NSData *ref[2] = {argc > 3 ? [NSData dataWithContentsOfFile:@(argv[3])] : nil, argc > 4 ? [NSData dataWithContentsOfFile:@(argv[4])] : nil};
        for (int way = 0; way < 2 * WAYS - 1; way++) {
            const bool cube = way >= WAYS;
            MTLRenderPipelineDescriptor *p = [[[MTLRenderPipelineDescriptor alloc] init] autorelease];
            p.vertexFunction = [[l newFunctionWithName:@"v"] autorelease], p.fragmentFunction = [[l newFunctionWithName:[NSString stringWithFormat:@"%c%d", cube ? 'g' : 'f', way % WAYS]] autorelease];
            p.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
            id<MTLRenderPipelineState> pipe = [d newRenderPipelineStateWithDescriptor:p error:&e];
            if (!pipe) return printf("no pipeline %d: %s\n", way, e.localizedDescription.UTF8String), 2;
            for (int i = 0; i < TEXTURES; i++) for (int s = 0; s < SAMPLERS; s++) @autoreleasepool {
                if (textures[i].cube != cube || (way == 4 && s)) continue;
                static const MTLSamplerAddressMode wrap[] = {MTLSamplerAddressModeClampToEdge, 0, MTLSamplerAddressModeRepeat, MTLSamplerAddressModeMirrorRepeat};
                MTLSamplerDescriptor *sd = [[[MTLSamplerDescriptor alloc] init] autorelease];
                sd.minFilter = samplers[s].min, sd.magFilter = samplers[s].mag, sd.mipFilter = samplers[s].mip, sd.lodMinClamp = samplers[s].lo, sd.lodMaxClamp = samplers[s].hi;
                sd.sAddressMode = wrap[samplers[s].wrap], sd.tAddressMode = MTLSamplerAddressModeRepeat;
                MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:SIDE height:SIDE mipmapped:NO];
                td.storageMode = MTLStorageModeShared, td.usage = MTLTextureUsageRenderTarget;
                id<MTLTexture> to = [[d newTextureWithDescriptor:td] autorelease];
                MTLRenderPassDescriptor *r = [MTLRenderPassDescriptor renderPassDescriptor];
                r.colorAttachments[0].texture = to, r.colorAttachments[0].loadAction = MTLLoadActionClear, r.colorAttachments[0].storeAction = MTLStoreActionStore;
                id<MTLCommandBuffer> cb = [q commandBuffer];
                id<MTLRenderCommandEncoder> c = [cb renderCommandEncoderWithDescriptor:r];
                [c setRenderPipelineState:pipe], [c setFragmentTexture:make(i) atIndex:0], [c setFragmentSamplerState:[[d newSamplerStateWithDescriptor:sd] autorelease] atIndex:0];
                [c drawPrimitives:MTLPrimitiveTypeTriangleStrip vertexStart:0 vertexCount:4], [c endEncoding], [cb commit], [cb waitUntilCompleted];
                static uint8_t v[SIDE * SIDE * 4];
                [to getBytes:v bytesPerRow:SIDE * 4 fromRegion:MTLRegionMake2D(0, 0, SIDE, SIDE) mipmapLevel:0];
                static const char *const ways[] = {"sample", "bias", "level", "gradient", "read"};
                char line[300];
                int at = snprintf(line, sizeof(line), "%-8s %-11s %-30s", ways[way % WAYS], textures[i].name, samplers[s].name);
                if (cb.status != MTLCommandBufferStatusCompleted) bad++, at += snprintf(line + at, sizeof(line) - at, " FAILED %s", cb.error.localizedDescription.UTF8String);
                for (int k = 0; k < 2; k++) if (ref[k].length >= all.length + sizeof(v)) {
                    const uint8_t *o = (const uint8_t *)ref[k].bytes + all.length;
                    int far = 0, most = 0; double sum = 0;
                    for (int p = 0; p < SIDE * SIDE; p++) { int m = 0; for (int c = 0; c < 4; c++) { const int x = abs(v[4 * p + c] - o[4 * p + c]); sum += x; if (x > m) m = x; } far += m > 8; if (m > most) most = m; }
                    at += snprintf(line + at, sizeof(line) - at, "  | mean %6.3f, off by >8: %5.2f%%, most %3d", sum / sizeof(v), far * 100.0 / SIDE / SIDE, most);
                }
                puts(line), [all appendBytes:v length:sizeof(v)];
            }
        }
        [all writeToFile:@(argv[2]) atomically:NO];
    }
    return printf("levels: %s\n", bad ? "FAILED" : "all completed"), bad != 0;
}

// SPDX-License-Identifier: MIT
/* BC1 to BC7 textures on our plug-in, against what the format's description gives and against this Mac's GPU: bc PLUGIN.bundle [FORMAT]
 * With -DDEVICE, for the device's macOS: bc-device [PLUGIN.bundle] [FORMAT], the system's GPU, or one through that plug-in, against the
 * known values only.
 * Every texel of every level and slice is read by the texture unit (fragment functions) and by our shader code (kernels, vertex functions, gather,
 * offsets). The blocks come in five ways and are read back in two. MALUM_BC=shaders in the environment: only our shader code reads them. */
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#import <MetalKit/MetalKit.h>
#include <math.h>
#include "../../drivers/v3d71/air2v3d/runtime/bc67.h"
#include <mach/mach.h>
#ifdef DEVICE
#include <IOKit/IOKitLib.h>
static mach_port_t host_service(void) { return IOServiceGetMatchingService(0, IOServiceMatching("IOAccelerator")); }
#else
mach_port_t host_service(void);
#endif
@interface NSObject (Plugin)
- (id)initWithAcceleratorPort:(mach_port_t)port;
- (id)newSharedTextureHandle;
@end

static const struct format {
    const char *name;
    MTLPixelFormat f, twin;
    int kind, bytes, sign, srgb;
} formats[] = {
    {"BC1", 130, 131, 1, 8}, {"BC1 sRGB", 131, 130, 1, 8, 0, 1}, {"BC2", 132, 133, 2, 16}, {"BC2 sRGB", 133, 132, 2, 16, 0, 1},
    {"BC3", 134, 135, 3, 16}, {"BC3 sRGB", 135, 134, 3, 16, 0, 1}, {"BC4", 140, 141, 4, 8}, {"BC4 signed", 141, 140, 4, 8, 1},
    {"BC5", 142, 143, 5, 16}, {"BC5 signed", 143, 142, 5, 16, 1}, {"BC6H signed", 150, 151, 6, 16, 1}, {"BC6H", 151, 150, 6, 16},
    {"BC7", 152, 153, 7, 16}, {"BC7 sRGB", 153, 152, 7, 16, 0, 1},
};
enum { FORMATS = sizeof(formats) / sizeof(formats[0]) };
static const struct format *twin_of(const struct format *f) {
    for (int i = 0; i < FORMATS; i++) if (formats[i].f == f->twin) return &formats[i];
    return NULL;
}

/* ---- the known values ---- */
static float half(uint32_t h) {
    const float m = (float)(h & 1023), v = h >> 10 & 31 ? ldexpf(1024 + m, (int)(h >> 10 & 31) - 25) : ldexpf(m, -24);
    return h >> 15 & 1 ? -v : v;
}
static float linear(float v) { return v <= 0.04045f ? v / 12.92f : powf((v + 0.055f) / 1.055f, 2.4f); }
static void color(const uint8_t *b, int bc1, int texel, float *out) {
    const uint32_t c0 = b[0] | b[1] << 8, c1 = b[2] | b[3] << 8, i = b[4 + texel / 4] >> texel % 4 * 2 & 3;
    const float e[2][3] = {{(c0 >> 11) / 31.f, (c0 >> 5 & 63) / 63.f, (c0 & 31) / 31.f}, {(c1 >> 11) / 31.f, (c1 >> 5 & 63) / 63.f, (c1 & 31) / 31.f}};
    const int three = bc1 && c0 <= c1;
    const float t = i < 2 ? i : three ? .5f : (i - 1) / 3.f;
    for (int c = 0; c < 3; c++) out[c] = three && i == 3 ? 0 : e[0][c] * (1 - t) + e[1][c] * t;
    out[3] = three && i == 3 ? 0 : 1;
}
static float channel(const uint8_t *b, int sign, int texel) {
    uint64_t bits = 0;
    memcpy(&bits, b, 8);
    const int i = bits >> (16 + 3 * texel) & 7, a = sign ? (int8_t)b[0] : b[0], z = sign ? (int8_t)b[1] : b[1];
    const float p = sign ? fmaxf(a / 127.f, -1) : a / 255.f, q = sign ? fmaxf(z / 127.f, -1) : z / 255.f;
    if (i < 2) return i ? q : p;
    if (a > z) return (p * (8 - i) + q * (i - 1)) / 7;
    return i == 6 ? (sign ? -1 : 0) : i == 7 ? 1 : (p * (6 - i) + q * (i - 1)) / 5;
}
static void known(const struct format *f, const uint8_t *b, int texel, float out[4]) {
    out[0] = out[1] = out[2] = 0, out[3] = 1;
    if (f->kind <= 3) color(b + (f->kind > 1 ? 8 : 0), f->kind == 1, texel, out);
    if (f->kind == 2) out[3] = (b[texel / 2] >> texel % 2 * 4 & 15) / 15.f;
    if (f->kind == 3) out[3] = channel(b, 0, texel);
    if (f->kind == 4 || f->kind == 5) out[0] = channel(b, f->sign, texel);
    if (f->kind == 5) out[1] = channel(b + 8, f->sign, texel);
    if (f->kind >= 6) {
        uint w[4], v[2];
        BcBlock o;
        memset(&o, 0, sizeof(o)), memcpy(w, b, 16);
        if (f->kind == 6) bc6_open(w, f->sign, &o); else bc7_open(w, &o);
        bc_texel(w, &o, texel, f->kind == 6, v);
        for (int c = 0; c < 4; c++) out[c] = f->kind == 6 ? half(v[c / 2] >> c % 2 * 16 & 65535) : (v[0] >> 8 * c & 255) / 255.f;
    }
    if (f->srgb) for (int c = 0; c < 3; c++) out[c] = linear(out[c]);
}

/* ---- blocks: all modes, also the reserved ones, and both orders of the ends ---- */
static uint32_t seed;
static int reserved; /* BC7 blocks of no mode too: black by the description, but Apple's GPUs differ among each other in alpha */
static uint32_t rnd(void) { return (seed = seed * 1664525u + 1013904223u) >> 8; }
static void blocks(const struct format *f, uint8_t *b, int n, uint32_t s) {
    seed = s * 7919 + f->kind;
    for (int i = 0; i < n; i++, b += f->bytes) {
        const int plain = i % 5 == 4; /* bytes of all or no bits: the ends of the ranges */
        for (int k = 0; k < f->bytes; k++) b[k] = plain ? (rnd() & 1 ? 255 : 0) : rnd();
        const int k = i + (int)s;
        const int modes = 8 + reserved, mode = k % modes;
        if (f->kind == 7) b[0] = mode == 8 ? 0 : (b[0] & ~((2 << mode) - 1)) | 1 << mode;
        if (f->kind == 6) b[0] = (b[0] & ~31) | k % 32;
        if (f->kind == 6 && k % 11 == 3) { /* the mode of 16 bits, both ends -1: scaled to nothing, and that must not be minus zero */
            uint64_t low = 15;
            const int runs[][2] = {{5, 30}, {39, 6}, {49, 6}, {59, 5}}; /* the first end; the differences between stay 0 */
            for (int r = 0; r < 4; r++) low |= ((1ull << runs[r][1]) - 1) << runs[r][0];
            memcpy(b, &low, 8), b[8] |= 1;
        }
        if (f->kind == 1 && k % 7 == 0) b[2] = b[0], b[3] = b[1];
        if ((f->kind == 4 || f->kind == 5) && k % 7 == 0) b[1] = b[0];
        if (f->sign && f->kind < 6 && k % 7 == 1) b[0] = 0x80;
    }
}

/* ---- textures ---- */
struct shape { MTLTextureType type; int w, h, images, levels; };
static int side(int n, int level) { return n >> level ? n >> level : 1; }
static int up(int n) { return (n + 3) / 4; }
static int images(const struct shape *s, int level) { return s->type == MTLTextureType3D ? side(s->images, level) : s->images; }
static int cubes(const struct shape *s) { return s->type == MTLTextureTypeCube || s->type == MTLTextureTypeCubeArray; }
static const char *type_name(MTLTextureType t) { return t == MTLTextureType2D ? "2D" : t == MTLTextureType2DArray ? "array" : t == MTLTextureType3D ? "3D" : t == MTLTextureTypeCube ? "cube" : "cube array"; }
static size_t level_bytes(const struct format *f, const struct shape *s, int l) { return (size_t)up(side(s->w, l)) * up(side(s->h, l)) * f->bytes; }
static uint8_t *source(const struct format *f, const struct shape *s) {
    size_t n = 0;
    for (int l = 0; l < s->levels; l++) n += level_bytes(f, s, l) * images(s, l);
    uint8_t *b = malloc(n);
    blocks(f, b, (int)(n / f->bytes), s->w * 31 + s->h);
    return b;
}
static const uint8_t *image_at(const struct format *f, const struct shape *s, const uint8_t *all, int level, int image) {
    for (int l = 0; l < level; l++) all += level_bytes(f, s, l) * images(s, l);
    return all + level_bytes(f, s, level) * image;
}
static MTLTextureDescriptor *describe(const struct format *f, const struct shape *s) {
    MTLTextureDescriptor *d = [MTLTextureDescriptor new];
    d.textureType = s->type, d.pixelFormat = f->f, d.width = s->w, d.height = s->h, d.mipmapLevelCount = s->levels;
    if (s->type == MTLTextureType3D) d.depth = s->images;
    if (s->type == MTLTextureType2DArray) d.arrayLength = s->images;
    if (s->type == MTLTextureTypeCubeArray) d.arrayLength = s->images / 6;
    d.usage = MTLTextureUsageShaderRead | MTLTextureUsagePixelFormatView, d.storageMode = MTLStorageModeShared;
    return d;
}
static int finish(id<MTLCommandBuffer> b, const char *what) {
    [b commit], [b waitUntilCompleted];
    if (b.status == MTLCommandBufferStatusCompleted) return 1;
    printf("  %s failed: %s\n", what, b.error.description.UTF8String);
    return 0;
}
enum { WHOLE, PIECES, BUFFER, TEXTURE, PRIVATE, WAYS };
static id<MTLTexture> made(id<MTLDevice> d, id<MTLCommandQueue> q, const struct format *f, const struct shape *s, const uint8_t *all, int way) {
    MTLTextureDescriptor *td = describe(f, s);
    if (way == PRIVATE) td.storageMode = MTLStorageModePrivate;
    id<MTLTexture> t = [d newTextureWithDescriptor:td], from = way == TEXTURE ? made(d, q, f, s, all, WHOLE) : nil;
    if (!t) return nil;
    const int d3 = s->type == MTLTextureType3D;
    id<MTLCommandBuffer> b = way >= BUFFER ? [q commandBuffer] : nil;
    id<MTLBlitCommandEncoder> e = [b blitCommandEncoder];
    for (int l = 0; l < s->levels; l++) for (int i = 0; i < images(s, l); i++) {
        const int w = side(s->w, l), h = side(s->h, l), row = up(w) * f->bytes;
        const uint8_t *p = image_at(f, s, all, l, i);
        const MTLOrigin o = MTLOriginMake(0, 0, d3 ? i : 0);
        if (way == WHOLE) [t replaceRegion:MTLRegionMake3D(0, 0, o.z, w, h, 1) mipmapLevel:l slice:d3 ? 0 : i withBytes:p bytesPerRow:row bytesPerImage:row * up(h)];
        /* block by block, those at the edge whole */
        for (int k = 0; way == PIECES && k < up(w) * up(h); k++)
            [t replaceRegion:MTLRegionMake3D(k % up(w) * 4, k / up(w) * 4, o.z, 4, 4, 1) mipmapLevel:l slice:d3 ? 0 : i withBytes:p + k * f->bytes bytesPerRow:row bytesPerImage:row * up(h)];
        if (way == BUFFER || way == PRIVATE) { /* rows further apart, not at the start */
            const int wide = row + 2 * f->bytes;
            id<MTLBuffer> m = [d newBufferWithLength:48 + wide * up(h) options:MTLResourceStorageModeShared];
            for (int y = 0; y < up(h); y++) memcpy((uint8_t *)m.contents + 48 + y * wide, p + y * row, row);
            [e copyFromBuffer:m sourceOffset:48 sourceBytesPerRow:wide sourceBytesPerImage:wide * up(h) sourceSize:MTLSizeMake(w, h, 1) toTexture:t destinationSlice:d3 ? 0 : i destinationLevel:l destinationOrigin:o];
        }
        if (way == TEXTURE) { /* in two parts */
            const int left = w > 4 ? 4 : w;
            for (int x = 0; x < w; x += left ?: w) {
                const int n = x ? w - x : left;
                [e copyFromTexture:from sourceSlice:d3 ? 0 : i sourceLevel:l sourceOrigin:MTLOriginMake(x, 0, o.z) sourceSize:MTLSizeMake(n, h, 1) toTexture:t destinationSlice:d3 ? 0 : i destinationLevel:l destinationOrigin:MTLOriginMake(x, 0, o.z)];
                if (x) break;
            }
        }
    }
    [e endEncoding];
    return !b || finish(b, "the upload") ? t : nil;
}
/* the blocks again, over the CPU and with a copy */
static int read_back(id<MTLDevice> d, id<MTLCommandQueue> q, id<MTLTexture> t, const struct format *f, const struct shape *s, const uint8_t *all, int cpu) {
    int bad = 0;
    const int d3 = s->type == MTLTextureType3D;
    for (int l = 0; l < s->levels; l++) {
        const int w = side(s->w, l), h = side(s->h, l), row = up(w) * f->bytes, n = row * up(h);
        id<MTLBuffer> m = [d newBufferWithLength:n * images(s, l) options:MTLResourceStorageModeShared];
        id<MTLCommandBuffer> b = [q commandBuffer];
        id<MTLBlitCommandEncoder> e = [b blitCommandEncoder];
        for (int i = 0; i < images(s, l); i++)
            [e copyFromTexture:t sourceSlice:d3 ? 0 : i sourceLevel:l sourceOrigin:MTLOriginMake(0, 0, d3 ? i : 0) sourceSize:MTLSizeMake(w, h, 1) toBuffer:m destinationOffset:i * n destinationBytesPerRow:row destinationBytesPerImage:n];
        [e endEncoding];
        if (!finish(b, "the copy to a buffer")) return 1;
        if (memcmp(m.contents, image_at(f, s, all, l, 0), n * images(s, l))) bad++, printf("  %s level %d: the copy differs\n", type_name(s->type), l);
        uint8_t *o = malloc(n);
        for (int i = 0; cpu && i < images(s, l); i++) {
            memset(o, 0xa5, n);
            [t getBytes:o bytesPerRow:row bytesPerImage:n fromRegion:MTLRegionMake3D(0, 0, d3 ? i : 0, w, h, 1) mipmapLevel:l slice:d3 ? 0 : i];
            if (memcmp(o, image_at(f, s, all, l, i), n)) bad++, printf("  %s level %d image %d: getBytes differs\n", type_name(s->type), l, i);
        }
        free(o);
    }
    return bad;
}

/* ---- shaders ---- */
static NSString *const text = @"#include <metal_stdlib>\nusing namespace metal;\n"
"struct P { uint w, h, image, level; float lod, move; };\n"
"[[maybe_unused]] static float3 way(uint face, float2 at) { float a = at.x * 2 - 1, b = 1 - at.y * 2; return face == 0 ? float3(1, b, -a) : face == 1 ? float3(-1, b, a) : face == 2 ? float3(a, 1, -b) : face == 3 ? float3(a, -1, b) : face == 4 ? float3(a, b, 1) : float3(-a, b, -1); }\n"
"\n#if TYPE == 2\n#define T texture2d<float>\n#define READ t.read(at, p.level)\n#define SAMPLE(uv, ...) t.sample(s, uv, __VA_ARGS__)\n#define GATHER(uv) t.gather(s, uv)\n#define NEXT(uv, l) t.sample(s, uv, l, int2(1, -1))\n"
"#elif TYPE == 3\n#define T texture2d_array<float>\n#define READ t.read(at, p.image, p.level)\n#define SAMPLE(uv, ...) t.sample(s, uv, p.image, __VA_ARGS__)\n#define GATHER(uv) t.gather(s, uv, p.image)\n#define NEXT(uv, l) t.sample(s, uv, p.image, l, int2(1, -1))\n"
"#elif TYPE == 5\n#define T texturecube<float>\n#define READ t.read(at, p.image, p.level)\n#define SAMPLE(uv, ...) t.sample(s, way(p.image, uv), __VA_ARGS__)\n#define GATHER(uv) t.gather(s, way(p.image, uv))\n#define NEXT(uv, l) SAMPLE(uv, l)\n"
"#elif TYPE == 6\n#define T texturecube_array<float>\n#define READ t.read(at, p.image % 6, p.image / 6, p.level)\n#define SAMPLE(uv, ...) t.sample(s, way(p.image % 6, uv), p.image / 6, __VA_ARGS__)\n#define GATHER(uv) t.gather(s, way(p.image % 6, uv), p.image / 6)\n#define NEXT(uv, l) SAMPLE(uv, l)\n"
"#else\n#define T texture3d<float>\n#define DEEP(uv) float3(uv, (p.image + .5) / max(t.get_depth() >> p.level, 1u))\n#define READ t.read(uint3(at, p.image), p.level)\n#define SAMPLE(uv, ...) t.sample(s, DEEP(uv), __VA_ARGS__)\n#define GATHER(uv) t.sample(s, DEEP(uv), level(p.level))\n#define NEXT(uv, l) t.sample(s, DEEP(uv), l, int3(1, -1, 0))\n#endif\n"
"static float4 look(int what, uint2 at, constant P &p, T t, sampler s) { float2 uv = (float2(at) + .5 + p.move) / float2(p.w, p.h);\n"
"  return what == 0 ? READ : what == 1 ? SAMPLE(uv, level(p.lod)) : what == 2 ? GATHER(uv) : NEXT(uv, level(p.lod)); }\n"
"#define ALL(n) kernel void k##n(uint2 at [[thread_position_in_grid]], constant P &p [[buffer(0)]], device float4 *o [[buffer(1)]], T t [[texture(0)]], sampler s [[sampler(0)]]) { o[at.y * p.w + at.x] = look(n, at, p, t, s); }\\\n"
" fragment float4 f##n(float4 at [[position]], constant P &p [[buffer(0)]], T t [[texture(0)]], sampler s [[sampler(0)]]) { return look(n, uint2(at.xy), p, t, s); }\n"
"ALL(0) ALL(1) ALL(2) ALL(3)\n"
"vertex float4 v(uint i [[vertex_id]]) { return float4(i & 1 ? 3 : -1, i >> 1 ? 3 : -1, 0, 1); }\n"
"struct V { float4 p [[position]]; float size [[point_size]]; float4 c [[flat]]; };\n"
"vertex V points(uint i [[vertex_id]], constant P &p [[buffer(0)]], T t [[texture(0)]]) { uint2 at(i % p.w, i / p.w); return {float4((at.x + .5) / p.w * 2 - 1, 1 - (at.y + .5) / p.h * 2, 0, 1), 1, READ}; }\n"
"fragment float4 same(V in [[stage_in]]) { return in.c; }\n";
struct params { uint32_t w, h, image, level; float lod, move; };
enum { READ, SAMPLE, GATHER, NEXT, POINTS };
struct gpu { id<MTLDevice> d; id<MTLCommandQueue> q; id<MTLSamplerState> s[4]; NSMutableDictionary *kept; };
static struct gpu gpu(id<MTLDevice> d) {
    struct gpu g = {d, [d newCommandQueue], {}, [NSMutableDictionary new]};
    MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
    sd.mipFilter = MTLSamplerMipFilterNearest, g.s[0] = [d newSamplerStateWithDescriptor:sd];
    sd.minFilter = sd.magFilter = MTLSamplerMinMagFilterLinear, sd.mipFilter = MTLSamplerMipFilterLinear, sd.sAddressMode = MTLSamplerAddressModeRepeat;
    g.s[1] = [d newSamplerStateWithDescriptor:sd];
    sd = [MTLSamplerDescriptor new], sd.sAddressMode = sd.tAddressMode = MTLSamplerAddressModeClampToZero;
    g.s[2] = [d newSamplerStateWithDescriptor:sd];
    sd.sAddressMode = sd.tAddressMode = MTLSamplerAddressModeClampToBorderColor, sd.borderColor = MTLSamplerBorderColorOpaqueWhite;
    g.s[3] = [d newSamplerStateWithDescriptor:sd];
    return g;
}
static id pipeline(struct gpu *g, MTLTextureType type, int kernel, int what) {
    NSNumber *key = @(type * 100 + kernel * 10 + what);
    if (g->kept[key]) return g->kept[key];
    NSError *e = nil;
    id<MTLLibrary> l = g->kept[@(-(int)type)];
    if (!l) {
        MTLCompileOptions *how = [MTLCompileOptions new];
        how.preprocessorMacros = @{@"TYPE" : @(type)}, how.fastMathEnabled = NO;
        l = [g->d newLibraryWithSource:text options:how error:&e];
        if (!l) return printf("no library: %s\n", e.description.UTF8String), nil;
        g->kept[@(-(int)type)] = l;
    }
    id p;
    if (kernel) {
        p = [g->d newComputePipelineStateWithFunction:[l newFunctionWithName:[NSString stringWithFormat:@"k%d", what]] error:&e];
    } else {
        MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
        pd.vertexFunction = [l newFunctionWithName:what == POINTS ? @"points" : @"v"], pd.fragmentFunction = [l newFunctionWithName:what == POINTS ? @"same" : [NSString stringWithFormat:@"f%d", what]];
        pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA32Float;
        if (what == POINTS) pd.inputPrimitiveTopology = MTLPrimitiveTopologyClassPoint;
        p = [g->d newRenderPipelineStateWithDescriptor:pd error:&e];
    }
    if (!p) return printf("no pipeline: %s\n", e.description.UTF8String), nil;
    return g->kept[key] = p;
}
/* w x h results of four numbers */
static float *look(struct gpu *g, id<MTLTexture> t, MTLTextureType type, int kernel, int what, int smooth, struct params p) {
    id pso = pipeline(g, type, kernel, what);
    if (!pso) return NULL;
    const size_t n = (size_t)p.w * p.h * 16;
    id<MTLBuffer> o = [g->d newBufferWithLength:n options:MTLResourceStorageModeShared];
    id<MTLCommandBuffer> b = [g->q commandBuffer];
    if (kernel) {
        id<MTLComputeCommandEncoder> e = [b computeCommandEncoder];
        [e setComputePipelineState:pso], [e setTexture:t atIndex:0], [e setSamplerState:g->s[smooth] atIndex:0], [e setBytes:&p length:sizeof(p) atIndex:0], [e setBuffer:o offset:0 atIndex:1];
        [e dispatchThreads:MTLSizeMake(p.w, p.h, 1) threadsPerThreadgroup:MTLSizeMake(8, 8, 1)], [e endEncoding];
    } else {
        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA32Float width:p.w height:p.h mipmapped:NO];
        td.usage = MTLTextureUsageRenderTarget, td.storageMode = MTLStorageModePrivate;
        MTLRenderPassDescriptor *r = [MTLRenderPassDescriptor renderPassDescriptor];
        r.colorAttachments[0].texture = [g->d newTextureWithDescriptor:td], r.colorAttachments[0].loadAction = MTLLoadActionClear, r.colorAttachments[0].storeAction = MTLStoreActionStore;
        r.colorAttachments[0].clearColor = MTLClearColorMake(-77, -77, -77, -77);
        id<MTLRenderCommandEncoder> e = [b renderCommandEncoderWithDescriptor:r];
        [e setRenderPipelineState:pso];
        if (what == POINTS) {
            [e setVertexTexture:t atIndex:0], [e setVertexBytes:&p length:sizeof(p) atIndex:0];
            [e drawPrimitives:MTLPrimitiveTypePoint vertexStart:0 vertexCount:p.w * p.h];
        } else {
            [e setFragmentTexture:t atIndex:0], [e setFragmentSamplerState:g->s[smooth] atIndex:0], [e setFragmentBytes:&p length:sizeof(p) atIndex:0];
            [e drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        }
        [e endEncoding];
        id<MTLBlitCommandEncoder> c = [b blitCommandEncoder];
        [c copyFromTexture:r.colorAttachments[0].texture sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0) sourceSize:MTLSizeMake(p.w, p.h, 1) toBuffer:o destinationOffset:0 destinationBytesPerRow:p.w * 16 destinationBytesPerImage:n];
        [c endEncoding];
    }
    if (!finish(b, "the shader")) return NULL;
    return memcpy(malloc(n), o.contents, n);
}

/* ---- comparing ---- */
/* how far a GPU may be from the exact numbers: BC1 to BC3 are mixed in few bits, BC6H and BC7 are exact but for sRGB. Apple's GPU is up to
 * 1.7 steps of 255 and 2.1 of 127 away in BC4 and BC5; 'strict': the simulated Mali may not be. */
static float allowed(const struct format *f, float want, int strict) {
    switch (f->kind) {
    case 1: case 2: case 3: return f->srgb ? .015f : 2.1f / 255;
    case 4: case 5: return (strict ? 1.25f : 2.3f) / (f->sign ? 127 : 255);
    case 6: return fabsf(want) * 1e-3f + 1e-7f;
    default: return f->srgb ? .003f : .6f / 255;
    }
}
struct sum { long texels, wrong; double worst; int told, strict, ours; };
static void compare(struct sum *s, const struct format *f, const float *got, const float *want, int n, float more, const char *where) {
    if (!got || !want) { s->wrong++; return; }
    for (int i = 0; i < n; i++, s->texels++) {
        int bad = 0;
        for (int c = 0; c < 4; c++) {
            const float a = allowed(f, want[4 * i + c], s->strict) + more, off = fabsf(got[4 * i + c] - want[4 * i + c]);
            if (!(off <= a)) bad = 1;
            if (s->ours && got[4 * i + c] == 0 && signbit(got[4 * i + c])) bad = 1; /* our shader code never gives minus zero; a texture unit may */
            if (off / a > s->worst) s->worst = off / a;
        }
        s->wrong += bad;
        if (bad && s->told++ < 6) printf("  %s, pixel %d: %g %g %g %g instead of %g %g %g %g\n", where, i, got[4 * i], got[4 * i + 1], got[4 * i + 2], got[4 * i + 3], want[4 * i], want[4 * i + 1], want[4 * i + 2], want[4 * i + 3]);
    }
}
static float *decoded(const struct format *f, const struct shape *s, const uint8_t *all, int l, int i) {
    const int w = side(s->w, l), h = side(s->h, l);
    const uint8_t *b = image_at(f, s, all, l, i);
    float *o = malloc(16 * w * h);
    for (int y = 0; y < h; y++) for (int x = 0; x < w; x++) known(f, b + (y / 4 * up(w) + x / 4) * f->bytes, y % 4 * 4 + x % 4, o + 4 * (y * w + x));
    return o;
}
/* linear filter on one level: 'move' texels off the middle; repeats in x, clamps in y */
static float *filtered(const float *t, int w, int h, float move, float *most) {
    float *o = malloc(16 * w * h);
    for (int y = 0; y < h; y++) for (int x = 0; x < w; x++) for (int c = 0; c < 4; c++) {
        const int x1 = (x + 1) % w, y1 = y + 1 < h ? y + 1 : y;
        o[4 * (y * w + x) + c] = (t[4 * (y * w + x) + c] * (1 - move) + t[4 * (y * w + x1) + c] * move) * (1 - move) + (t[4 * (y1 * w + x) + c] * (1 - move) + t[4 * (y1 * w + x1) + c] * move) * move;
        *most = fmaxf(*most, fabsf(t[4 * (y * w + x) + c]));
    }
    return o;
}
static float *neighbor(const float *t, int w, int h) { /* the texel right and above; clamped: of the sampler with nearest */
    float *o = malloc(16 * w * h);
    for (int y = 0; y < h; y++) for (int x = 0; x < w; x++) memcpy(o + 4 * (y * w + x), t + 4 * ((y ? y - 1 : 0) * w + (x + 1 < w ? x + 1 : x)), 16);
    return o;
}

static int one_format(struct gpu *ours, struct gpu *apple, const struct format *f) {
    static const struct shape shapes[] = {
        {MTLTextureType2D, 64, 64, 1, 7}, {MTLTextureType2D, 1, 1, 1, 1}, {MTLTextureType2D, 3, 2, 1, 2}, {MTLTextureType2D, 10, 7, 1, 4}, {MTLTextureType2D, 17, 31, 1, 5}, {MTLTextureType2D, 5, 64, 1, 7},
        {MTLTextureType2DArray, 4, 4, 2, 3}, {MTLTextureType2DArray, 13, 9, 3, 4}, {MTLTextureTypeCube, 16, 16, 6, 5}, {MTLTextureTypeCube, 6, 6, 6, 3}, {MTLTextureTypeCubeArray, 6, 6, 12, 3}, {MTLTextureType3D, 10, 6, 5, 4},
    };
    struct sum unit = {}, code = {}, mixed = {}, against = {};
    unit.strict = code.strict = code.ours = apple != NULL;
    int bad = 0;
    char where[160];
    for (int k = 0; k < (int)(sizeof(shapes) / sizeof(shapes[0])); k++) @autoreleasepool {
        const struct shape *s = &shapes[k];
        reserved = s->w == 5;
        uint8_t *all = source(f, s);
        id<MTLTexture> t = nil;
        for (int way = 0; way < WAYS; way++) {
            id<MTLTexture> x = made(ours->d, ours->q, f, s, all, way);
            if (!x) { bad++, printf("  no %s texture of %dx%d, way %d\n", type_name(s->type), s->w, s->h, way); break; }
            bad += read_back(ours->d, ours->q, x, f, s, all, way != PRIVATE);
            if (way == k % WAYS) t = x;
        }
        if (!t) { free(all); continue; }
        /* our driver has the texture unit for these, with fragment functions; for all else shader code */
        struct sum *const sampled = s->type == MTLTextureType3D || s->type == MTLTextureTypeCubeArray ? &code : &unit;
        id<MTLTexture> theirs = apple && !(reserved && f->kind == 7) ? made(apple->d, apple->q, f, s, all, WHOLE) : nil;
        for (int l = 0; l < s->levels; l++) for (int i = 0; i < images(s, l); i++) {
            const int w = side(s->w, l), h = side(s->h, l), n = w * h;
            const struct params p = {w, h, i, l, l, 0};
            float *want = decoded(f, s, all, l, i), *got;
#define WHERE(what) (snprintf(where, sizeof(where), "%s %dx%d level %d image %d, %s", type_name(s->type), s->w, s->h, l, i, what), where)
#define LOOK(sum, kernel, what, name) got = look(ours, t, s->type, kernel, what, 0, p), compare(&sum, f, got, want, n, 0, WHERE(name)), free(got)
            LOOK(*(s->type == MTLTextureType2D ? &unit : &code), 0, READ, "fragment read()");
            LOOK(*sampled, 0, SAMPLE, "fragment sample()");
            LOOK(code, 1, READ, "kernel read()");
            LOOK(code, 1, SAMPLE, "kernel sample()");
            if (n <= 256) { LOOK(code, 0, POINTS, "vertex read()"); }
            if (theirs) got = look(apple, theirs, s->type, 0, SAMPLE, 0, p), compare(&against, f, got, want, n, 0, WHERE("this Mac's GPU")), free(got);
            if (!cubes(s) && s->type != MTLTextureType3D) {
                float *next = neighbor(want, w, h);
                for (int kernel = 0; kernel < 2; kernel++) got = look(ours, t, s->type, kernel, NEXT, 0, p), compare(&code, f, got, next, n, 0, WHERE("the texel next to it")), free(got);
                free(next);
                /* half way between texels would leave it to the GPU's rounding which ones are gathered */
                float most = 0, *mix = filtered(want, w, h, .25f, &most);
                struct params q = p;
                q.move = .25f;
                for (int kernel = 0; kernel < 2; kernel++) got = look(ours, t, s->type, kernel, SAMPLE, 1, q), compare(&mixed, f, got, mix, n, most * .006f, WHERE("linear filter")), free(got);
                free(mix);
            }
            /* what has no simple known value: between two levels, across a cube's edges, gather */
            if (theirs) {
                struct params q = p;
                q.move = .25f, q.lod = l + .5f;
                float most = 0;
                for (int c = 0; c < 4 * n; c++) most = fmaxf(most, fabsf(want[c]));
                for (int a = 0; a < images(s, l); a++) for (int m = l; m < s->levels && m < l + 2 && a < images(s, m); m++) {
                    float *z = decoded(f, s, all, m, a);
                    for (int c = 0; c < 4 * side(s->w, m) * side(s->h, m); c++) most = fmaxf(most, fabsf(z[c]));
                    free(z);
                }
                for (int kernel = 0; kernel < 2; kernel++) {
                    /* the cube's corners: three texels meet there, and GPUs mix them in ways of their own */
                    float *a = look(apple, theirs, s->type, kernel, SAMPLE, 1, q), *o = look(ours, t, s->type, kernel, SAMPLE, 1, q);
                    if (a && o && cubes(s)) for (int c = 0; c < 4; c++) memcpy(o + 4 * ((c & 1 ? w - 1 : 0) + (c >> 1 ? h - 1 : 0) * w), a + 4 * ((c & 1 ? w - 1 : 0) + (c >> 1 ? h - 1 : 0) * w), 16);
                    if (!cubes(s) || w > 3) compare(&mixed, f, o, a, n, most * .012f, WHERE("levels mixed"));
                    free(a), free(o);
                    for (int edge = 2; edge < 4 && s->type == MTLTextureType2D && !l; edge++) { /* the border's color: a third of the picture is beside the texture */
                        struct params r = p;
                        r.move = w / 3 + 1;
                        a = look(apple, theirs, s->type, kernel, SAMPLE, edge, r), o = look(ours, t, s->type, kernel, SAMPLE, edge, r);
                        compare(&mixed, f, o, a, n, 1.f / 255, WHERE(edge == 2 ? "clamp to zero" : "white border")), free(a), free(o);
                    }
                    if (l || s->type == MTLTextureType3D) continue;
                    a = look(apple, theirs, s->type, kernel, GATHER, 1, q), o = look(ours, t, s->type, kernel, GATHER, 1, q);
                    if (a && o && cubes(s)) for (int c = 0; c < 4; c++) memcpy(o + 4 * ((c & 1 ? w - 1 : 0) + (c >> 1 ? h - 1 : 0) * w), a + 4 * ((c & 1 ? w - 1 : 0) + (c >> 1 ? h - 1 : 0) * w), 16);
                    compare(&mixed, f, o, a, n, 0, WHERE("gather")), free(a), free(o);
                }
            }
            free(want);
        }
        /* views: the twin format, and one level of one image */
        id<MTLTexture> v = [t newTextureViewWithPixelFormat:f->twin];
        const struct format *z = twin_of(f);
        const int l = s->levels > 1, i = images(s, l) - 1, w = side(s->w, l), h = side(s->h, l);
        const struct params p = {w, h, i, l, l, 0}, first = {w, h, 0, 0, 0, 0};
        if (!v || v.pixelFormat != f->twin) bad++, printf("  no view of the other format\n");
        for (int kernel = 0; v && kernel < 2; kernel++) {
            float *want = decoded(z, s, all, l, i), *got = look(ours, v, s->type, kernel, SAMPLE, 0, p);
            compare(kernel ? &code : sampled, z, got, want, w * h, 0, WHERE("as the other format")), free(got), free(want);
        }
        if (s->type != MTLTextureType3D) {
            v = [t newTextureViewWithPixelFormat:f->f textureType:MTLTextureType2D levels:NSMakeRange(l, 1) slices:NSMakeRange(i, 1)];
            if (!v || v.width != (NSUInteger)w || v.height != (NSUInteger)h) bad++, printf("  no view of one level\n");
            const struct shape one = {MTLTextureType2D, w, h, 1, 1};
            if (v) bad += read_back(ours->d, ours->q, v, f, &one, image_at(f, s, all, l, i), 1);
            for (int kernel = 0; v && kernel < 2; kernel++) {
                float *want = decoded(f, s, all, l, i), *got = look(ours, v, MTLTextureType2D, kernel, SAMPLE, 0, first);
                compare(kernel ? &code : &unit, f, got, want, w * h, 0, WHERE("a view of it")), free(got), free(want);
            }
        }
        const MTLSizeAndAlign a = [ours->d heapTextureSizeAndAlignWithDescriptor:describe(f, s)];
        size_t least = 0;
        for (int m = 0; m < s->levels; m++) least += level_bytes(f, s, m) * images(s, m);
        if (a.size < least || !a.align || (a.align & (a.align - 1))) bad++, printf("  a heap is told %lu bytes for %lu\n", (unsigned long)a.size, (unsigned long)least);
        free(all);
    }
    reserved = 0;
    /* one that another process could open */
    const struct shape s = {MTLTextureType2D, 10, 7, 1, 1};
    uint8_t *all = source(f, &s);
    MTLTextureDescriptor *td = describe(f, &s);
    td.storageMode = MTLStorageModePrivate;
    id<MTLTexture> t = [ours->d newSharedTextureWithDescriptor:td], u = nil;
#ifdef DEVICE
    if (t) u = [ours->d newSharedTextureWithHandle:[t newSharedTextureHandle]];
#else /* a handle looks for its GPU among those of the system */
    if (t) u = [ours->d newTextureWithDescriptor:td iosurface:t.iosurface plane:0];
#endif
    if (!t) printf("  none made\n");
    if (!u || u.width != 10 || u.height != 7 || u.pixelFormat != f->f) {
        bad++, printf("  no shared texture\n");
    } else {
        id<MTLBuffer> m = [ours->d newBufferWithBytes:all length:level_bytes(f, &s, 0) options:MTLResourceStorageModeShared];
        id<MTLCommandBuffer> b = [ours->q commandBuffer];
        id<MTLBlitCommandEncoder> e = [b blitCommandEncoder];
        [e copyFromBuffer:m sourceOffset:0 sourceBytesPerRow:3 * f->bytes sourceBytesPerImage:6 * f->bytes sourceSize:MTLSizeMake(10, 7, 1) toTexture:t destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(0, 0, 0)], [e endEncoding];
        bad += !finish(b, "the copy into the shared texture");
        const struct params p = {10, 7, 0, 0, 0, 0};
        for (int kernel = 0; kernel < 2; kernel++) {
            float *want = decoded(f, &s, all, 0, 0), *got = look(ours, u, MTLTextureType2D, kernel, SAMPLE, 0, p);
            compare(kernel ? &code : &unit, f, got, want, 70, 0, "shared texture"), free(got), free(want);
        }
    }
    free(all);
    const int ok = !bad && !unit.wrong && !code.wrong && !mixed.wrong && !against.wrong;
    printf("%-12s texture unit %ld texels, %ld wrong, %.2f of what is allowed; shader code %ld, %ld, %.2f; filtered %ld, %ld, %.2f; %s%ld, %ld, %.2f; other faults %d: %s\n", f->name, unit.texels, unit.wrong, unit.worst, code.texels, code.wrong, code.worst,
        mixed.texels, mixed.wrong, mixed.worst, apple ? "this Mac's GPU " : "no other GPU ", against.texels, against.wrong, against.worst, bad, ok ? "PASSED" : "FAILED");
    return !ok;
}

/* MetalKit's texture loader takes the blocks from a KTX file, all levels */
static int loader(id<MTLDevice> d) {
    static const struct { const char *name; uint32_t gl; } kinds[] = {{"BC1", 0x83f1}, {"BC2", 0x83f2}, {"BC3", 0x83f3}, {"BC4", 0x8dbb}, {"BC4 signed", 0x8dbc}, {"BC5", 0x8dbd}, {"BC5 signed", 0x8dbe}, {"BC6H signed", 0x8e8e}, {"BC6H", 0x8e8f}, {"BC7", 0x8e8c}, {"BC7 sRGB", 0x8e8d}};
    MTKTextureLoader *from = [[MTKTextureLoader alloc] initWithDevice:d];
    const struct shape s = {MTLTextureType2D, 64, 32, 1, 7};
    int bad = 0;
    for (int k = 0; k < (int)(sizeof(kinds) / sizeof(kinds[0])); k++) @autoreleasepool {
        const struct format *f = formats;
        while (strcmp(f->name, kinds[k].name)) f++;
        uint8_t *all = source(f, &s);
        const uint32_t head[] = {0x58544bab, 0xbb313120, 0x0a1a0a0d, 0x04030201, 0, 1, 0, kinds[k].gl, 0x1908, s.w, s.h, 0, 0, 1, s.levels, 0};
        NSMutableData *file = [NSMutableData dataWithBytes:head length:sizeof(head)];
        for (int l = 0; l < s.levels; l++) {
            const uint32_t n = level_bytes(f, &s, l);
            [file appendBytes:&n length:4], [file appendBytes:image_at(f, &s, all, l, 0) length:n];
        }
        NSError *e = nil;
        id<MTLTexture> t = [from newTextureWithData:file options:@{MTKTextureLoaderOptionTextureStorageMode : @(MTLStorageModeShared)} error:&e];
        if (!t) bad++, printf("  %s: %s\n", f->name, e.localizedDescription.UTF8String);
        else if (t.pixelFormat != f->f || t.width != 64 || t.height != 32 || t.mipmapLevelCount != 7) bad++, printf("  %s: format %lu, %lux%lu, %lu levels\n", f->name, (unsigned long)t.pixelFormat, (unsigned long)t.width, (unsigned long)t.height, (unsigned long)t.mipmapLevelCount);
        else bad += read_back(d, [d newCommandQueue], t, f, &s, all, 1);
        free(all);
    }
    printf("MetalKit's texture loader: %s\n", bad ? "FAILED" : "PASSED");
    return bad;
}

/* what is asked before, and what Metal has not */
static int answers(id<MTLDevice> d) {
    int bad = 0;
#define EXPECT(x, name) do { const int ok = !!(x); bad += !ok; if (!ok) printf("  wrong: %s\n", name); } while (0)
    EXPECT(d.supportsBCTextureCompression, "supportsBCTextureCompression");
    MTLTextureDescriptor *t = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBC7_RGBAUnorm width:16 height:16 mipmapped:NO];
    t.usage = MTLTextureUsageShaderRead | MTLTextureUsagePixelFormatView, t.storageMode = MTLStorageModeShared;
    id<MTLTexture> x = [d newTextureWithDescriptor:t];
    EXPECT(x, "a BC7 texture");
#ifndef DEVICE /* Metal's own checks could end the program there */
    EXPECT(![x newTextureViewWithPixelFormat:MTLPixelFormatBC3_RGBA], "no view of BC7 as BC3");
    EXPECT(![x newTextureViewWithPixelFormat:MTLPixelFormatRGBA32Uint], "no view of BC7 as numbers");
    t.textureType = MTLTextureType1D, t.height = 1;
    EXPECT(![d newTextureWithDescriptor:t], "no 1D texture");
#endif
    printf("answers: %s\n", bad ? "FAILED" : "PASSED");
    return bad;
}
int main(int argc, char **argv) {
    int bad = 0;
    setvbuf(stdout, NULL, _IOLBF, 0), setenv("MALUM_G77_APP", "1", 0);
    @autoreleasepool {
#ifdef DEVICE
        NSBundle *b = argc > 1 && strstr(argv[1], ".bundle") ? [NSBundle bundleWithPath:@(argv[1])] : nil;
        if (b) argc--, argv++;
        id<MTLDevice> d = !b ? MTLCreateSystemDefaultDevice() : [b load] ? [[b.principalClass alloc] initWithAcceleratorPort:host_service()] : nil;
        const char *only = argc > 1 ? argv[1] : NULL;
#else
        NSBundle *b = [NSBundle bundleWithPath:@(argc > 1 ? argv[1] : "")];
        id<MTLDevice> d = [b load] ? [[b.principalClass alloc] initWithAcceleratorPort:host_service()] : nil;
        const char *only = argc > 2 ? argv[2] : NULL;
#endif
        if (!d) return printf("no GPU\n"), 2;
        printf("%s\n", d.name.UTF8String);
        struct gpu ours = gpu(d), *apple = NULL;
#ifndef DEVICE
        struct gpu mac = gpu(MTLCreateSystemDefaultDevice());
        apple = &mac;
#endif
        if (!only) bad += answers(d);
        if (!only || !strcmp(only, "loader")) {
#ifndef DEVICE
            if (loader(mac.d)) printf("(that was this Mac's own GPU: the test is wrong)\n"), bad++;
#endif
            bad += loader(d);
        }
        for (int i = 0; i < FORMATS; i++) if (!only || !strcmp(only, formats[i].name)) @autoreleasepool { bad += one_format(&ours, apple, &formats[i]); }
        printf("%s\n", bad ? "FAILED" : "ALL PASSED");
    }
    return bad != 0;
}

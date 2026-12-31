/* Encoders that record their calls until the command buffer may run, and parallel render encoders.
 * Part of MalumV3DMetal.m, which is compiled as a whole. */
/* =========================================================================
 * Deferred command buffer execution (applications)
 *
 * All encoders of an application record, and the work runs in -commit (rv_cb_records). Without that ("atcommit" in malum_off)
 * the work of an application command buffer runs while it is encoded (each encoder at
 * -endEncoding: synchronous V3D jobs). That cannot honour -encodeWaitForEvent:value: for a value
 * the event has not reached yet: the work after the wait may only start once the event gets there,
 * which is usually after -commit (the CPU or another command buffer signals it). From such a wait
 * on, the command buffer records its work instead: every encoder it hands out is a
 * MalumV3DRecEncoder, which keeps the frequent calls as words and each other one as an NSInvocation (with copies of the arrays and
 * bytes its pointer arguments point to), and waits and signals become ops in encoding order. After
 * -commit the queue runs the recorded command buffers in the order of -enqueue, or of -commit (rv_q_run): a wait that is
 * not satisfied yet parks the queue until the event reaches the value (rv_event_when), each
 * recorded encoder is replayed on a real encoder, then the command buffer is scheduled and
 * completed (handlers, presentDrawable:, status) as one that ran at -commit. Command buffers of a
 * queue with such pending work record too, so queue order holds. WindowServer never defers.
 * ========================================================================= */
@interface MalumV3DRecEncoder : NSObject {
  @public
    MalumV3DCommandBuffer *_cb; /* not retained: the command buffer's ops hold the recorder */
    int _kind;                  /* 0 blit, 1 compute, 2 render */
    id _desc;                   /* render: a copy of the pass descriptor */
    id *_inv;
    NSUInteger _ninv, _capInv;
    void **_mem; /* copies of what pointer arguments point to */
    NSUInteger _nmem, _capMem;
    id *_ids; /* retained objects of id-array arguments */
    NSUInteger _nids, _capIds;
    NSString *_label;
    char _err[240];
    BOOL _ended;
    /* the calls in order: a head (enum rv_rec_code, words that follow, which of the first 16 are retained objects), then the
     * arguments. The frequent ones as they are, the others as the number of an invocation. */
    uint64_t *_ops;
    NSUInteger _nops, _capOps;
    /* a parallel render encoder: _ids are its sub-encoders in order and its store actions; the draw state goes back to
     * a new encoder's before each of the first _nsubs, but the first */
    BOOL _merged;
    NSUInteger _nsubs;
    NSUInteger _dispType; /* compute: the MTLDispatchType it was made with */
}
@end
static void rv_rec_set_dispatch_type(id r, NSUInteger dt) {
    if (r && malum_is_cls(r, "MalumV3DRecEncoder")) ((MalumV3DRecEncoder *)r)->_dispType = dt;
}

static Class rv_rec_real_class(int kind) {
    const char *n = kind == 0   ? "MalumV3DBlitCommandEncoder"
                    : kind == 1 ? "MalumV3DComputeCommandEncoder"
                                : "MalumV3DAppRenderEncoder";
    return (Class)objc_getClass(n);
}
static BOOL rv_rec_grow(void ***arr, NSUInteger *n, NSUInteger *cap) {
    if (*n < *cap) return YES;
    NSUInteger c = *cap ? *cap * 2 : 32;
    void **a = (void **)realloc(*arr, c * sizeof(void *));
    if (!a) return NO;
    *arr = a;
    *cap = c;
    return YES;
}
static const char *rv_chr(const char *s, char c) {
    for (; s && *s; ++s)
        if (*s == c) return s;
    return NULL;
}
static int rv_has_suffix(const char *s, size_t n, const char *suf) {
    const size_t m = strlen(suf);
    return n >= m && memcmp(s + n - m, suf, m) == 0;
}
/* Element size and count of the array a pointer argument (index idx) of a recorded encoder call
 * points to. Metal names them regularly: "...Bytes:length:", "...Buffers:offsets:(attributeStrides:)
 * withRange:", "...Textures:withRange:", "...SamplerStates:(lodMinClamps:lodMaxClamps:)withRange:",
 * "setViewports:count:", "setScissorRects:count:", "useResources:count:...", "useHeaps:count:...",
 * "memoryBarrierWithResources:count:...". Anything else is not recorded (reported). */
static BOOL rv_rec_ptr_arg(id inv, SEL sel, NSUInteger idx, NSUInteger nargs, size_t *elem, size_t *count,
                           BOOL *ids) {
    const char *name = sel ? sel_getName(sel) : "";
    const char *pc[16];
    size_t pl[16];
    NSUInteger np = 0;
    for (const char *p = name; *p && np < 16;) {
        const char *c = rv_chr(p, ':');
        if (!c) break;
        pc[np] = p;
        pl[np] = (size_t)(c - p);
        ++np;
        p = c + 1;
    }
    if (idx < 2 || idx - 2 >= np || np + 2 != nargs) return NO;
    const char *s = pc[idx - 2];
    const size_t n = pl[idx - 2];
    *ids = NO;
    *elem = 0;
    *count = 0;
    if (rv_has_suffix(s, n, "Bytes") || rv_has_suffix(s, n, "bytes")) {
        if (idx - 1 >= np || pl[idx - 1] != 6 || memcmp(pc[idx - 1], "length", 6) != 0) return NO;
        NSUInteger len = 0;
        [inv getArgument:&len atIndex:(NSInteger)idx + 1];
        *elem = 1;
        *count = len;
        return YES;
    }
    if (rv_has_suffix(s, n, "Buffers") || rv_has_suffix(s, n, "Textures") ||
        rv_has_suffix(s, n, "SamplerStates") || rv_has_suffix(s, n, "Resources") ||
        rv_has_suffix(s, n, "resources") || rv_has_suffix(s, n, "Heaps") || rv_has_suffix(s, n, "heaps")) {
        *elem = sizeof(id);
        *ids = YES;
    } else if (rv_has_suffix(s, n, "offsets") || rv_has_suffix(s, n, "Strides")) {
        *elem = sizeof(NSUInteger);
    } else if (rv_has_suffix(s, n, "Clamps")) {
        *elem = sizeof(float);
    } else if (rv_has_suffix(s, n, "Viewports")) {
        *elem = sizeof(MTLViewport);
    } else if (rv_has_suffix(s, n, "ScissorRects")) {
        *elem = sizeof(MTLScissorRect);
    } else if (rv_has_suffix(s, n, "viewMappings")) { /* setVertexAmplificationCount:viewMappings: */
        *elem = sizeof(MTLVertexAmplificationViewMapping);
        [inv getArgument:count atIndex:2];
        return YES;
    } else {
        return NO;
    }
    for (NSUInteger k = 0; k < np; ++k) {
        if (pl[k] == 9 && memcmp(pc[k], "withRange", 9) == 0) {
            NSRange r = {0, 0};
            [inv getArgument:&r atIndex:(NSInteger)k + 2];
            *count = r.length;
            return YES;
        }
        if (pl[k] == 5 && memcmp(pc[k], "count", 5) == 0) {
            NSUInteger c = 0;
            [inv getArgument:&c atIndex:(NSInteger)k + 2];
            *count = c;
            return YES;
        }
    }
    return NO;
}

enum rv_rec_code {
    RV_REC_CALL, /* an invocation */
    RV_REC_PIPELINE,
    RV_REC_DEPTH_STENCIL,
    RV_REC_VIEWPORT,
    RV_REC_SCISSOR,
    RV_REC_CULL,
    RV_REC_WINDING,
    RV_REC_STENCIL_REF,
    RV_REC_VBUFFER,
    RV_REC_FBUFFER,
    RV_REC_VOFFSET,
    RV_REC_FOFFSET,
    RV_REC_VBYTES,
    RV_REC_FBYTES,
    RV_REC_VTEXTURE,
    RV_REC_FTEXTURE,
    RV_REC_VSAMPLER,
    RV_REC_FSAMPLER,
    RV_REC_VSAMPLER_LOD,
    RV_REC_FSAMPLER_LOD,
    RV_REC_DRAW,
    RV_REC_DRAW_INDEXED,
    RV_REC_USE,
    RV_REC_USE_STAGES,
    RV_REC_CPIPELINE,
    RV_REC_CBUFFER,
    RV_REC_COFFSET,
    RV_REC_CBYTES,
    RV_REC_CTEXTURE,
    RV_REC_CSAMPLER,
    RV_REC_GROUPS,
    RV_REC_THREADS,
    RV_REC_FILL_MODE,
    RV_REC_LINE_WIDTH,
    RV_REC_PROVOKING,
    RV_REC_RESTART,
    RV_REC_DEPTH_CLIP,
    RV_REC_DEPTH_BIAS,
    RV_REC_BLEND_COLOR,
    RV_REC_STENCIL_REFS,
    RV_REC_COLOR_STORE,
    RV_REC_DEPTH_STORE,
    RV_REC_STENCIL_STORE,
};
/* Room for the arguments of one more call; NULL: not recorded, with the reason kept. */
static uint64_t *rv_rec_put(MalumV3DRecEncoder *r, enum rv_rec_code code, unsigned objects,
                            NSUInteger words) {
    if (r->_ended) {
        [r rvRecFail:"recorded encoder: a call after -endEncoding is ignored"];
        return NULL;
    }
    if (words >= 1u << 30) {
        [r rvRecFail:"recorded encoder: argument too large"];
        return NULL;
    }
    if (r->_capOps - r->_nops < words + 1) {
        NSUInteger cap = r->_capOps ? 2 * r->_capOps : 512;
        while (cap - r->_nops < words + 1)
            cap *= 2;
        uint64_t *ops = realloc(r->_ops, cap * sizeof(*ops));
        if (!ops) {
            [r rvRecFail:"recorded encoder: out of memory"];
            return NULL;
        }
        r->_ops = ops;
        r->_capOps = cap;
    }
    uint64_t *w = r->_ops + r->_nops;
    w[0] = (uint64_t)code | (uint64_t)objects << 16 | (uint64_t)words << 32;
    r->_nops += words + 1;
    return w + 1;
}
static void rv_rec_bytes(MalumV3DRecEncoder *r, enum rv_rec_code code, const void *p, NSUInteger len,
                         NSUInteger idx) {
    uint64_t *w = rv_rec_put(r, code, 0, 3 + (p ? len / 8 + (len % 8 != 0) : 0));
    if (!w) return;
    w[0] = len;
    w[1] = idx;
    w[2] = p != NULL;
    if (p) memcpy(w + 3, p, len);
}
static inline uint64_t rv_rec_floats(float a, float b) {
    const float f[2] = {a, b};
    uint64_t w;
    memcpy(&w, f, sizeof(w));
    return w;
}
/* the calls of r on the encoder that does the work */
static void rv_rec_play(MalumV3DRecEncoder *r, id to) {
    MalumV3DAppRenderEncoder *e = to;
    MalumV3DComputeCommandEncoder *c = to;
#define RV_O(i) ((id)(uintptr_t)w[i])
    for (NSUInteger at = 0; at < r->_nops; at += 1 + (NSUInteger)(r->_ops[at] >> 32)) {
        const uint64_t *w = r->_ops + at + 1;
        float f[2];
        switch ((enum rv_rec_code)(r->_ops[at] & 0xffff)) {
        case RV_REC_CALL:
            [r->_inv[w[0]] invokeWithTarget:to];
            break;
        case RV_REC_PIPELINE:
            [e setRenderPipelineState:RV_O(0)];
            break;
        case RV_REC_DEPTH_STENCIL:
            [e setDepthStencilState:RV_O(0)];
            break;
        case RV_REC_VIEWPORT: {
            MTLViewport v;
            memcpy(&v, w, sizeof(v));
            [e setViewport:v];
            break;
        }
        case RV_REC_SCISSOR: {
            MTLScissorRect v;
            memcpy(&v, w, sizeof(v));
            [e setScissorRect:v];
            break;
        }
        case RV_REC_CULL:
            [e setCullMode:w[0]];
            break;
        case RV_REC_WINDING:
            [e setFrontFacingWinding:w[0]];
            break;
        case RV_REC_STENCIL_REF:
            [e setStencilReferenceValue:(uint32_t)w[0]];
            break;
        case RV_REC_VBUFFER:
            [e setVertexBuffer:RV_O(0) offset:w[1] atIndex:w[2]];
            break;
        case RV_REC_FBUFFER:
            [e setFragmentBuffer:RV_O(0) offset:w[1] atIndex:w[2]];
            break;
        case RV_REC_VOFFSET:
            [e setVertexBufferOffset:w[0] atIndex:w[1]];
            break;
        case RV_REC_FOFFSET:
            [e setFragmentBufferOffset:w[0] atIndex:w[1]];
            break;
        case RV_REC_VBYTES:
            [e setVertexBytes:w[2] ? w + 3 : NULL length:w[0] atIndex:w[1]];
            break;
        case RV_REC_FBYTES:
            [e setFragmentBytes:w[2] ? w + 3 : NULL length:w[0] atIndex:w[1]];
            break;
        case RV_REC_VTEXTURE:
            [e setVertexTexture:RV_O(0) atIndex:w[1]];
            break;
        case RV_REC_FTEXTURE:
            [e setFragmentTexture:RV_O(0) atIndex:w[1]];
            break;
        case RV_REC_VSAMPLER:
            [e setVertexSamplerState:RV_O(0) atIndex:w[1]];
            break;
        case RV_REC_FSAMPLER:
            [e setFragmentSamplerState:RV_O(0) atIndex:w[1]];
            break;
        case RV_REC_VSAMPLER_LOD:
            memcpy(f, w + 1, sizeof(f));
            [e setVertexSamplerState:RV_O(0) lodMinClamp:f[0] lodMaxClamp:f[1] atIndex:w[2]];
            break;
        case RV_REC_FSAMPLER_LOD:
            memcpy(f, w + 1, sizeof(f));
            [e setFragmentSamplerState:RV_O(0) lodMinClamp:f[0] lodMaxClamp:f[1] atIndex:w[2]];
            break;
        case RV_REC_DRAW:
            [e drawPrimitives:w[0] vertexStart:w[1] vertexCount:w[2] instanceCount:w[3] baseInstance:w[4]];
            break;
        case RV_REC_DRAW_INDEXED:
            [e drawIndexedPrimitives:w[1]
                          indexCount:w[2]
                           indexType:w[3]
                         indexBuffer:RV_O(0)
                   indexBufferOffset:w[4]
                       instanceCount:w[5]
                          baseVertex:(NSInteger)w[6]
                        baseInstance:w[7]];
            break;
        case RV_REC_USE:
            [e useResource:RV_O(0) usage:w[1]];
            break;
        case RV_REC_USE_STAGES:
            [e useResource:RV_O(0) usage:w[1] stages:w[2]];
            break;
        case RV_REC_CPIPELINE:
            [c setComputePipelineState:RV_O(0)];
            break;
        case RV_REC_CBUFFER:
            [c setBuffer:RV_O(0) offset:w[1] atIndex:w[2]];
            break;
        case RV_REC_COFFSET:
            [c setBufferOffset:w[0] atIndex:w[1]];
            break;
        case RV_REC_CBYTES:
            [c setBytes:w[2] ? w + 3 : NULL length:w[0] atIndex:w[1]];
            break;
        case RV_REC_CTEXTURE:
            [c setTexture:RV_O(0) atIndex:w[1]];
            break;
        case RV_REC_CSAMPLER:
            [c setSamplerState:RV_O(0) atIndex:w[1]];
            break;
        case RV_REC_GROUPS:
            [c dispatchThreadgroups:(MTLSize){w[0], w[1], w[2]}
                threadsPerThreadgroup:(MTLSize){w[3], w[4], w[5]}];
            break;
        case RV_REC_THREADS:
            [c dispatchThreads:(MTLSize){w[0], w[1], w[2]} threadsPerThreadgroup:(MTLSize){w[3], w[4], w[5]}];
            break;
        case RV_REC_FILL_MODE:
            [e setTriangleFillMode:w[0]];
            break;
        case RV_REC_LINE_WIDTH:
            memcpy(f, w, sizeof(f));
            [e setLineWidth:f[0]];
            break;
        case RV_REC_PROVOKING:
            [e setProvokingVertexMode:w[0]];
            break;
        case RV_REC_RESTART:
            [e setPrimitiveRestartEnabled:w[0] != 0 index:w[1]];
            break;
        case RV_REC_DEPTH_CLIP:
            [e setDepthClipMode:w[0]];
            break;
        case RV_REC_DEPTH_BIAS: {
            float v[4];
            memcpy(v, w, sizeof(v));
            [e setDepthBias:v[0] slopeScale:v[1] clamp:v[2]];
            break;
        }
        case RV_REC_BLEND_COLOR: {
            float v[4];
            memcpy(v, w, sizeof(v));
            [e setBlendColorRed:v[0] green:v[1] blue:v[2] alpha:v[3]];
            break;
        }
        case RV_REC_STENCIL_REFS:
            [e setStencilFrontReferenceValue:(uint32_t)w[0] backReferenceValue:(uint32_t)w[1]];
            break;
        case RV_REC_COLOR_STORE:
            [e setColorStoreAction:w[0] atIndex:w[1]];
            break;
        case RV_REC_DEPTH_STORE:
            [e setDepthStoreAction:w[0]];
            break;
        case RV_REC_STENCIL_STORE:
            [e setStencilStoreAction:w[0]];
            break;
        }
    }
#undef RV_O
}

/* What the recording holds goes. Once it has been played nobody needs it, but the encoder itself can live on: it is autoreleased,
 * and a program in C++ that draws with Apple's OpenGL has no autorelease pool around its frames. Then each texture and buffer that
 * was ever bound stayed until the program ended. (tests/g77/opengl.m memory) */
static void rv_rec_forget(MalumV3DRecEncoder *r) {
    for (NSUInteger at = 0; at < r->_nops; at += 1 + (NSUInteger)(r->_ops[at] >> 32))
        for (unsigned objects = (unsigned)(r->_ops[at] >> 16) & 0xffff, i = 0; objects; objects >>= 1, ++i)
            if (objects & 1) [(id)(uintptr_t)r->_ops[at + 1 + i] release];
    free(r->_ops);
    for (NSUInteger i = 0; i < r->_ninv; ++i)
        [r->_inv[i] release];
    for (NSUInteger i = 0; i < r->_nids; ++i) {
        if (r->_merged) rv_rec_forget((MalumV3DRecEncoder *)r->_ids[i]);
        [r->_ids[i] release];
    }
    for (NSUInteger i = 0; i < r->_nmem; ++i)
        free(r->_mem[i]);
    free(r->_inv);
    free(r->_ids);
    free(r->_mem);
    if (r->_desc) [r->_desc release];
    r->_ops = NULL, r->_inv = NULL, r->_ids = NULL, r->_mem = NULL, r->_desc = nil;
    r->_nops = r->_capOps = r->_ninv = r->_capInv = r->_nids = r->_capIds = r->_nmem = r->_capMem = 0;
}

@implementation MalumV3DRecEncoder
- (void)dealloc {
    rv_rec_forget(self);
    if (_label) [_label release];
    [super dealloc];
}
- (uint64_t)globalTraceObjectID {
    return (uint64_t)(uintptr_t)self;
}
- (id)device {
    return _cb ? (id)_cb->_device : nil;
}
- (NSUInteger)dispatchType {
    return _dispType;
}
/* 32 if the pass gives none, as from the encoder that does the work */
- (NSUInteger)tileWidth {
    return rv_msg_u(_desc, @selector(tileWidth), 0) ?: 32u;
}
- (NSUInteger)tileHeight {
    return rv_msg_u(_desc, @selector(tileHeight), 0) ?: 32u;
}
- (NSString *)label {
    return _label;
}
- (void)setLabel:(NSString *)l {
    if (l) [l retain];
    if (_label) [_label release];
    _label = l;
}
- (BOOL)conformsToProtocol:(Protocol *)aProtocol {
    const char *pn = aProtocol ? protocol_getName(aProtocol) : "";
    const char *mine = _kind == 0   ? "MTLBlitCommandEncoder"
                       : _kind == 1 ? "MTLComputeCommandEncoder"
                                    : "MTLRenderCommandEncoder";
    if (pn && (strcmp(pn, mine) == 0 || strcmp(pn, "MTLCommandEncoder") == 0)) return YES;
    return [super conformsToProtocol:aProtocol];
}
/* What AppleMetalOpenGLRenderer asks of an encoder besides. */
- (id)commandBuffer {
    return _cb;
}
- (void)enableNullBufferBinds:(BOOL)on {
    (void)on; /* a kernel may always go without a buffer here */
}
- (void)setCommandDataCorruptModeSPI:(NSUInteger)mode {
    (void)mode;
}
/* glBlitFramebuffer from the targets with samples that this encoder draws to. The pass begins when the encoder's work
 * runs, so its descriptor can still take them; the store action follows by itself. */
static void rv_rec_resolve(MalumV3DRecEncoder *r, id attachment, id texture, NSUInteger slice, NSUInteger plane,
                           NSUInteger level) {
    if (r->_kind != 2 || !attachment) return;
    void (*number)(id, SEL, NSUInteger) = (void (*)(id, SEL, NSUInteger))objc_msgSend;
    ((void (*)(id, SEL, id))objc_msgSend)(attachment, @selector(setResolveTexture:), texture);
    number(attachment, @selector(setResolveSlice:), slice);
    number(attachment, @selector(setResolveDepthPlane:), plane);
    number(attachment, @selector(setResolveLevel:), level);
}
- (void)setColorResolveTexture:(id)t slice:(NSUInteger)s depthPlane:(NSUInteger)p level:(NSUInteger)l atIndex:(NSUInteger)i {
    id all = _desc ? ((id(*)(id, SEL))objc_msgSend)(_desc, @selector(colorAttachments)) : nil;
    rv_rec_resolve(self, all && i < 8 ? ((id(*)(id, SEL, NSUInteger))objc_msgSend)(all, @selector(objectAtIndexedSubscript:), i) : nil, t, s, p, l);
}
- (void)setDepthResolveTexture:(id)t slice:(NSUInteger)s depthPlane:(NSUInteger)p level:(NSUInteger)l {
    rv_rec_resolve(self, _desc ? ((id(*)(id, SEL))objc_msgSend)(_desc, @selector(depthAttachment)) : nil, t, s, p, l);
}
- (void)setStencilResolveTexture:(id)t slice:(NSUInteger)s depthPlane:(NSUInteger)p level:(NSUInteger)l {
    rv_rec_resolve(self, _desc ? ((id(*)(id, SEL))objc_msgSend)(_desc, @selector(stencilAttachment)) : nil, t, s, p, l);
}
- (BOOL)respondsToSelector:(SEL)sel {
    /* (not "super": the methods below are those of all kinds) */
    Class c = rv_rec_real_class(_kind);
    if (sel == @selector(commandBuffer) || (_kind == 1 && sel == @selector(enableNullBufferBinds:))) return YES;
    if (_kind == 2 && (sel == @selector(setColorResolveTexture:slice:depthPlane:level:atIndex:) ||
                       sel == @selector(setDepthResolveTexture:slice:depthPlane:level:) ||
                       sel == @selector(setStencilResolveTexture:slice:depthPlane:level:) ||
                       sel == @selector(setCommandDataCorruptModeSPI:)))
        return YES;
    return (c && [(id)c instancesRespondToSelector:sel]) || [NSObject instancesRespondToSelector:sel];
}
- (id)methodSignatureForSelector:(SEL)sel {
    Class c = rv_rec_real_class(_kind);
    id sig = c ? [(id)c instanceMethodSignatureForSelector:sel] : nil;
    if (!sig) sig = [super methodSignatureForSelector:sel];
    if (!sig) sig = rv_app_signature(sel); /* recorded as the caller passed it; fails at replay */
    return sig;
}
- (void)rvRecFail:(const char *)m {
    if (!_err[0]) snprintf(_err, sizeof(_err), "%s", m);
    static int sLogs = 0;
    if (sLogs < 16) {
        ++sLogs;
        malum_public_log(m);
    }
}
- (void)forwardInvocation:(id)inv {
    if (!inv) return;
    id sig = [inv methodSignature];
    const NSUInteger rlen = sig ? [sig methodReturnLength] : 0;
    if (rlen > 0 && rlen <= 256) {
        uint8_t zero[256];
        memset(zero, 0, rlen);
        [inv setReturnValue:zero];
    }
    SEL sel = (SEL)[inv selector];
    char m[240];
    if (_ended) {
        snprintf(m, sizeof(m), "deferred command buffer: -%s after -endEncoding is ignored",
                 sel_getName(sel));
        [self rvRecFail:m];
        return;
    }
    const NSUInteger n = sig ? [sig numberOfArguments] : 2;
    for (NSUInteger i = 2; i < n; ++i) {
        const char *ty = [sig getArgumentTypeAtIndex:i];
        while (ty && *ty && rv_chr("rnNoORV", *ty))
            ++ty;
        if (!ty || *ty != '^') continue;
        void *p = NULL;
        [inv getArgument:&p atIndex:(NSInteger)i];
        if (!p) continue;
        size_t el = 0, cnt = 0;
        BOOL ids = NO;
        if (!rv_rec_ptr_arg(inv, sel, i, n, &el, &cnt, &ids)) {
            snprintf(m, sizeof(m), "deferred command buffer: -%s (pointer argument %lu) cannot be recorded",
                     sel_getName(sel), (unsigned long)(i - 2));
            [self rvRecFail:m];
            return;
        }
        if (el && cnt > (size_t)-1 / el) {
            [self rvRecFail:"deferred command buffer: argument too large"];
            return;
        }
        const size_t bytes = el * cnt;
        void *cp = malloc(bytes ? bytes : 1);
        if (!cp || !rv_rec_grow(&_mem, &_nmem, &_capMem)) {
            free(cp);
            [self rvRecFail:"deferred command buffer: out of memory"];
            return;
        }
        memcpy(cp, p, bytes);
        _mem[_nmem++] = cp;
        for (size_t k = 0; ids && k < cnt; ++k) {
            id o = ((id *)cp)[k];
            if (!o) continue;
            if (!rv_rec_grow((void ***)&_ids, &_nids, &_capIds)) {
                [self rvRecFail:"deferred command buffer: out of memory"];
                return;
            }
            _ids[_nids++] = [o retain];
        }
        [inv setArgument:&cp atIndex:(NSInteger)i];
    }
    /* An invocation of our own, which goes when we let it go. The runtime's is autoreleased; if it kept its arguments, and the encoder
     * that it is played on, it would do so for as long as it lives (rv_rec_forget). */
    if (!rv_rec_grow((void ***)&_inv, &_ninv, &_capInv)) {
        [self rvRecFail:"deferred command buffer: out of memory"];
        return;
    }
    NSInvocation *own = nil;
    @autoreleasepool {
        own = [[(id)objc_getClass("NSInvocation") invocationWithMethodSignature:sig] retain];
    }
    if (!own) {
        [self rvRecFail:"deferred command buffer: out of memory"];
        return;
    }
    [own setSelector:sel];
    for (NSUInteger i = 2; i < n; ++i) {
        uint64_t value[64] = {
            0}; /* the largest arguments of Metal are a viewport and a region, of six words */
        [inv getArgument:value atIndex:(NSInteger)i];
        [own setArgument:value atIndex:(NSInteger)i];
    }
    [own retainArguments]; /* it has no target: the replay names it */
    uint64_t *w = rv_rec_put(self, RV_REC_CALL, 0, 1);
    if (!w) {
        [own release];
        return;
    }
    w[0] = _ninv;
    _inv[_ninv++] = own;
}
#define RV_REC(code, objects, ...)                                                                           \
    do {                                                                                                     \
        const uint64_t a_[] = {__VA_ARGS__};                                                                 \
        uint64_t *w_ = rv_rec_put(self, code, objects, sizeof(a_) / 8);                                      \
        if (w_) memcpy(w_, a_, sizeof(a_));                                                                  \
        if (w_ && (objects)) [(id)(uintptr_t)a_[0] retain];                                                  \
    } while (0)
#define RV_P(o) ((uint64_t)(uintptr_t)(o))
/* the frequent calls (an invocation costs about a microsecond) */
- (void)setRenderPipelineState:(id)p {
    RV_REC(RV_REC_PIPELINE, 1, RV_P(p));
}
- (void)setDepthStencilState:(id)p {
    RV_REC(RV_REC_DEPTH_STENCIL, 1, RV_P(p));
}
- (void)setViewport:(MTLViewport)v {
    _Static_assert(sizeof(v) == 48, "a viewport is six words");
    uint64_t *w = rv_rec_put(self, RV_REC_VIEWPORT, 0, 6);
    if (w) memcpy(w, &v, sizeof(v));
}
- (void)setScissorRect:(MTLScissorRect)v {
    _Static_assert(sizeof(v) == 32, "a scissor rectangle is four words");
    uint64_t *w = rv_rec_put(self, RV_REC_SCISSOR, 0, 4);
    if (w) memcpy(w, &v, sizeof(v));
}
- (void)setCullMode:(NSUInteger)m {
    RV_REC(RV_REC_CULL, 0, m);
}
- (void)setFrontFacingWinding:(NSUInteger)m {
    RV_REC(RV_REC_WINDING, 0, m);
}
- (void)setStencilReferenceValue:(uint32_t)v {
    RV_REC(RV_REC_STENCIL_REF, 0, v);
}
- (void)setVertexBuffer:(id)b offset:(NSUInteger)o atIndex:(NSUInteger)i {
    RV_REC(RV_REC_VBUFFER, 1, RV_P(b), o, i);
}
- (void)setFragmentBuffer:(id)b offset:(NSUInteger)o atIndex:(NSUInteger)i {
    RV_REC(RV_REC_FBUFFER, 1, RV_P(b), o, i);
}
- (void)setVertexBufferOffset:(NSUInteger)o atIndex:(NSUInteger)i {
    RV_REC(RV_REC_VOFFSET, 0, o, i);
}
- (void)setFragmentBufferOffset:(NSUInteger)o atIndex:(NSUInteger)i {
    RV_REC(RV_REC_FOFFSET, 0, o, i);
}
- (void)setVertexBytes:(const void *)p length:(NSUInteger)n atIndex:(NSUInteger)i {
    rv_rec_bytes(self, RV_REC_VBYTES, p, n, i);
}
- (void)setFragmentBytes:(const void *)p length:(NSUInteger)n atIndex:(NSUInteger)i {
    rv_rec_bytes(self, RV_REC_FBYTES, p, n, i);
}
- (void)setVertexTexture:(id)t atIndex:(NSUInteger)i {
    RV_REC(RV_REC_VTEXTURE, 1, RV_P(t), i);
}
- (void)setFragmentTexture:(id)t atIndex:(NSUInteger)i {
    RV_REC(RV_REC_FTEXTURE, 1, RV_P(t), i);
}
- (void)setVertexSamplerState:(id)s atIndex:(NSUInteger)i {
    RV_REC(RV_REC_VSAMPLER, 1, RV_P(s), i);
}
- (void)setFragmentSamplerState:(id)s atIndex:(NSUInteger)i {
    RV_REC(RV_REC_FSAMPLER, 1, RV_P(s), i);
}
- (void)setVertexSamplerState:(id)s lodMinClamp:(float)a lodMaxClamp:(float)b atIndex:(NSUInteger)i {
    RV_REC(RV_REC_VSAMPLER_LOD, 1, RV_P(s), rv_rec_floats(a, b), i);
}
- (void)setFragmentSamplerState:(id)s lodMinClamp:(float)a lodMaxClamp:(float)b atIndex:(NSUInteger)i {
    RV_REC(RV_REC_FSAMPLER_LOD, 1, RV_P(s), rv_rec_floats(a, b), i);
}
- (void)drawPrimitives:(NSUInteger)pt
           vertexStart:(NSUInteger)vs
           vertexCount:(NSUInteger)vc
         instanceCount:(NSUInteger)ic
          baseInstance:(NSUInteger)bi {
    RV_REC(RV_REC_DRAW, 0, pt, vs, vc, ic, bi);
}
- (void)drawPrimitives:(NSUInteger)pt
           vertexStart:(NSUInteger)vs
           vertexCount:(NSUInteger)vc
         instanceCount:(NSUInteger)ic {
    RV_REC(RV_REC_DRAW, 0, pt, vs, vc, ic, 0);
}
- (void)drawPrimitives:(NSUInteger)pt vertexStart:(NSUInteger)vs vertexCount:(NSUInteger)vc {
    RV_REC(RV_REC_DRAW, 0, pt, vs, vc, 1, 0);
}
- (void)drawIndexedPrimitives:(NSUInteger)pt
                   indexCount:(NSUInteger)ic
                    indexType:(NSUInteger)it
                  indexBuffer:(id)ib
            indexBufferOffset:(NSUInteger)ibo
                instanceCount:(NSUInteger)inst
                   baseVertex:(NSInteger)bv
                 baseInstance:(NSUInteger)bi {
    RV_REC(RV_REC_DRAW_INDEXED, 1, RV_P(ib), pt, ic, it, ibo, inst, (uint64_t)bv, bi);
}
- (void)drawIndexedPrimitives:(NSUInteger)pt
                   indexCount:(NSUInteger)ic
                    indexType:(NSUInteger)it
                  indexBuffer:(id)ib
            indexBufferOffset:(NSUInteger)ibo
                instanceCount:(NSUInteger)inst {
    RV_REC(RV_REC_DRAW_INDEXED, 1, RV_P(ib), pt, ic, it, ibo, inst, 0, 0);
}
- (void)drawIndexedPrimitives:(NSUInteger)pt
                   indexCount:(NSUInteger)ic
                    indexType:(NSUInteger)it
                  indexBuffer:(id)ib
            indexBufferOffset:(NSUInteger)ibo {
    RV_REC(RV_REC_DRAW_INDEXED, 1, RV_P(ib), pt, ic, it, ibo, 1, 0, 0);
}
- (void)useResource:(id)o usage:(NSUInteger)u {
    RV_REC(RV_REC_USE, 1, RV_P(o), u);
}
- (void)useResource:(id)o usage:(NSUInteger)u stages:(NSUInteger)st {
    RV_REC(RV_REC_USE_STAGES, 1, RV_P(o), u, st);
}
- (void)setComputePipelineState:(id)p {
    RV_REC(RV_REC_CPIPELINE, 1, RV_P(p));
}
- (void)setBuffer:(id)b offset:(NSUInteger)o atIndex:(NSUInteger)i {
    RV_REC(RV_REC_CBUFFER, 1, RV_P(b), o, i);
}
- (void)setBufferOffset:(NSUInteger)o atIndex:(NSUInteger)i {
    RV_REC(RV_REC_COFFSET, 0, o, i);
}
- (void)setBytes:(const void *)p length:(NSUInteger)n atIndex:(NSUInteger)i {
    rv_rec_bytes(self, RV_REC_CBYTES, p, n, i);
}
- (void)setTexture:(id)t atIndex:(NSUInteger)i {
    RV_REC(RV_REC_CTEXTURE, 1, RV_P(t), i);
}
- (void)setSamplerState:(id)s atIndex:(NSUInteger)i {
    RV_REC(RV_REC_CSAMPLER, 1, RV_P(s), i);
}
- (void)dispatchThreadgroups:(MTLSize)g threadsPerThreadgroup:(MTLSize)t {
    RV_REC(RV_REC_GROUPS, 0, g.width, g.height, g.depth, t.width, t.height, t.depth);
}
- (void)dispatchThreads:(MTLSize)g threadsPerThreadgroup:(MTLSize)t {
    RV_REC(RV_REC_THREADS, 0, g.width, g.height, g.depth, t.width, t.height, t.depth);
}
/* What Apple's OpenGL sets for each pass, and much of it for each draw. An invocation is 700 bytes, too, which stay until the program
 * ends if it has no autorelease pool. As the encoder that does the work, only the first viewport and scissor rectangle. */
- (void)setViewports:(const MTLViewport *)v count:(NSUInteger)n {
    if (v && n) [self setViewport:v[0]];
}
- (void)setScissorRects:(const MTLScissorRect *)r count:(NSUInteger)n {
    if (r && n) [self setScissorRect:r[0]];
}
- (void)setTriangleFillMode:(NSUInteger)m {
    RV_REC(RV_REC_FILL_MODE, 0, m);
}
- (void)setLineWidth:(float)v {
    RV_REC(RV_REC_LINE_WIDTH, 0, rv_rec_floats(v, 0));
}
- (void)setProvokingVertexMode:(NSUInteger)m {
    RV_REC(RV_REC_PROVOKING, 0, m);
}
- (void)setPrimitiveRestartEnabled:(BOOL)on index:(NSUInteger)i {
    RV_REC(RV_REC_RESTART, 0, on != NO, i);
}
- (void)setDepthClipMode:(NSUInteger)m {
    RV_REC(RV_REC_DEPTH_CLIP, 0, m);
}
- (void)setDepthBias:(float)b slopeScale:(float)k clamp:(float)c {
    RV_REC(RV_REC_DEPTH_BIAS, 0, rv_rec_floats(b, k), rv_rec_floats(c, 0));
}
- (void)setBlendColorRed:(float)r green:(float)g blue:(float)b alpha:(float)a {
    RV_REC(RV_REC_BLEND_COLOR, 0, rv_rec_floats(r, g), rv_rec_floats(b, a));
}
- (void)setStencilFrontReferenceValue:(uint32_t)f backReferenceValue:(uint32_t)b {
    RV_REC(RV_REC_STENCIL_REFS, 0, f, b);
}
- (void)setColorStoreAction:(NSUInteger)a atIndex:(NSUInteger)i {
    RV_REC(RV_REC_COLOR_STORE, 0, a, i);
}
- (void)setDepthStoreAction:(NSUInteger)a {
    RV_REC(RV_REC_DEPTH_STORE, 0, a);
}
- (void)setStencilStoreAction:(NSUInteger)a {
    RV_REC(RV_REC_STENCIL_STORE, 0, a);
}
/* nothing to do, as in the encoders themselves */
- (void)pushDebugGroup:(NSString *)s {
    (void)s;
}
- (void)popDebugGroup {
}
- (void)insertDebugSignpost:(NSString *)s {
    (void)s;
}
#undef RV_REC
#undef RV_P
- (void)endEncoding {
    _ended = YES;
}
@end

/* the recorded encoder runs on a real one, as it would have at -endEncoding */
static void rv_rec_replay(MalumV3DRecEncoder *r, MalumV3DCommandBuffer *cb) {
    if (r->_err[0]) {
        if (!cb->_rvErr[0]) snprintf(cb->_rvErr, sizeof(cb->_rvErr), "%s", r->_err);
        return;
    }
    id real = nil;
    if (r->_kind == 0) {
        MalumV3DBlitCommandEncoder *e = [[MalumV3DBlitCommandEncoder alloc] init];
        e->_cb = cb;
        real = e;
    } else if (r->_kind == 1) {
        MalumV3DComputeCommandEncoder *e = [[MalumV3DComputeCommandEncoder alloc] init];
        e->_cb = cb;
        real = e;
    } else {
        real = [[MalumV3DAppRenderEncoder alloc] initWithCommandBuffer:cb
                                                                device:cb->_device
                                                            descriptor:r->_desc];
    }
    if (!real) {
        if (!cb->_rvErr[0])
            snprintf(cb->_rvErr, sizeof(cb->_rvErr), "deferred command buffer: no encoder to run on");
        return;
    }
    if (!r->_merged) rv_rec_play(r, real);
    for (NSUInteger i = 0; r->_merged && i < r->_nids; ++i) {
        if (i && i < r->_nsubs) [(MalumV3DAppRenderEncoder *)real rvResetDrawState];
        rv_rec_play((MalumV3DRecEncoder *)r->_ids[i], real);
    }
    [real endEncoding];
    [real release];
}

static inline void rv_q_lock(MalumV3DCommandQueue *q) {
    os_unfair_lock_lock(&q->_rvLock);
}
static inline void rv_q_unlock(MalumV3DCommandQueue *q) {
    os_unfair_lock_unlock(&q->_rvLock);
}
/* The work of a queue's command buffers goes to the GPU one after the other: two threads that commit must not
 * mix their passes, which may use the same textures and buffers. Inside the lock no handler runs, no event is
 * signalled, nobody waits for another command buffer to complete, and what the program made is not let go
 * (its end may call the program); only the GPU is waited for, where the work itself needs that. A commit from
 * inside the work would find the lock taken by its own thread, and goes on. */
static _Thread_local MalumV3DCommandQueue *t_rvWorks;
static MalumV3DCommandQueue *rv_q_work_begin(MalumV3DCommandQueue *q) {
    MalumV3DCommandQueue *outer = t_rvWorks;
    if (outer != q) os_unfair_lock_lock(&q->_rvWorkLock);
    t_rvWorks = q;
    return outer;
}
static void rv_q_work_end(MalumV3DCommandQueue *q, MalumV3DCommandQueue *outer) {
    t_rvWorks = outer;
    if (outer != q) os_unfair_lock_unlock(&q->_rvWorkLock);
}
/* with the queue's lock */
static void rv_q_append(MalumV3DCommandQueue *q, MalumV3DCommandBuffer *cb) {
    cb->_rvNext = nil;
    if (q->_rvTail)
        q->_rvTail->_rvNext = cb;
    else
        q->_rvHead = cb;
    q->_rvTail = cb;
}
static int gRvDeferLogs = 0;
static BOOL rv_cb_add_op(MalumV3DCommandBuffer *cb, int kind, id obj, uint64_t value);
/* From now on cb records its work (it runs after -commit, in queue order) */
static void rv_cb_set_defer(MalumV3DCommandBuffer *cb) {
    if (cb->_rvDefer) return;
    MalumV3DCommandQueue *q = (MalumV3DCommandQueue *)cb->_queue;
    if (!q) return;
    cb->_rvDefer = YES;
    cb->_rvDeferCounted = YES;
    /* its signals so far wait for the work recorded before them, and may be what it waits for */
    for (int i = 0; cb->_rvRecord && i < cb->_sigCount; ++i) {
        rv_cb_add_op(cb, RV_OP_SIGNAL, cb->_sig[i].ev, cb->_sig[i].value);
        [cb->_sig[i].ev release];
    }
    if (cb->_rvRecord) cb->_sigCount = 0;
    [q retain];
    rv_q_lock(q);
    ++q->_rvDeferring;
    cb->_rvWaits = q->_rvWaiting > 0;
    q->_rvWaiting += cb->_rvWaits;
    rv_q_unlock(q);
}
/* cb waits for a value that its event has not reached */
static void rv_cb_waits(MalumV3DCommandBuffer *cb) {
    rv_cb_set_defer(cb);
    if (!cb->_rvDefer || cb->_rvWaits) return;
    MalumV3DCommandQueue *q = (MalumV3DCommandQueue *)cb->_queue;
    rv_q_lock(q);
    cb->_rvWaits = YES;
    ++q->_rvWaiting;
    rv_q_unlock(q);
}
static void rv_cb_undefer_count(MalumV3DCommandBuffer *cb) {
    if (!cb->_rvDeferCounted) return;
    cb->_rvDeferCounted = NO;
    MalumV3DCommandQueue *q = (MalumV3DCommandQueue *)cb->_queue;
    rv_q_lock(q);
    --q->_rvDeferring;
    q->_rvWaiting -= cb->_rvWaits;
    rv_q_unlock(q);
    [q release];
}
/* Does cb record its work? Yes once it has waited for an unreached value, and when its queue has
 * command buffers that record (their work must run first). Applications only. */
static BOOL rv_cb_defers(MalumV3DCommandBuffer *cb) {
    if (gIsWindowServer || !cb) return NO;
    if (cb->_rvDefer) return YES;
    MalumV3DCommandQueue *q = (MalumV3DCommandQueue *)cb->_queue;
    if (!q) return NO;
    rv_q_lock(q);
    const int d = q->_rvDeferring;
    rv_q_unlock(q);
    if (d <= 0) return NO;
    rv_cb_set_defer(cb);
    return cb->_rvDefer;
}
/* Does an encoder of cb record? All of an application's do: Metal's GPU reads memory after -commit, so what the program writes
 * after a draw, and before -commit, counts. Without a wait the work runs in -commit, which then goes on as ever. */
static BOOL rv_cb_records(MalumV3DCommandBuffer *cb) {
    return rv_cb_defers(cb) || (cb && cb->_rvRecord);
}
static BOOL rv_cb_add_op(MalumV3DCommandBuffer *cb, int kind, id obj, uint64_t value) {
    if (cb->_rvNops == cb->_rvCapOps) {
        const int c = cb->_rvCapOps ? cb->_rvCapOps * 2 : 16;
        struct rv_cb_op *o = (struct rv_cb_op *)realloc(cb->_rvOps, (size_t)c * sizeof(*o));
        if (!o) {
            if (!cb->_rvErr[0])
                snprintf(cb->_rvErr, sizeof(cb->_rvErr), "deferred command buffer: out of memory");
            return NO;
        }
        cb->_rvOps = o;
        cb->_rvCapOps = c;
    }
    struct rv_cb_op *op = &cb->_rvOps[cb->_rvNops++];
    op->kind = kind;
    op->obj = obj ? [obj retain] : nil;
    op->value = value;
    op->timeoutMs = 0;
    op->armed = NO;
    op->deadline = 0.0;
    return YES;
}
static id rv_rec_make(MalumV3DCommandBuffer *cb, int kind, id desc) {
    MalumV3DRecEncoder *r = [[MalumV3DRecEncoder alloc] init];
    r->_cb = cb;
    r->_kind = kind;
    if (desc) r->_desc = [desc copy]; /* Metal copies the pass descriptor when the encoder is made */
    rv_cb_add_op(cb, RV_OP_ENCODER, r, 0);
    return [r autorelease];
}
/* Metal runs the sub-encoders' work in the order they were created, as one render pass: one load
 * of the attachments, one store. V3D draws a pass from one control list, so each sub-encoder
 * records (MalumV3DRecEncoder, from any thread) and -endEncoding replays them one after the
 * other on one MalumV3DAppRenderEncoder, each starting from a new encoder's draw state; the
 * parallel encoder's own store actions come last. A command buffer that records (deferred
 * execution) keeps the whole pass as one recorded encoder. Applications only. */
@interface MalumV3DParallelRenderEncoder : NSObject {
  @public
    MalumV3DCommandBuffer *_cb; /* not retained, as the other encoders */
    id _desc;                   /* a copy of the pass descriptor */
    MalumV3DRecEncoder **_subs; /* retained, in creation order */
    NSUInteger _nsub, _capSub;
    MalumV3DRecEncoder *_tail; /* the parallel encoder's store actions */
    rv_lock_t _lock;
    NSString *_label;
    char _err[240];
    BOOL _ended;
}
@end
@implementation MalumV3DParallelRenderEncoder
- (void)dealloc {
    for (NSUInteger i = 0; i < _nsub; ++i)
        [_subs[i] release];
    free(_subs);
    if (_tail) [_tail release];
    if (_desc) [_desc release];
    if (_label) [_label release];
    [super dealloc];
}
- (uint64_t)globalTraceObjectID {
    return (uint64_t)(uintptr_t)self;
}
- (id)device {
    return _cb ? (id)_cb->_device : nil;
}
- (NSString *)label {
    return _label;
}
- (void)setLabel:(NSString *)l {
    if (l) [l retain];
    if (_label) [_label release];
    _label = l;
}
- (BOOL)conformsToProtocol:(Protocol *)aProtocol {
    const char *pn = aProtocol ? protocol_getName(aProtocol) : "";
    if (pn && (strcmp(pn, "MTLParallelRenderCommandEncoder") == 0 || strcmp(pn, "MTLCommandEncoder") == 0))
        return YES;
    return [super conformsToProtocol:aProtocol];
}
- (void)rvFail:(const char *)m {
    if (!_err[0]) snprintf(_err, sizeof(_err), "%s", m);
    static int sLogs = 0;
    if (sLogs < 16) {
        ++sLogs;
        malum_public_log(m);
    }
}
- (id)renderCommandEncoder {
    MalumV3DRecEncoder *r = [[MalumV3DRecEncoder alloc] init];
    r->_cb = _cb;
    r->_kind = 2;
    r->_desc = [_desc retain]; /* for its -tileWidth and -tileHeight */
    os_unfair_lock_lock(&_lock);
    BOOL ok = !_ended && rv_rec_grow((void ***)&_subs, &_nsub, &_capSub);
    if (ok) _subs[_nsub++] = r;
    os_unfair_lock_unlock(&_lock);
    if (!ok) {
        [self rvFail:_ended ? "parallel render encoder: -renderCommandEncoder after -endEncoding"
                            : "parallel render encoder: out of memory"];
        [r release];
        return nil;
    }
    return [[r retain] autorelease];
}
/* store actions of the pass (MTLParallelRenderCommandEncoder): after every sub-encoder */
- (void)setColorStoreAction:(NSUInteger)sa atIndex:(NSUInteger)i {
    ((void (*)(id, SEL, NSUInteger, NSUInteger))objc_msgSend)(_tail, @selector(setColorStoreAction:atIndex:),
                                                              sa, i);
}
- (void)setColorStoreActionOptions:(NSUInteger)o atIndex:(NSUInteger)i {
    ((void (*)(id, SEL, NSUInteger, NSUInteger))objc_msgSend)(
        _tail, @selector(setColorStoreActionOptions:atIndex:), o, i);
}
- (void)setDepthStoreAction:(NSUInteger)sa {
    ((void (*)(id, SEL, NSUInteger))objc_msgSend)(_tail, @selector(setDepthStoreAction:), sa);
}
- (void)setStencilStoreAction:(NSUInteger)sa {
    ((void (*)(id, SEL, NSUInteger))objc_msgSend)(_tail, @selector(setStencilStoreAction:), sa);
}
- (void)setDepthStoreActionOptions:(NSUInteger)o {
    ((void (*)(id, SEL, NSUInteger))objc_msgSend)(_tail, @selector(setDepthStoreActionOptions:), o);
}
- (void)setStencilStoreActionOptions:(NSUInteger)o {
    ((void (*)(id, SEL, NSUInteger))objc_msgSend)(_tail, @selector(setStencilStoreActionOptions:), o);
}
/* debug markers: nothing to do on V3D */
- (void)insertDebugSignpost:(NSString *)s {
    (void)s;
}
- (void)pushDebugGroup:(NSString *)s { (void)s; }
- (void)popDebugGroup { }
/* see the blit encoder's: earlier encoders have finished */
- (void)barrierAfterQueueStages:(NSUInteger)a beforeStages:(NSUInteger)b {
    (void)a;
    (void)b;
}
- (id)methodSignatureForSelector:(SEL)sel {
    id sig = [super methodSignatureForSelector:sel];
    if (!sig) sig = rv_app_signature(sel); /* as the caller passed it */
    return sig;
}
/* anything else is not done: the command buffer fails naming it */
- (void)forwardInvocation:(id)inv {
    if (!inv) return;
    id sig = [inv methodSignature];
    const NSUInteger rlen = sig ? [sig methodReturnLength] : 0;
    if (rlen > 0 && rlen <= 256) {
        uint8_t zero[256];
        memset(zero, 0, rlen);
        [inv setReturnValue:zero];
    }
    char m[200];
    snprintf(m, sizeof(m), "parallel render encoder: -%s is not supported", sel_getName((SEL)[inv selector]));
    [self rvFail:m];
}
- (void)endEncoding {
    os_unfair_lock_lock(&_lock);
    const BOOL again = _ended;
    _ended = YES;
    os_unfair_lock_unlock(&_lock);
    if (again) return;
    /* one recorded render encoder for the whole pass: the sub-encoders' calls in order */
    MalumV3DRecEncoder *m = [[MalumV3DRecEncoder alloc] init];
    m->_cb = _cb;
    m->_kind = 2;
    m->_desc = _desc; /* nobody needs it here any more */
    _desc = nil;
    m->_ended = YES;
    if (_err[0]) [m rvRecFail:_err];
    m->_merged = YES;
    for (NSUInteger k = 0; k <= _nsub && !m->_err[0]; ++k) {
        MalumV3DRecEncoder *r = k < _nsub ? _subs[k] : _tail;
        if (!r) continue;
        if (r->_err[0]) {
            [m rvRecFail:r->_err];
            break;
        }
        if (k < _nsub && !r->_ended) {
            char e[120];
            snprintf(e, sizeof(e), "parallel render encoder: sub-encoder %lu was not ended",
                     (unsigned long)k);
            [m rvRecFail:e];
            break;
        }
        if (k < _nsub) ++m->_nsubs;
        if (!rv_rec_grow((void ***)&m->_ids, &m->_nids, &m->_capIds)) {
            [m rvRecFail:"parallel render encoder: out of memory"];
            break;
        }
        m->_ids[m->_nids++] = [r retain];
    }
    if (rv_cb_records(_cb))
        rv_cb_add_op(_cb, RV_OP_ENCODER, m, 0);
    else
        rv_rec_replay(m, _cb);
    [m release];
}
@end

static void rv_q_run(MalumV3DCommandQueue *q);
static BOOL rv_cb_add_signal(MalumV3DCommandBuffer *cb, id ev, uint64_t value);
/* A single posted or running consumer per async queue. A parked event never
 * holds a thread. Wakeups only request another scan of the FIFO. */
static void rv_q_worker(void *ctx) {
    MalumV3DCommandQueue *q = ctx;
    @autoreleasepool {
        rv_q_run(q);
    }
    [q release];
}
static void rv_q_request(MalumV3DCommandQueue *q) {
    if (!q->_rvSlots) {
        rv_q_run(q);
        return;
    }
    rv_q_lock(q);
    int post = !q->_rvPosted && !q->_rvRunning;
    if (post)
        q->_rvPosted = 1;
    else
        q->_rvKick = 1;
    rv_q_unlock(q);
    if (post) dispatch_async_f(dispatch_get_global_queue(0, 0), [q retain], rv_q_worker);
}
/* An enqueued command buffer goes away without a commit: the ones behind it need not wait. */
static void rv_q_forget(MalumV3DCommandQueue *q, MalumV3DCommandBuffer *cb) {
    rv_q_lock(q);
    MalumV3DCommandBuffer *before = nil, *x = q->_rvHead;
    while (x && x != cb) {
        before = x;
        x = x->_rvNext;
    }
    if (x) {
        if (before)
            before->_rvNext = cb->_rvNext;
        else
            q->_rvHead = cb->_rvNext;
        if (q->_rvTail == cb) q->_rvTail = before;
    }
    const BOOL more = x && q->_rvHead;
    rv_q_unlock(q);
    if (more) dispatch_async_f(dispatch_get_global_queue(0, 0), [q retain], rv_q_worker);
}
static void rv_q_wake(void *ctx, uint64_t v) {
    (void)v;
    MalumV3DCommandQueue *q = (MalumV3DCommandQueue *)ctx;
    rv_q_request(q);
    [q release];
}
/* Moves the seeds of the IOSurfaces queued passes drew (rv_cb_seed_later): they are done. */
static void rv_cb_seeds_done(MalumV3DCommandBuffer *cb) {
    const int n = cb->_rvSeedCount;
    cb->_rvSeedCount = 0;
    for (int i = 0; i < n; ++i) {
        rv_tex_seed_done(cb->_rvSeedTex[i]);
        [cb->_rvSeedTex[i] release];
        cb->_rvSeedTex[i] = nil;
    }
}
/* passmerge: a pass can wait for a later part after its encoder is gone. Its textures and buffers stay
 * until it is done, or the end of one of them would submit it. */
static void rv_cb_keep_used(MalumV3DCommandBuffer *cb, id const *objs, NSUInteger n) {
    for (NSUInteger i = 0; i < n; ++i) {
        BOOL have = NO;
        for (NSUInteger k = cb->_rvUsedCount, m = 0; k && m < 32 && !have; --k, ++m)
            have = cb->_rvUsed[k - 1] == objs[i];
        if (have) continue;
        if (cb->_rvUsedCount == cb->_rvUsedCap) {
            const NSUInteger cap = cb->_rvUsedCap ? cb->_rvUsedCap * 2 : 64;
            id *u = realloc(cb->_rvUsed, cap * sizeof(id));
            if (!u) return; /* it is submitted early, that is all */
            cb->_rvUsed = u;
            cb->_rvUsedCap = cap;
        }
        cb->_rvUsed[cb->_rvUsedCount++] = [objs[i] retain];
    }
}
static void rv_cb_used_done(MalumV3DCommandBuffer *cb) {
    id *u = cb->_rvUsed;
    const NSUInteger n = cb->_rvUsedCount;
    cb->_rvUsed = NULL;
    cb->_rvUsedCount = cb->_rvUsedCap = 0;
    for (NSUInteger i = 0; i < n; ++i)
        [u[i] release];
    free(u);
}
/* Runs cb's ops from where it stopped; NO when a wait is not satisfied yet (the queue runs again
 * when the event gets there). */
static void rv_render_barrier(MalumV3DCommandBuffer *cb) {
    if (!mfrp_finish(&cb->_renderTicket) && !cb->_rvErr[0])
        snprintf(cb->_rvErr, sizeof(cb->_rvErr), "V3D render submission failed");
    rv_cb_wait_tfu(cb);
    rv_cb_seeds_done(cb);
    rv_cb_used_done(cb);
}
/* While the command buffer is still being encoded: passes folded into the compositor's open job stay there
 * until -commit has queued the job (rv_render_barrier after it). */
static void rv_encode_barrier(MalumV3DCommandBuffer *cb) {
    if (gIsWindowServer && __atomic_load_n(&cb->_renderTicket.held, __ATOMIC_ACQUIRE))
        mfrp_draw_barrier();
    else
        rv_render_barrier(cb);
}
/* r (an IOSurface texture's root) was the target of a pass that is still queued */
static void rv_cb_seed_later(MalumV3DCommandBuffer *cb, MalumV3DTexture *r) {
    for (int i = 0; i < cb->_rvSeedCount; ++i)
        if (cb->_rvSeedTex[i] == r) return;
    if (cb->_rvSeedCount == RV_CB_MAX_SEEDS) rv_render_barrier(cb);
    cb->_rvSeedTex[cb->_rvSeedCount++] = [r retain];
}

/* A bounded wait (-encodeWaitForEvent:value:timeout:) that has not been satisfied: YES once its
 * time is up (the work after it then runs, as on a GPU whose wait expires), NO while the queue
 * must keep waiting. The first call starts the clock and asks for one wake-up when the event
 * gets there and one at the deadline, whichever comes first runs the queue again. */
extern uint64_t dispatch_time(uint64_t when, int64_t delta);
extern void dispatch_after_f(uint64_t when, MalumDispatchQueue queue, void *context, void (*work)(void *));
static void rv_q_wake_timer(void *ctx) {
    rv_q_wake(ctx, 0);
}
static BOOL rv_cb_wait_timed_out(struct rv_cb_op *op, MalumV3DCommandQueue *q) {
    const double now = rv_host_seconds();
    if (!op->armed) {
        op->armed = YES;
        op->deadline = now + (double)op->timeoutMs / 1000.0;
        rv_event_when((MalumV3DEvent *)op->obj, op->value, rv_q_wake, [q retain]);
        /* 1 ms after the deadline: a timer never fires early, so its run sees the time is up */
        dispatch_after_f(dispatch_time(0 /* DISPATCH_TIME_NOW */, ((int64_t)op->timeoutMs + 1) * 1000000),
                         dispatch_get_global_queue(0, 0), [q retain], rv_q_wake_timer);
        return NO;
    }
    if (now < op->deadline) return NO;
    if (rv_event_forget((MalumV3DEvent *)op->obj, op->value, rv_q_wake, q)) [q release];
    static int sLogs = 0;
    if (sLogs < 16) {
        ++sLogs;
        char b[200];
        snprintf(b, sizeof(b),
                 "encodeWaitForEvent:value:timeout: value %llu not reached within %u ms (event at %llu): "
                 "the work after it runs",
                 (unsigned long long)op->value, op->timeoutMs,
                 (unsigned long long)rv_event_value((MalumV3DEvent *)op->obj));
        malum_public_log(b);
    }
    return YES;
}
/* The encoders from cb's next op up to a wait or a signal, as one piece. NO: they have to wait after all. */
static BOOL rv_cb_encoders(MalumV3DCommandBuffer *cb, MalumV3DCommandQueue *q) {
    const int first = cb->_rvPc;
    MalumV3DCommandQueue *outer = rv_q_work_begin(q);
    /* asked again: one that defers may have begun while this thread waited for the lock */
    const BOOL runs = cb->_rvDefer || !rv_cb_defers(cb);
    for (; runs && cb->_rvPc < cb->_rvNops && cb->_rvOps[cb->_rvPc].kind == RV_OP_ENCODER; ++cb->_rvPc) {
        MalumV3DRecEncoder *r = (MalumV3DRecEncoder *)cb->_rvOps[cb->_rvPc].obj;
        if (r->_kind == 0) rv_render_barrier(cb);
        const double t0 = rv_host_seconds();
        rv_rec_replay(r, cb);
        if (cb->_gpuStart == 0.0) cb->_gpuStart = t0;
        if (cb->_gpuEnd < t0) cb->_gpuEnd = rv_host_seconds(); /* copies do not set it */
    }
    mfrp_flush_kept(&cb->_renderTicket); /* sent, not waited for: the next one's work goes behind it */
    rv_q_work_end(q, outer);
    for (int i = first; i < cb->_rvPc; ++i) {
        rv_rec_forget((MalumV3DRecEncoder *)cb->_rvOps[i].obj);
        [cb->_rvOps[i].obj release];
        cb->_rvOps[i].obj = nil;
    }
    return runs;
}
static BOOL rv_cb_signals_last(const MalumV3DCommandBuffer *cb) { /* only signals are left */
    for (int i = cb->_rvPc; i < cb->_rvNops; ++i)
        if (cb->_rvOps[i].kind != RV_OP_SIGNAL) return NO;
    return YES;
}
static BOOL rv_cb_step(MalumV3DCommandBuffer *cb, MalumV3DCommandQueue *q) {
    while (cb->_rvPc < cb->_rvNops) {
        struct rv_cb_op *op = &cb->_rvOps[cb->_rvPc];
        if (op->kind == RV_OP_ENCODER) {
            if (!rv_cb_encoders(cb, q)) return NO;
            continue;
        }
        /* where nothing waits for an event they are sent when cb completes, and nobody waits here for the GPU */
        const BOOL later =
            op->kind == RV_OP_SIGNAL && !cb->_rvWaits && !cb->_rvCompletedGroup && rv_cb_signals_last(cb);
        if (!later) rv_render_barrier(cb);
        if (op->kind == RV_OP_WAIT) {
            MalumV3DEvent *ev = (MalumV3DEvent *)op->obj;
            if (rv_event_value(ev) < op->value) {
                if (!op->timeoutMs) {
                    /* every commit behind this wait comes here again: keep one wake-up, not one each */
                    if (rv_event_forget(ev, op->value, rv_q_wake, q)) [q release];
                    rv_event_when(ev, op->value, rv_q_wake, [q retain]);
                    return NO;
                }
                if (!rv_cb_wait_timed_out(op, q)) return NO;
            }
        } else if (!later || !rv_cb_add_signal(cb, op->obj, op->value)) {
            if (later) rv_render_barrier(cb);
            rv_event_signal((MalumV3DEvent *)op->obj, op->value, YES);
        }
        [op->obj release];
        op->obj = nil;
        ++cb->_rvPc;
    }
    return YES;
}

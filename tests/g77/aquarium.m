/* SPDX-License-Identifier: MIT */
/* The WebGL aquarium (webglsamples.org), drawn through ANGLE as a browser does it: its models, shaders, render states and one set of uniforms for
 * each fish. Looks for wrong colours at the edges of triangles and for triangles that are missing now and then.
 *   aquarium bake FOLDER SCENE                             FOLDER: aquarium.html and assets/ of the page. Everything into one file (not ours, stays local)
 *   aquarium draw SCENE ANGLE PLUGIN|- PICTURES            ANGLE: the folder of libEGL.dylib and libGLESv2.dylib; -: this Mac's GPU
 *   aquarium check SCENE ANGLE PLUGIN REFERENCE PICTURES SECONDS [WORD ...]     each WORD: once more with it in MALUM_EDGE */
#define EGL_EGLEXT_PROTOTYPES 1
#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GLES3/gl31.h>
#import <Foundation/Foundation.h>
#import <ImageIO/ImageIO.h>
#import <CoreGraphics/CoreGraphics.h>
#import <Metal/Metal.h>
#include <dlfcn.h>
#ifdef DEVICE
#include <IOKit/IOKitLib.h>
static unsigned host_service(void) { return IOServiceGetMatchingService(0, IOServiceMatching("IOAccelerator")); }
#else
unsigned host_service(void);
#endif
@interface NSObject (Device)
- (id)initWithAcceleratorPort:(mach_port_t)port;
@end
extern id<MTLDevice> our_device;
enum { S = 1024, BYTES = S * S * 4, VIEWS = 4 };
static void *egl, *gl;
#define E(name) ((__typeof__(&name))dlsym(egl, #name))
#define G(name) ((__typeof__(&name))dlsym(gl, #name))
typedef struct { float m[16]; } M; /* columns */
static M mul(M a, M b) { M r; for (int c = 0; c < 4; c++) for (int i = 0; i < 4; i++) { float s = 0; for (int k = 0; k < 4; k++) s += a.m[4 * k + i] * b.m[4 * c + k]; r.m[4 * c + i] = s; } return r; }
static M inverse(M a) { /* Gauss-Jordan */
    double t[4][8];
    for (int r = 0; r < 4; r++) for (int c = 0; c < 8; c++) t[r][c] = c < 4 ? a.m[4 * c + r] : c - 4 == r;
    for (int c = 0; c < 4; c++) {
        int p = c;
        for (int r = c; r < 4; r++) if (fabs(t[r][c]) > fabs(t[p][c])) p = r;
        for (int k = 0; k < 8; k++) { double x = t[c][k]; t[c][k] = t[p][k], t[p][k] = x; }
        const double d = t[c][c];
        for (int k = 0; k < 8; k++) t[c][k] /= d;
        for (int r = 0; r < 4; r++) if (r != c) { const double f = t[r][c]; for (int k = 0; k < 8; k++) t[r][k] -= f * t[c][k]; }
    }
    M r;
    for (int i = 0; i < 4; i++) for (int c = 0; c < 4; c++) r.m[4 * c + i] = t[i][4 + c];
    return r;
}
static M transposed(M a) { M r; for (int i = 0; i < 16; i++) r.m[i] = a.m[i % 4 * 4 + i / 4]; return r; }

/* ---- the scene ---- */
static const char *base_names[] = {"Arch", "Coral", "CoralStoneA", "CoralStoneB", "FloorBase_Baked", "FloorCenter", "GlobeBase", "RockA", "RockB", "RockC", "RuinColumn", "Stone", "Stones", "SunknShip", "SunknSub", "TreasureChest"};
static const char *fish_names[] = {"SmallFishA", "MediumFishA", "MediumFishB", "BigFishA", "BigFishB"}, *outside_names[] = {"EnvironmentBox", "Skybox", "SupportBeams"};
#define N(a) (int)(sizeof(a) / sizeof(a[0]))
static NSData *pixels(NSString *file, bool flip, int *w, int *h) {
    CGImageSourceRef s = CGImageSourceCreateWithURL((CFURLRef)[NSURL fileURLWithPath:file], NULL);
    CGImageRef i = s ? CGImageSourceCreateImageAtIndex(s, 0, NULL) : NULL;
    if (!i) return printf("no picture %s\n", file.UTF8String), nil;
    *w = CGImageGetWidth(i), *h = CGImageGetHeight(i);
    NSMutableData *d = [NSMutableData dataWithLength:4 * *w * *h];
    CGContextRef c = CGBitmapContextCreate(d.mutableBytes, *w, *h, 8, 4 * *w, CGColorSpaceCreateWithName(kCGColorSpaceSRGB), kCGImageAlphaPremultipliedLast);
    if (flip) CGContextTranslateCTM(c, 0, *h), CGContextScaleCTM(c, 1, -1);
    CGContextDrawImage(c, CGRectMake(0, 0, *w, *h), i);
    return d;
}
static int bake(NSString *from, NSString *to) {
    NSString *html = [NSString stringWithContentsOfFile:[from stringByAppendingPathComponent:@"aquarium.html"] encoding:NSUTF8StringEncoding error:nil];
    NSMutableDictionary *shaders = [NSMutableDictionary dictionary], *scenes = [NSMutableDictionary dictionary], *textures = [NSMutableDictionary dictionary];
    for (NSString *part in [html componentsSeparatedByString:@"<script id=\""]) {
        const NSRange a = [part rangeOfString:@"\""], b = [part rangeOfString:@">"], e = [part rangeOfString:@"</script>"];
        if (![part containsString:@"text/something-not-javascript"] || e.length == 0) continue;
        NSMutableString *t = [NSMutableString string];
        for (NSString *line in [[part substringWithRange:NSMakeRange(b.location + 1, e.location - b.location - 1)] componentsSeparatedByString:@"\n"])
            if (![line hasSuffix:@"// #noReflection"] && ![line hasSuffix:@"// #noNormalMap"]) [t appendFormat:@"%@\n", line];
        shaders[[part substringToIndex:a.location]] = t;
    }
    NSMutableArray *names = [NSMutableArray arrayWithObject:@"GlobeInner"];
    for (int i = 0; i < N(base_names); i++) [names addObject:@(base_names[i])];
    for (int i = 0; i < N(fish_names); i++) [names addObject:@(fish_names[i])];
    for (int i = 0; i < N(outside_names); i++) [names addObject:@(outside_names[i])];
    void (^take)(NSString *, bool) = ^(NSString *f, bool flip) {
        NSString *key = flip ? f : [@"cube " stringByAppendingString:f];
        int w, h;
        NSData *d = textures[key] ? nil : pixels([[from stringByAppendingPathComponent:@"assets"] stringByAppendingPathComponent:f], flip, &w, &h);
        if (d) textures[key] = @{@"w": @(w), @"h": @(h), @"d": d};
    };
    for (NSString *n in names) {
        NSData *j = [NSData dataWithContentsOfFile:[from stringByAppendingFormat:@"/assets/%@.js", n]];
        NSDictionary *o = j ? [NSJSONSerialization JSONObjectWithData:j options:0 error:nil] : nil;
        if (!o) return printf("no model %s\n", n.UTF8String), 2;
        NSMutableArray *models = [NSMutableArray array];
        for (NSDictionary *m in o[@"models"]) {
            NSMutableDictionary *fields = [NSMutableDictionary dictionary];
            for (NSString *f in m[@"fields"]) {
                NSArray *v = m[@"fields"][f][@"data"];
                const bool index = [f isEqual:@"indices"];
                NSMutableData *d = [NSMutableData dataWithLength:v.count * (index ? 2 : 4)];
                for (NSUInteger i = 0; i < v.count; i++) if (index) ((uint16_t *)d.mutableBytes)[i] = [v[i] intValue]; else ((float *)d.mutableBytes)[i] = [v[i] floatValue];
                fields[f] = @{@"n": m[@"fields"][f][@"numComponents"], @"d": d};
            }
            for (NSString *t in m[@"textures"]) take(m[@"textures"][t], true);
            [models addObject:@{@"fields": fields, @"textures": m[@"textures"]}];
        }
        scenes[n] = models;
    }
    for (NSString *f in @[@"positive_x", @"negative_x", @"positive_y", @"negative_y", @"positive_z", @"negative_z"]) take([NSString stringWithFormat:@"GlobeOuter_EM_%@.jpg", f], false);
    NSArray *places = [NSJSONSerialization JSONObjectWithData:[NSData dataWithContentsOfFile:[from stringByAppendingString:@"/assets/PropPlacement.js"]] options:0 error:nil][@"objects"];
    NSData *all = [NSPropertyListSerialization dataWithPropertyList:@{@"shaders": shaders, @"scenes": scenes, @"textures": textures, @"places": places} format:NSPropertyListBinaryFormat_v1_0 options:0 error:nil];
    printf("%lu shaders, %lu scenes, %lu textures, %lu bytes\n", shaders.count, scenes.count, textures.count, all.length);
    return [all writeToFile:to atomically:NO] ? 0 : 2;
}

/* ---- drawing ---- */
static NSDictionary *scene;
struct model { GLuint program, vao, tex[4]; const char *unit[4]; int units, count; };
struct group { struct model model[8]; int models; };
static NSMutableDictionary *programs, *textures;
static GLuint shader(GLenum type, NSString *text) {
    GLuint s = G(glCreateShader)(type); GLint ok; char log[2000] = ""; const char *t = text.UTF8String;
    G(glShaderSource)(s, 1, &t, NULL), G(glCompileShader)(s), G(glGetShaderiv)(s, GL_COMPILE_STATUS, &ok);
    if (!ok) G(glGetShaderInfoLog)(s, sizeof(log), NULL, log), printf("shader: %s\n", log);
    return s;
}
static GLuint program(NSString *v, NSString *f, bool fog) {
    NSString *key = [NSString stringWithFormat:@"%@ %@ %d", v, f, fog], *t = scene[@"shaders"][f];
    if (programs[key]) return [programs[key] intValue];
    if (fog) {
        t = [t stringByReplacingOccurrencesOfString:@"// #fogUniforms" withString:@"uniform float fogPower;\nuniform float fogMult;\nuniform float fogOffset;\nuniform vec4 fogColor;\n"];
        t = [t stringByReplacingOccurrencesOfString:@"// #fogCode" withString:@"outColor = mix(outColor, vec4(fogColor.rgb, diffuseColor.a),\n   clamp(pow((v_position.z / v_position.w), fogPower) * fogMult - fogOffset,0.0,1.0));\n"];
    }
    GLuint p = G(glCreateProgram)(); GLint ok; char log[2000] = "";
    G(glAttachShader)(p, shader(GL_VERTEX_SHADER, scene[@"shaders"][v])), G(glAttachShader)(p, shader(GL_FRAGMENT_SHADER, t)), G(glLinkProgram)(p), G(glGetProgramiv)(p, GL_LINK_STATUS, &ok);
    if (!ok) G(glGetProgramInfoLog)(p, sizeof(log), NULL, log), printf("program %s: %s\n", key.UTF8String, log);
    programs[key] = @(p);
    return p;
}
static GLuint texture(NSString *name) { /* nil: the sky, a cube */
    NSString *key = name ?: @"sky";
    if (textures[key]) return [textures[key] intValue];
    const GLenum target = name ? GL_TEXTURE_2D : GL_TEXTURE_CUBE_MAP;
    GLuint x;
    G(glGenTextures)(1, &x), G(glBindTexture)(target, x);
    static const char *sides[] = {"positive_x", "negative_x", "positive_y", "negative_y", "positive_z", "negative_z"};
    for (int i = 0; i < (name ? 1 : 6); i++) {
        NSDictionary *t = scene[@"textures"][name ?: [NSString stringWithFormat:@"cube GlobeOuter_EM_%s.jpg", sides[i]]];
        G(glTexImage2D)(name ? target : GL_TEXTURE_CUBE_MAP_POSITIVE_X + i, 0, GL_RGBA, [t[@"w"] intValue], [t[@"h"] intValue], 0, GL_RGBA, GL_UNSIGNED_BYTE, [t[@"d"] bytes]);
    }
    G(glGenerateMipmap)(target), G(glTexParameteri)(target, GL_TEXTURE_MIN_FILTER, GL_LINEAR_MIPMAP_LINEAR), G(glTexParameteri)(target, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    if (!name) G(glTexParameteri)(target, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE), G(glTexParameteri)(target, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    textures[key] = @(x);
    return x;
}
static struct group load(const char *name, NSString *v, NSString *f, bool fog) {
    struct group g = {0};
    for (NSDictionary *m in scene[@"scenes"][@(name)]) {
        struct model *o = &g.model[g.models++];
        NSDictionary *t = m[@"textures"];
        NSString *vs = t[@"reflectionMap"] ? @"reflectionMapVertexShader" : t[@"normalMap"] ? @"normalMapVertexShader" : @"diffuseVertexShader";
        NSString *fs = t[@"reflectionMap"] ? @"reflectionMapFragmentShader" : t[@"normalMap"] ? @"normalMapFragmentShader" : @"diffuseFragmentShader";
        if (v) vs = v, fs = f;
        o->program = program(vs, fs, fog);
        G(glGenVertexArrays)(1, &o->vao), G(glBindVertexArray)(o->vao);
        for (NSString *field in m[@"fields"]) {
            NSDictionary *d = m[@"fields"][field];
            const bool index = [field isEqual:@"indices"];
            GLuint b;
            G(glGenBuffers)(1, &b), G(glBindBuffer)(index ? GL_ELEMENT_ARRAY_BUFFER : GL_ARRAY_BUFFER, b), G(glBufferData)(index ? GL_ELEMENT_ARRAY_BUFFER : GL_ARRAY_BUFFER, [d[@"d"] length], [d[@"d"] bytes], GL_STATIC_DRAW);
            if (index) { o->count = (int)[d[@"d"] length] / 2; continue; }
            const GLint at = G(glGetAttribLocation)(o->program, field.UTF8String);
            if (at >= 0) G(glEnableVertexAttribArray)(at), G(glVertexAttribPointer)(at, [d[@"n"] intValue], GL_FLOAT, 0, 0, 0);
        }
        static const char *units[] = {"diffuse", "normalMap", "reflectionMap", "skybox"};
        for (int i = 0; i < 4; i++)
            if (G(glGetUniformLocation)(o->program, units[i]) >= 0) o->unit[o->units] = units[i], o->tex[o->units++] = texture(i == 3 ? nil : t[@(units[i])]);
    }
    return g;
}
static GLuint now;
static void f1(const char *n, float v) { G(glUniform1f)(G(glGetUniformLocation)(now, n), v); }
static void f3(const char *n, const float *v) { G(glUniform3fv)(G(glGetUniformLocation)(now, n), 1, v); }
static void f4(const char *n, float x, float y, float z, float w) { G(glUniform4f)(G(glGetUniformLocation)(now, n), x, y, z, w); }
static void m4(const char *n, M v) { G(glUniformMatrix4fv)(G(glGetUniformLocation)(now, n), 1, 0, v.m); }
static M view_projection, view_inverse;
static float light[3];
/* the page's first two views: what its button goes through */
struct view { float target_height, target_radius, eye_height, eye_radius, field, ambient[3], power, mult, offset, fog[3]; };
static const struct view kViews[] = {
    {63.3, 91.6, 7.5, 13.2, 82.699, {.218, .502, .706}, 16.5, 1.5, .738, {.338, .81, 1}},
    {17.1, 69.2, 59.1, 124.4, 56.923, {.218, .246, .394}, 27.1, 1.46, .53, {.382, .602, 1}}};
static const struct view *view = kViews;
static struct group base[N(base_names)], fish[N(fish_names)], outside[N(outside_names)], inner;
static void prepare(const struct model *m, float shininess, float factor) {
    now = m->program, G(glUseProgram)(now), G(glBindVertexArray)(m->vao);
    for (int i = 0; i < m->units; i++) G(glActiveTexture)(GL_TEXTURE0 + i), G(glBindTexture)(strcmp(m->unit[i], "skybox") ? GL_TEXTURE_2D : GL_TEXTURE_CUBE_MAP, m->tex[i]), G(glUniform1i)(G(glGetUniformLocation)(now, m->unit[i]), i);
    m4("viewProjection", view_projection), m4("viewInverse", view_inverse), f3("lightWorldPos", light), f4("lightColor", 1, 1, 1, 1), f4("specular", 1, 1, 1, 1);
    f1("shininess", shininess), f1("specularFactor", factor), f4("ambient", view->ambient[0], view->ambient[1], view->ambient[2], 0), f1("fogPower", view->power), f1("fogMult", view->mult), f1("fogOffset", view->offset), f4("fogColor", view->fog[0], view->fog[1], view->fog[2], 1);
    f1("eta", 1), f1("tankColorFudge", .8), f1("refractionFudge", 3);
}
static void place(const struct group *g, const char *name, float factor) {
    for (NSDictionary *o in scene[@"places"]) {
        if (![o[@"name"] isEqual:@(name)]) continue;
        M w;
        for (int i = 0; i < 16; i++) w.m[i] = [o[@"worldMatrix"][i] floatValue];
        for (int i = 0; i < g->models; i++)
            prepare(&g->model[i], 50, factor), m4("world", w), m4("worldInverse", inverse(w)), m4("worldInverseTranspose", transposed(inverse(w))), G(glDrawElements)(GL_TRIANGLES, g->model[i].count, GL_UNSIGNED_SHORT, 0);
    }
}
static uint32_t chances;
static double chance(void) { return (chances = 134775813u * chances + 1) / 4294967296.; }
static void frame(double clock) {
    const float eye = clock * .06, at[3] = {sinf(eye) * view->eye_radius, view->eye_height, cosf(eye) * view->eye_radius}, to[3] = {sinf(eye + M_PI) * view->target_radius, view->target_height, cosf(eye + M_PI) * view->target_radius};
    float z[3], x[3], y[3], l = 0;
    for (int i = 0; i < 3; i++) z[i] = at[i] - to[i], l += z[i] * z[i];
    for (int i = 0; i < 3; i++) z[i] /= sqrtf(l);
    l = hypotf(z[2], z[0]), x[0] = z[2] / l, x[1] = 0, x[2] = -z[0] / l;
    for (int i = 0; i < 3; i++) y[i] = z[(i + 1) % 3] * x[(i + 2) % 3] - z[(i + 2) % 3] * x[(i + 1) % 3];
    memset(&view_inverse, 0, sizeof(M)), memcpy(view_inverse.m, x, 12), memcpy(view_inverse.m + 4, y, 12), memcpy(view_inverse.m + 8, z, 12), memcpy(view_inverse.m + 12, at, 12), view_inverse.m[15] = 1;
    const float f = 1 / tanf(view->field * M_PI / 360), near = 1, far = 25000;
    M p = {{f, 0, 0, 0, 0, f, 0, 0, 0, 0, (near + far) / (near - far), -1, 0, 0, near * far / (near - far) * 2, 0}};
    view_projection = mul(p, inverse(view_inverse));
    for (int i = 0; i < 3; i++) light[i] = at[i] + 20 * x[i] + 30 * y[i];
    G(glViewport)(0, 0, S, S), G(glColorMask)(1, 1, 1, 1), G(glDepthMask)(1), G(glClearColor)(0, .8, 1, 0), G(glClear)(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT | GL_STENCIL_BUFFER_BIT);
    G(glEnable)(GL_DEPTH_TEST), G(glEnable)(GL_CULL_FACE), G(glDisable)(GL_BLEND), G(glBlendFunc)(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
    for (int i = 0; i < N(base_names); i++) place(&base[i], base_names[i], 1);
    G(glEnable)(GL_BLEND);
    static const struct { int n; float speed, speed_range, radius, radius_range, tail, height, height_range, wave, bend; } kinds[] = {
        {350, 1, 1.5, 30, 25, 10, 0, 16, 1, 2}, {70, 1, 2, 10, 20, 1, 0, 16, -2, 2}, {60, .5, 4, 10, 20, 3, -8, 5, -2, 2}, {10, .5, .5, 50, 3, 1.5, 0, 16, -1, .5}, {10, .5, .5, 45, 3, 1, 0, 16, -.7, .3}};
    chances = 0;
    for (int k = 0; k < N(fish_names); k++) {
        prepare(&fish[k].model[0], 5, .3), f1("fishLength", 10), f1("fishWaveLength", kinds[k].wave), f1("fishBendAmount", kinds[k].bend);
        for (int i = 0; i < kinds[k].n; i++) {
            const double speed = kinds[k].speed + chance() * kinds[k].speed_range, scale = 1 + chance(), rx = kinds[k].radius + chance() * kinds[k].radius_range, ry = 2 + chance() * kinds[k].height_range, rz = kinds[k].radius + chance() * kinds[k].radius_range;
            const double c = (clock * .124 + i * .52) * speed;
            const float a[3] = {sin(c) * rx, sin(c * .556) * ry + 25 + kinds[k].height, cos(c) * rz}, b[3] = {sin(c - .04) * rx, sin(c * .556 - .01) * ry + 25 + kinds[k].height, cos(c - .04) * rz};
            f3("worldPosition", a), f3("nextPosition", b), f1("scale", scale), f1("time", fmod((clock + i) * kinds[k].tail * speed, 2 * M_PI));
            G(glDrawElements)(GL_TRIANGLES, fish[k].model[0].count, GL_UNSIGNED_SHORT, 0);
        }
    }
    G(glDisable)(GL_BLEND), place(&inner, "GlobeInner", 1);
    for (int i = 0; i < N(outside_names); i++) place(&outside[i], outside_names[i], 0);
    G(glColorMask)(0, 0, 0, 1), G(glClearColor)(0, 0, 0, 1), G(glClear)(GL_COLOR_BUFFER_BIT), G(glColorMask)(1, 1, 1, 1);
}
static EGLDisplay display;
static EGLContext context;
static GLuint into[VIEWS];
static bool open_gl(void) {
    const EGLAttrib a[] = {0x3203 /* PLATFORM_ANGLE_TYPE */, 0x3489 /* METAL */, EGL_NONE};
    EGLint n = 0;
    EGLConfig c;
    display = E(eglGetPlatformDisplay)(0x3202 /* PLATFORM_ANGLE */, EGL_DEFAULT_DISPLAY, a);
    if (!E(eglInitialize)(display, NULL, NULL)) return printf("eglInitialize: %x\n", E(eglGetError)()), false;
    E(eglChooseConfig)(display, (EGLint[]){EGL_RENDERABLE_TYPE, EGL_OPENGL_ES3_BIT, EGL_SURFACE_TYPE, EGL_PBUFFER_BIT, EGL_NONE}, &c, 1, &n);
    context = n ? E(eglCreateContext)(display, c, EGL_NO_CONTEXT, (EGLint[]){EGL_CONTEXT_CLIENT_VERSION, 3, EGL_NONE}) : EGL_NO_CONTEXT;
    EGLSurface s = n ? E(eglCreatePbufferSurface)(display, c, (EGLint[]){EGL_WIDTH, 16, EGL_HEIGHT, 16, EGL_NONE}) : EGL_NO_SURFACE;
    if (!context || !E(eglMakeCurrent)(display, s, s, context)) return printf("no OpenGL ES 3 context: %x\n", E(eglGetError)()), false;
    printf("%s\n", G(glGetString)(GL_RENDERER));
    [programs release], [textures release], programs = [[NSMutableDictionary alloc] init], textures = [[NSMutableDictionary alloc] init];
    for (int i = 0; i < N(base_names); i++) base[i] = !strcmp(base_names[i], "GlobeBase") ? load(base_names[i], @"diffuseVertexShader", @"diffuseFragmentShader", false) : load(base_names[i], nil, nil, true);
    for (int i = 0; i < N(fish_names); i++) fish[i] = load(fish_names[i], @"fishVertexShader", i == 0 || i == 2 ? @"fishReflectionFragmentShader" : @"fishNormalMapFragmentShader", true);
    for (int i = 0; i < N(outside_names); i++) outside[i] = i == 2 ? load(outside_names[i], nil, nil, false) : load(outside_names[i], @"diffuseVertexShader", @"diffuseFragmentShader", false);
    inner = load("GlobeInner", @"innerRefractionMapVertexShader", @"innerRefractionMapFragmentShader", true);
    G(glGenFramebuffers)(VIEWS, into);
    for (int i = 0; i < VIEWS; i++) {
        GLuint t, z;
        G(glActiveTexture)(GL_TEXTURE0), G(glGenTextures)(1, &t), G(glBindTexture)(GL_TEXTURE_2D, t), G(glTexStorage2D)(GL_TEXTURE_2D, 1, GL_RGBA8, S, S);
        G(glGenRenderbuffers)(1, &z), G(glBindRenderbuffer)(GL_RENDERBUFFER, z), G(glRenderbufferStorage)(GL_RENDERBUFFER, GL_DEPTH24_STENCIL8, S, S), G(glBindFramebuffer)(GL_FRAMEBUFFER, into[i]);
        G(glFramebufferTexture2D)(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, t, 0), G(glFramebufferRenderbuffer)(GL_FRAMEBUFFER, GL_DEPTH_STENCIL_ATTACHMENT, GL_RENDERBUFFER, z);
        if (G(glCheckFramebufferStatus)(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE) return printf("no framebuffer\n"), false;
    }
    const GLenum e = G(glGetError)();
    return e ? printf("error %x\n", e), false : true;
}
static void close_gl(void) { E(eglMakeCurrent)(display, 0, 0, 0), E(eglDestroyContext)(display, context), E(eglTerminate)(display); }
static bool views(uint8_t *to) { /* all of them queued, then read */
    @autoreleasepool {
        for (int i = 0; i < VIEWS; i++) view = &kViews[i / 2], G(glBindFramebuffer)(GL_FRAMEBUFFER, into[i]), frame(3 + i * 26.2), G(glFlush)();
        for (int i = 0; i < VIEWS; i++) G(glBindFramebuffer)(GL_FRAMEBUFFER, into[i]), G(glReadPixels)(0, 0, S, S, GL_RGBA, GL_UNSIGNED_BYTE, to + i * BYTES);
    }
    const GLenum e = G(glGetError)();
    return e ? printf("error %x\n", e), false : true;
}
/* pixels that differ by more than limit in a color; where: their box */
static unsigned off(const uint8_t *a, const uint8_t *b, int limit, int box[4]) {
    unsigned n = 0;
    box[0] = box[1] = S, box[2] = box[3] = -1;
    for (int i = 0; i < S * S; i++) {
        if (abs(a[4 * i] - b[4 * i]) <= limit && abs(a[4 * i + 1] - b[4 * i + 1]) <= limit && abs(a[4 * i + 2] - b[4 * i + 2]) <= limit) continue;
        n++, box[0] = MIN(box[0], i % S), box[1] = MIN(box[1], i / S), box[2] = MAX(box[2], i % S), box[3] = MAX(box[3], i / S);
    }
    return n;
}
int main(int argc, char **argv) {
    setvbuf(stdout, NULL, _IOLBF, 0), setenv("MALUM_G77_APP", "1", 0);
    @autoreleasepool {
        if (argc == 4 && !strcmp(argv[1], "bake")) return bake(@(argv[2]), @(argv[3]));
        const bool check = argc > 7 && !strcmp(argv[1], "check");
        if (!check && !(argc == 6 && !strcmp(argv[1], "draw"))) return printf("see the top of aquarium.m\n"), 2;
        NSData *d = [NSData dataWithContentsOfFile:@(argv[2])];
        scene = d ? [[NSPropertyListSerialization propertyListWithData:d options:0 format:NULL error:nil] retain] : nil;
        gl = dlopen([@(argv[3]) stringByAppendingString:@"/libGLESv2.dylib"].fileSystemRepresentation, RTLD_NOW), egl = dlopen([@(argv[3]) stringByAppendingString:@"/libEGL.dylib"].fileSystemRepresentation, RTLD_NOW);
        if (!scene || !gl || !egl) return printf("%s\n", scene ? dlerror() : "no scene"), 2;
        if (strcmp(argv[4], "-")) {
            NSBundle *b = [NSBundle bundleWithPath:@(argv[4])];
            our_device = [b load] ? [[b.principalClass alloc] initWithAcceleratorPort:host_service()] : nil;
            if (!our_device) return printf("no plug-in\n"), 2;
        }
        uint8_t *first = malloc(VIEWS * BYTES), *again = malloc(VIEWS * BYTES);
        int box[4], bad = 0;
        if (!open_gl() || !views(first)) return 2;
        [[NSData dataWithBytesNoCopy:first length:VIEWS * BYTES freeWhenDone:NO] writeToFile:@(argv[check ? 6 : 5]) atomically:NO];
        if (!check) return printf("aquarium: drawn\n"), 0;
        NSData *reference = [NSData dataWithContentsOfFile:@(argv[5])];
        if (reference.length != VIEWS * BYTES) return printf("no reference\n"), 2;
        const uint8_t *ref = reference.bytes;
        for (int i = 0; i < VIEWS; i++) { const unsigned n = off(first + i * BYTES, ref + i * BYTES, 24, box); printf("view %d: %u pixels unlike the reference, %d,%d to %d,%d\n", i, n, box[0], box[1], box[2], box[3]); bad += n > 40; }
        unsigned rounds = 0, faulty = 0;
        const double start = CFAbsoluteTimeGetCurrent(), seconds = atof(argv[7]);
        while (CFAbsoluteTimeGetCurrent() - start < seconds) {
            if (!views(again)) return 2;
            rounds++;
            for (int i = 0; i < VIEWS; i++) {
                const unsigned n = off(first + i * BYTES, again + i * BYTES, 0, box);
                if (n && faulty++ < 12) {
                    printf("round %u, view %d: %u pixels unlike the first round, %d,%d to %d,%d\n", rounds, i, n, box[0], box[1], box[2], box[3]);
                    if (faulty == 1) [[NSData dataWithBytes:again + i * BYTES length:BYTES] writeToFile:[@(argv[6]) stringByAppendingFormat:@".view%d", i] atomically:NO];
                }
            }
        }
        printf("again: %u pictures, %u faulty, %.1f a second\n", rounds * VIEWS, faulty, rounds * VIEWS / (CFAbsoluteTimeGetCurrent() - start));
        close_gl();
        for (int w = 8; w < argc; w++) {
            setenv("MALUM_EDGE", argv[w], 1);
            if (!open_gl() || !views(again)) return 2;
            for (int i = 0; i < VIEWS; i++) printf("with '%s', view %d: %u pixels unlike the reference, %u unlike without\n", argv[w], i, off(again + i * BYTES, ref + i * BYTES, 24, box), off(again + i * BYTES, first + i * BYTES, 24, box));
            close_gl();
        }
        printf("aquarium: %s\n", bad || faulty ? "FAILED" : "PASSED");
        return bad || faulty;
    }
}

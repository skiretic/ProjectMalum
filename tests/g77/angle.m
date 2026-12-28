/* OpenGL ES on Metal (ANGLE, as in Chrome, Firefox and WebKit) with this Mac's GPU and with the plug-in on the simulated
 * one: angle FOLDER PLUGIN.bundle [FOLDER for the pictures]. FOLDER holds libEGL.dylib and libGLESv2.dylib, from Firefox for example. */
#define EGL_EGLEXT_PROTOTYPES 1
#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GLES3/gl31.h>
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include <dlfcn.h>
#include <objc/runtime.h>
@interface NSObject (Device)
- (id)initWithAcceleratorPort:(mach_port_t)port;
@end
unsigned host_service(void);
unsigned long host_jobs(void);
extern id<MTLDevice> our_device;
enum { W = 256, H = 256 };
static void *egl, *gl;
/* FAMILY=2002: as if the plug-in had that family, to see what comes after it */
static BOOL (*old_family)(id, SEL, NSInteger);
static BOOL family(id self, SEL _cmd, NSInteger f) {
    const BOOL y = old_family(self, _cmd, f) || (getenv("FAMILY") && f / 1000 == atoi(getenv("FAMILY")) / 1000 && f <= atoi(getenv("FAMILY")));
    return y;
}
#define E(name) ((__typeof__(&name))dlsym(egl, #name))
#define G(name) ((__typeof__(&name))dlsym(gl, #name))
static GLuint shader(GLenum type, const char *text) {
    GLuint s = G(glCreateShader)(type); GLint ok; char log[2000] = "";
    G(glShaderSource)(s, 1, &text, NULL), G(glCompileShader)(s), G(glGetShaderiv)(s, GL_COMPILE_STATUS, &ok);
    if (!ok) G(glGetShaderInfoLog)(s, sizeof(log), NULL, log), printf("shader: %s\n", log);
    return s;
}
static GLuint program(const char *v, const char *f) {
    GLuint p = G(glCreateProgram)(); GLint ok; char log[2000] = "";
    G(glAttachShader)(p, shader(GL_VERTEX_SHADER, v)), G(glAttachShader)(p, shader(GL_FRAGMENT_SHADER, f)), G(glLinkProgram)(p), G(glGetProgramiv)(p, GL_LINK_STATUS, &ok);
    if (!ok) G(glGetProgramInfoLog)(p, sizeof(log), NULL, log), printf("program: %s\n", log);
    return p;
}
static const char *kinds[] = {"clear", "triangle", "texture and blending", "depth and stencil", "4x samples", "points"};
static bool scene(int n, uint8_t *to) {
    const char *v = "#version 300 es\nlayout(location=0) in vec2 p; layout(location=1) in vec4 c; uniform float z; out vec4 k; out vec2 t; void main() { gl_Position = vec4(p, z, 1); gl_PointSize = 24.; k = c; t = p * .5 + .5; }";
    const char *f = "#version 300 es\nprecision highp float; in vec4 k; in vec2 t; uniform sampler2D s; uniform float m; out vec4 o; void main() { o = mix(k, texture(s, t * 3.), m); }";
    static const float a[] = {-.9, -.8, 1, 0, 0, 1, .9, -.7, 0, 1, 0, 1, 0, .9, 0, 0, 1, 1}, b[] = {-.7, .7, 1, 1, 0, .5, .8, .8, 0, 1, 1, .5, .1, -.9, 1, 0, 1, .5};
    GLuint fb, rb, zs, tex;
    while (G(glGetError)()) {} // of the one before
    const int samples = n == 4 ? 4 : 0;
    G(glGenFramebuffers)(1, &fb), G(glBindFramebuffer)(GL_FRAMEBUFFER, fb);
    G(glGenRenderbuffers)(1, &rb), G(glBindRenderbuffer)(GL_RENDERBUFFER, rb), G(glRenderbufferStorageMultisample)(GL_RENDERBUFFER, samples, GL_RGBA8, W, H);
    G(glFramebufferRenderbuffer)(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_RENDERBUFFER, rb);
    if (n == 3) G(glGenRenderbuffers)(1, &zs), G(glBindRenderbuffer)(GL_RENDERBUFFER, zs), G(glRenderbufferStorage)(GL_RENDERBUFFER, GL_DEPTH24_STENCIL8, W, H), G(glFramebufferRenderbuffer)(GL_FRAMEBUFFER, GL_DEPTH_STENCIL_ATTACHMENT, GL_RENDERBUFFER, zs);
    if (G(glCheckFramebufferStatus)(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE) return printf("%s: no framebuffer\n", kinds[n]), false;
    G(glViewport)(0, 0, W, H), G(glClearColor)(.1, .2, .3, 1), G(glClear)(GL_COLOR_BUFFER_BIT | (n == 3 ? GL_DEPTH_BUFFER_BIT | GL_STENCIL_BUFFER_BIT : 0));
    uint32_t dots[64];
    for (int i = 0; i < 64; i++) dots[i] = (i / 8 + i) & 1 ? 0xff20c0ffu : 0x80ff4010u;
    G(glGenTextures)(1, &tex), G(glBindTexture)(GL_TEXTURE_2D, tex), G(glTexImage2D)(GL_TEXTURE_2D, 0, GL_RGBA8, 8, 8, 0, GL_RGBA, GL_UNSIGNED_BYTE, dots), G(glGenerateMipmap)(GL_TEXTURE_2D);
    if (n) {
        GLuint p = program(v, f), vb[2];
        G(glUseProgram)(p), G(glGenBuffers)(2, vb);
        if (n == 2 || n == 3) G(glEnable)(GL_BLEND), G(glBlendFunc)(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
        else G(glDisable)(GL_BLEND);
        if (n == 3) G(glEnable)(GL_DEPTH_TEST), G(glEnable)(GL_STENCIL_TEST), G(glStencilOp)(GL_KEEP, GL_INCR, GL_REPLACE);
        else G(glDisable)(GL_DEPTH_TEST), G(glDisable)(GL_STENCIL_TEST);
        for (int i = 0; i < 2; i++) {
            G(glBindBuffer)(GL_ARRAY_BUFFER, vb[i]), G(glBufferData)(GL_ARRAY_BUFFER, sizeof(a), i ? b : a, GL_STATIC_DRAW);
            G(glEnableVertexAttribArray)(0), G(glVertexAttribPointer)(0, 2, GL_FLOAT, 0, 24, 0), G(glEnableVertexAttribArray)(1), G(glVertexAttribPointer)(1, 4, GL_FLOAT, 0, 24, (void *)8);
            G(glUniform1f)(G(glGetUniformLocation)(p, "z"), i ? .5 : .1), G(glUniform1f)(G(glGetUniformLocation)(p, "m"), n == 2 ? .5 : 0);
            if (n == 3) G(glStencilFunc)(i ? GL_EQUAL : GL_ALWAYS, 0, 255);
            G(glDrawArrays)(n == 5 ? GL_POINTS : GL_TRIANGLES, 0, 3);
        }
    }
    if (samples) {
        GLuint one, r1;
        G(glGenFramebuffers)(1, &one), G(glBindFramebuffer)(GL_DRAW_FRAMEBUFFER, one), G(glGenRenderbuffers)(1, &r1), G(glBindRenderbuffer)(GL_RENDERBUFFER, r1), G(glRenderbufferStorage)(GL_RENDERBUFFER, GL_RGBA8, W, H);
        G(glFramebufferRenderbuffer)(GL_DRAW_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_RENDERBUFFER, r1);
        G(glBlitFramebuffer)(0, 0, W, H, 0, 0, W, H, GL_COLOR_BUFFER_BIT, GL_NEAREST), G(glBindFramebuffer)(GL_FRAMEBUFFER, one);
    }
    G(glReadPixels)(0, 0, W, H, GL_RGBA, GL_UNSIGNED_BYTE, to);
    const GLenum e = G(glGetError)();
    if (e) printf("%s: error %x\n", kinds[n], e);
    return !e;
}
static bool all(uint8_t (*to)[W * H * 4], bool *drawn) {
    const EGLAttrib a[] = {0x3203 /* PLATFORM_ANGLE_TYPE */, 0x3489 /* METAL */, EGL_NONE};
    EGLDisplay d = E(eglGetPlatformDisplay)(0x3202 /* PLATFORM_ANGLE */, EGL_DEFAULT_DISPLAY, a);
    EGLint major, minor, n = 0;
    if (!E(eglInitialize)(d, &major, &minor)) return printf("eglInitialize: %x\n", E(eglGetError)()), false;
    EGLConfig c;
    E(eglChooseConfig)(d, (EGLint[]){EGL_RENDERABLE_TYPE, EGL_OPENGL_ES3_BIT, EGL_SURFACE_TYPE, EGL_PBUFFER_BIT, EGL_NONE}, &c, 1, &n);
    EGLContext x = n ? E(eglCreateContext)(d, c, EGL_NO_CONTEXT, (EGLint[]){EGL_CONTEXT_CLIENT_VERSION, 3, EGL_NONE}) : EGL_NO_CONTEXT;
    EGLSurface s = n ? E(eglCreatePbufferSurface)(d, c, (EGLint[]){EGL_WIDTH, 16, EGL_HEIGHT, 16, EGL_NONE}) : EGL_NO_SURFACE;
    if (!x || !E(eglMakeCurrent)(d, s, s, x)) return printf("no OpenGL ES 3 context: %x, %d configurations\n", E(eglGetError)(), n), false;
    GLint size, most;
    G(glGetIntegerv)(GL_MAX_TEXTURE_SIZE, &size), G(glGetIntegerv)(GL_MAX_SAMPLES, &most);
    printf("%s, %s, textures up to %d, %d samples\n", G(glGetString)(GL_RENDERER), G(glGetString)(GL_VERSION), size, most);
    for (int i = 0; i < 6; i++) drawn[i] = scene(i, to[i]);
    E(eglMakeCurrent)(d, 0, 0, 0), E(eglDestroyContext)(d, x), E(eglTerminate)(d);
    return true;
}
int main(int argc, char **argv) {
    setvbuf(stdout, NULL, _IOLBF, 0), setenv("MALUM_G77_APP", "1", 0);
    char path[2000];
    if (argc < 3) return 2;
    snprintf(path, sizeof(path), "%s/libGLESv2.dylib", argv[1]), gl = dlopen(path, RTLD_NOW);
    snprintf(path, sizeof(path), "%s/libEGL.dylib", argv[1]), egl = dlopen(path, RTLD_NOW);
    if (!gl || !egl) return printf("%s\n", dlerror()), 2;
    static uint8_t x[6][W * H * 4], y[6][W * H * 4];
    bool dx[6] = {0}, dy[6] = {0};
    @autoreleasepool {
        if (!all(x, dx)) return printf("this Mac's GPU does not do it\n"), 2;
        NSBundle *b = [NSBundle bundleWithPath:@(argv[2])];
        our_device = [b load] ? [[b.principalClass alloc] initWithAcceleratorPort:host_service()] : nil;
        if (!our_device) return printf("no plug-in\n"), 2;
        if (getenv("FAMILY")) /* else the plug-in sees who asks */
            old_family = (void *)method_setImplementation(class_getInstanceMethod(object_getClass(our_device), @selector(supportsFamily:)), (IMP)family);
        const unsigned long before = host_jobs();
        int bad = !all(y, dy);
        for (int n = 0; n < 6; n++) {
            unsigned most = 0, off = 0;
            for (int i = 0; i < W * H * 4; i++) { const unsigned v = abs(x[n][i] - y[n][i]); most = MAX(most, v), off += v > 4; }
            for (int k = 0; argc > 3 && k < 2; k++) { // raw pictures, RGBA
                snprintf(path, sizeof(path), "%s/gl-%d-%s.rgba", argv[3], n, k ? "ours" : "mac");
                FILE *f = fopen(path, "wb");
                if (f) fwrite(k ? y[n] : x[n], 1, sizeof(x[n]), f), fclose(f);
            }
            const bool good = dx[n] && dy[n] && off < 40; // edges
            bad += !good;
            printf("%s: this Mac %s, ours %s, %u values off by more than 4, at most %u%s\n", kinds[n], dx[n] ? "yes" : "NO", dy[n] ? "yes" : "NO", off, most, good ? "" : "  WRONG");
        }
        printf("OpenGL ES: %s, %lu jobs\n", bad ? "FAILED" : "PASSED", host_jobs() - before);
        return bad != 0;
    }
}

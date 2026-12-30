/* SPDX-License-Identifier: MIT */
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
/* What pages with WebGL do, a picture for each. */
#define FS "#version 300 es\nprecision highp float; precision highp int; precision highp sampler3D; precision highp sampler2DArray; precision highp sampler2DShadow; in vec4 k; in vec2 t; out vec4 o; "
#define VS "#version 300 es\nprecision highp float; precision highp int; out vec4 k; out vec2 t; "
static GLuint buffer(GLenum target, const void *data, size_t size) {
    GLuint b;
    return G(glGenBuffers)(1, &b), G(glBindBuffer)(target, b), G(glBufferData)(target, size, data, GL_STATIC_DRAW), b;
}
static GLuint texture(GLenum target, GLenum inside, int w, int h, int d, GLenum format, GLenum type, const void *data, GLenum filter) {
    GLuint x;
    G(glGenTextures)(1, &x), G(glBindTexture)(target, x), G(glPixelStorei)(GL_UNPACK_ALIGNMENT, 1);
    for (int i = 0; i < (target == GL_TEXTURE_CUBE_MAP ? 6 : 1); i++)
        if (d) G(glTexImage3D)(target, 0, inside, w, h, d, 0, format, type, data);
        else G(glTexImage2D)(target == GL_TEXTURE_CUBE_MAP ? GL_TEXTURE_CUBE_MAP_POSITIVE_X + i : target, 0, inside, w, h, 0, format, type, data ? (char *)data + 16 * i : NULL);
    G(glTexParameteri)(target, GL_TEXTURE_MIN_FILTER, filter), G(glTexParameteri)(target, GL_TEXTURE_MAG_FILTER, filter == GL_NEAREST ? GL_NEAREST : GL_LINEAR);
    G(glTexParameteri)(target, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE), G(glTexParameteri)(target, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    return x;
}
static void use(GLuint p, const char *name, int unit) { G(glUniform1i)(G(glGetUniformLocation)(p, name), unit); }
#define QUAD "vec2 q(int i) { return vec2(i & 1, i >> 1) * 2. - 1.; } "
#define FULL VS QUAD "void main() { gl_Position = vec4(q(gl_VertexID), 0, 1); t = q(gl_VertexID) * .5 + .5; k = vec4(t, 0, 1); }"
static const char *webgl[] = {"8 attributes, 8 buffers", "16 attributes, 16 buffers", "steps of instances", "attributes switched off", "texture in the vertex shader", "16 textures",
    "cube, 3D, array", "transform feedback", "4 pictures at once", "12 uniform blocks", "loop, fan, strips, bytes as indices", "shadow map", "depth written, derivatives", "integer attributes",
    "2000 draws", "blending", "small texture formats", "float pictures", "nothing rasterized", "samples counted", "200 textures", "old formats", "mipmaps", "whole numbers as floats", "parts of textures"};
enum { OLD = 6, KINDS = OLD + sizeof(webgl) / sizeof(webgl[0]) };
static bool page(int n, uint8_t *to) {
    GLuint fb, rb, p = 0, va, x;
    while (G(glGetError)()) {}
    G(glGenVertexArrays)(1, &va), G(glBindVertexArray)(va), G(glDisable)(GL_BLEND), G(glDisable)(GL_DEPTH_TEST), G(glDisable)(GL_STENCIL_TEST);
    rb = texture(GL_TEXTURE_2D, GL_RGBA8, W, H, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL, GL_NEAREST);
    G(glGenFramebuffers)(1, &fb), G(glBindFramebuffer)(GL_FRAMEBUFFER, fb), G(glFramebufferTexture2D)(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, rb, 0);
    G(glViewport)(0, 0, W, H), G(glClearColor)(.1, .2, .3, 1), G(glClear)(GL_COLOR_BUFFER_BIT), G(glActiveTexture)(GL_TEXTURE0);
    uint8_t noise[4096 * 4];
    for (int i = 0; i < (int)sizeof(noise); i++) noise[i] = (i * 37 + i / 7 * 11 + (i >> 5) * 91) & 255;
    float quad[8] = {-1, -1, 1, -1, -1, 1, 1, 1};
    char v[6000], f[6000];
    if (n <= 1) { /* each attribute shifts the color */
        const int count = n ? 16 : 8;
        int a = snprintf(v, sizeof(v), VS "layout(location=0) in vec2 p;"), b = 0;
        char sum[1000] = "";
        for (int i = 1; i < count; i++) a += snprintf(v + a, sizeof(v) - a, "layout(location=%d) in vec%d a%d;", i, i % 4 + 1 > 1 ? i % 4 + 1 : 2, i);
        for (int i = 1; i < count; i++) b += snprintf(sum + b, sizeof(sum) - b, "k = fract(k * 1.3 + vec4(a%d.xy, a%d.yx) * .37);", i, i);
        snprintf(v + a, sizeof(v) - a, "void main() { gl_Position = vec4(p, 0, 1); t = p; k = vec4(.1); %s }", sum);
        p = program(v, FS "void main() { o = k; }");
        G(glUseProgram)(p);
        for (int i = 0; i < count; i++) {
            float d[4 * 5];
            for (int k = 0; k < 20; k++) d[k] = i ? ((k * 7 + i * 5) % 11) / 11.f : 0;
            if (!i) for (int k = 0; k < 4; k++) memcpy(d + 5 * k, quad + 2 * k, 8);
            buffer(GL_ARRAY_BUFFER, d, sizeof(d)), G(glEnableVertexAttribArray)(i), G(glVertexAttribPointer)(i, i ? (i % 4 + 1 > 1 ? i % 4 + 1 : 2) : 2, GL_FLOAT, 0, 20, 0);
        }
        G(glDrawArrays)(GL_TRIANGLE_STRIP, 0, 4);
    } else if (n == 2) {
        p = program(VS "layout(location=0) in vec2 p; layout(location=1) in vec2 at; layout(location=2) in float a; layout(location=3) in float b; layout(location=4) in float c;"
                    "void main() { gl_Position = vec4(p * .055 + at, 0, 1); t = p; k = vec4(a, b, c, 1); }", FS "void main() { o = k; }");
        G(glUseProgram)(p);
        float at[256 * 2], step[256];
        for (int i = 0; i < 256; i++) at[2 * i] = (i % 16 + .5) / 8 - 1, at[2 * i + 1] = (i / 16 + .5) / 8 - 1, step[i] = (i * 37 % 256) / 255.f;
        buffer(GL_ARRAY_BUFFER, quad, 32), G(glEnableVertexAttribArray)(0), G(glVertexAttribPointer)(0, 2, GL_FLOAT, 0, 0, 0);
        buffer(GL_ARRAY_BUFFER, at, sizeof(at)), G(glEnableVertexAttribArray)(1), G(glVertexAttribPointer)(1, 2, GL_FLOAT, 0, 0, 0), G(glVertexAttribDivisor)(1, 1);
        for (int i = 2; i < 5; i++) buffer(GL_ARRAY_BUFFER, step, sizeof(step)), G(glEnableVertexAttribArray)(i), G(glVertexAttribPointer)(i, 1, GL_FLOAT, 0, 0, 0), G(glVertexAttribDivisor)(i, i == 2 ? 3 : i == 3 ? 4 : 7);
        G(glDrawArraysInstanced)(GL_TRIANGLE_STRIP, 0, 4, 256);
    } else if (n == 3) {
        p = program(VS "layout(location=0) in vec2 p; layout(location=1) in vec4 a; layout(location=2) in vec3 b; void main() { gl_Position = vec4(p, 0, 1); t = p; k = a + vec4(b, 0); }", FS "void main() { o = k; }");
        G(glUseProgram)(p), buffer(GL_ARRAY_BUFFER, quad, 32), G(glEnableVertexAttribArray)(0), G(glVertexAttribPointer)(0, 2, GL_FLOAT, 0, 0, 0);
        G(glDisableVertexAttribArray)(1), G(glDisableVertexAttribArray)(2), G(glVertexAttrib4f)(1, .2, .4, .1, 1), G(glVertexAttrib3f)(2, .1, 0, .5), G(glDrawArrays)(GL_TRIANGLE_STRIP, 0, 4);
    } else if (n == 4) {
        p = program(VS QUAD "uniform sampler2D s; void main() { int i = gl_VertexID / 6, c = gl_VertexID % 6; vec4 h = texelFetch(s, ivec2(i % 16, i / 16), 0); vec4 l = textureLod(s, vec2(i % 16, i / 16) / 16., 0.);"
                    "gl_Position = vec4((vec2(i % 16, i / 16) + .5) / 8. - 1. + q(c < 3 ? c : 6 - c) * .06 * h.x, 0, 1); k = vec4(h.yz, l.x, 1); t = vec2(0); }", FS "void main() { o = k; }");
        texture(GL_TEXTURE_2D, GL_RGBA8, 16, 16, 0, GL_RGBA, GL_UNSIGNED_BYTE, noise, GL_NEAREST);
        G(glUseProgram)(p), use(p, "s", 0), G(glDrawArrays)(GL_TRIANGLES, 0, 1536);
    } else if (n == 5) {
        int a = snprintf(f, sizeof(f), FS);
        for (int i = 0; i < 16; i++) a += snprintf(f + a, sizeof(f) - a, "uniform sampler2D s%d;", i);
        a += snprintf(f + a, sizeof(f) - a, "void main() { o = vec4(0);");
        for (int i = 0; i < 16; i++) a += snprintf(f + a, sizeof(f) - a, "o = fract(o * 1.1 + texture(s%d, t * %d.) * .2);", i, i % 5 + 1);
        snprintf(f + a, sizeof(f) - a, "}");
        p = program(FULL, f), G(glUseProgram)(p);
        for (int i = 0; i < 16; i++) {
            char name[8];
            snprintf(name, sizeof(name), "s%d", i), G(glActiveTexture)(GL_TEXTURE0 + i), texture(GL_TEXTURE_2D, GL_RGBA8, 4 + i, 5, 0, GL_RGBA, GL_UNSIGNED_BYTE, noise + 64 * i, GL_NEAREST), use(p, name, i);
        }
        G(glDrawArrays)(GL_TRIANGLE_STRIP, 0, 4);
    } else if (n == 6) {
        p = program(FULL, FS "uniform samplerCube c; uniform sampler3D d; uniform sampler2DArray a; void main() { vec2 q = t * 2. - 1.; o = t.y < .33 ? texture(c, vec3(q, t.x - .4)) : t.y < .66 ? texture(d, vec3(t, t.x)) : texture(a, vec3(t, floor(t.x * 4.))); o.a = 1.; }");
        G(glUseProgram)(p);
        G(glActiveTexture)(GL_TEXTURE0), texture(GL_TEXTURE_CUBE_MAP, GL_RGBA8, 4, 4, 0, GL_RGBA, GL_UNSIGNED_BYTE, noise, GL_NEAREST), use(p, "c", 0);
        G(glActiveTexture)(GL_TEXTURE1), texture(GL_TEXTURE_3D, GL_RGBA8, 8, 8, 8, GL_RGBA, GL_UNSIGNED_BYTE, noise, GL_LINEAR), use(p, "d", 1), G(glTexParameteri)(GL_TEXTURE_3D, GL_TEXTURE_WRAP_R, GL_CLAMP_TO_EDGE);
        G(glActiveTexture)(GL_TEXTURE2), texture(GL_TEXTURE_2D_ARRAY, GL_RGBA8, 8, 8, 4, GL_RGBA, GL_UNSIGNED_BYTE, noise, GL_NEAREST), use(p, "a", 2);
        G(glDrawArrays)(GL_TRIANGLE_STRIP, 0, 4);
    } else if (n == 7 || n == 18) { /* the vertex shader's results into a buffer, then drawn from it */
        const char *names[] = {"gl_Position", "k"};
        GLint ok;
        GLuint w = G(glCreateProgram)(), tf, r = buffer(GL_ARRAY_BUFFER, NULL, 32 * 96);
        G(glAttachShader)(w, shader(GL_VERTEX_SHADER, VS "void main() { float a = float(gl_VertexID) * .7; gl_Position = vec4(cos(a), sin(a * 1.3), 0, 1); k = vec4(fract(a), fract(a * 3.), .5, 1); t = vec2(0); }"));
        G(glAttachShader)(w, shader(GL_FRAGMENT_SHADER, FS "void main() { o = k; }")), G(glTransformFeedbackVaryings)(w, 2, names, GL_INTERLEAVED_ATTRIBS), G(glLinkProgram)(w), G(glGetProgramiv)(w, GL_LINK_STATUS, &ok);
        if (!ok) return printf("%s: not linked\n", webgl[n]), false;
        G(glUseProgram)(w), G(glGenTransformFeedbacks)(1, &tf), G(glBindTransformFeedback)(GL_TRANSFORM_FEEDBACK, tf), G(glBindBuffer)(GL_ARRAY_BUFFER, 0), G(glBindBufferBase)(GL_TRANSFORM_FEEDBACK_BUFFER, 0, r);
        if (n == 18) G(glEnable)(GL_RASTERIZER_DISCARD);
        G(glBeginTransformFeedback)(GL_TRIANGLES), G(glDrawArrays)(GL_TRIANGLES, 0, 48), G(glEndTransformFeedback)(), G(glDisable)(GL_RASTERIZER_DISCARD), G(glBindBufferBase)(GL_TRANSFORM_FEEDBACK_BUFFER, 0, 0), G(glBindTransformFeedback)(GL_TRANSFORM_FEEDBACK, 0);
        p = program(VS "layout(location=0) in vec4 p; layout(location=1) in vec4 c; void main() { gl_Position = p * vec4(.5, .5, 1, 1); k = c.zyxw; t = vec2(0); }", FS "void main() { o = k; }");
        G(glUseProgram)(p), G(glBindBuffer)(GL_ARRAY_BUFFER, r), G(glEnableVertexAttribArray)(0), G(glVertexAttribPointer)(0, 4, GL_FLOAT, 0, 32, 0), G(glEnableVertexAttribArray)(1), G(glVertexAttribPointer)(1, 4, GL_FLOAT, 0, 32, (void *)16);
        G(glDrawArrays)(GL_TRIANGLES, 0, 48);
    } else if (n == 8 || n == 17) {
        GLuint more, tx[4];
        static const GLenum in[] = {GL_RGBA16F, GL_RGBA8, GL_R11F_G11F_B10F, GL_RGBA32F}, of[] = {GL_RGBA, GL_RGBA, GL_RGB, GL_RGBA}, all[] = {GL_COLOR_ATTACHMENT0, GL_COLOR_ATTACHMENT1, GL_COLOR_ATTACHMENT2, GL_COLOR_ATTACHMENT3};
        G(glGetString)(GL_EXTENSIONS), G(glGenFramebuffers)(1, &more), G(glBindFramebuffer)(GL_FRAMEBUFFER, more);
        for (int i = 0; i < 4; i++) {
            const int k = n == 8 ? 1 : i;
            tx[i] = texture(GL_TEXTURE_2D, in[k], W, H, 0, of[k], k == 1 ? GL_UNSIGNED_BYTE : GL_FLOAT, NULL, GL_NEAREST), G(glFramebufferTexture2D)(GL_FRAMEBUFFER, all[i], GL_TEXTURE_2D, tx[i], 0);
        }
        if (G(glCheckFramebufferStatus)(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE) return printf("%s: no framebuffer\n", webgl[n]), false;
        G(glDrawBuffers)(4, all);
        GLuint w = program(FULL, "#version 300 es\nprecision highp float; in vec4 k; in vec2 t; layout(location=0) out vec4 a; layout(location=1) out vec4 b; layout(location=2) out vec4 c; layout(location=3) out vec4 d; void main() { a = k; b = k.yxzw; c = vec4(t.x * t.y, .3, t); d = 1. - k * .5; }");
        G(glUseProgram)(w), G(glDrawArrays)(GL_TRIANGLE_STRIP, 0, 4), G(glBindFramebuffer)(GL_FRAMEBUFFER, fb);
        p = program(FULL, FS "uniform sampler2D a, b, c, d; void main() { ivec2 i = ivec2(gl_FragCoord.xy); o = (i.x & 128) == 0 ? (i.y & 128) == 0 ? texelFetch(a, i, 0) : texelFetch(b, i, 0) : (i.y & 128) == 0 ? texelFetch(c, i, 0) : texelFetch(d, i, 0); }");
        G(glUseProgram)(p);
        for (int i = 0; i < 4; i++) G(glActiveTexture)(GL_TEXTURE0 + i), G(glBindTexture)(GL_TEXTURE_2D, tx[i]), use(p, (char[]){'a' + i, 0}, i);
        G(glDrawArrays)(GL_TRIANGLE_STRIP, 0, 4);
    } else if (n == 9) {
        int a = snprintf(f, sizeof(f), FS);
        for (int i = 0; i < 12; i++) a += snprintf(f + a, sizeof(f) - a, "layout(std140) uniform B%d { vec4 b%d[4]; };", i, i);
        a += snprintf(f + a, sizeof(f) - a, "void main() { int j = int(t.x * 4.); o = vec4(0);");
        for (int i = 0; i < 12; i++) a += snprintf(f + a, sizeof(f) - a, "o = fract(o + b%d[(j + %d) & 3] * t.y);", i, i);
        snprintf(f + a, sizeof(f) - a, "}");
        p = program(FULL, f), G(glUseProgram)(p);
        for (int i = 0; i < 12; i++) {
            float d[16];
            char name[8];
            for (int k = 0; k < 16; k++) d[k] = ((k * 5 + i * 3) % 13) / 13.f;
            snprintf(name, sizeof(name), "B%d", i), G(glBindBufferBase)(GL_UNIFORM_BUFFER, i, buffer(GL_UNIFORM_BUFFER, d, 64)), G(glUniformBlockBinding)(p, G(glGetUniformBlockIndex)(p, name), i);
        }
        G(glDrawArrays)(GL_TRIANGLE_STRIP, 0, 4);
    } else if (n == 10) {
        p = program(VS "layout(location=0) in vec2 p; uniform vec2 a; void main() { gl_Position = vec4(p * .4 + a, 0, 1); k = vec4(p * .5 + .5, 1, 1); t = p; }", FS "void main() { o = k; }");
        float d[20];
        for (int i = 0; i < 10; i++) d[2 * i] = cos(i * .6), d[2 * i + 1] = sin(i * .6);
        static const uint8_t bytes[] = {0, 1, 2, 255, 5, 4, 3, 7, 255, 9, 8, 6};
        G(glUseProgram)(p), buffer(GL_ARRAY_BUFFER, d, sizeof(d)), G(glEnableVertexAttribArray)(0), G(glVertexAttribPointer)(0, 2, GL_FLOAT, 0, 0, 0), buffer(GL_ELEMENT_ARRAY_BUFFER, bytes, 12);
        static const GLenum how[] = {GL_TRIANGLE_FAN, GL_TRIANGLE_STRIP, GL_TRIANGLE_FAN, GL_TRIANGLES};
        G(glEnable)(GL_PRIMITIVE_RESTART_FIXED_INDEX);
        for (int i = 0; i < 4; i++) {
            G(glUniform2f)(G(glGetUniformLocation)(p, "a"), i & 1 ? .5 : -.5, i & 2 ? .5 : -.5);
            if (i < 1) G(glDrawArrays)(how[i], 0, 10);
            else G(glDrawElements)(how[i], i == 3 ? 3 : 12, GL_UNSIGNED_BYTE, i == 3 ? (void *)4 : 0);
        }
        G(glDisable)(GL_PRIMITIVE_RESTART_FIXED_INDEX);
        G(glUniform2f)(G(glGetUniformLocation)(p, "a"), 0, 0), G(glDrawArrays)(GL_LINE_LOOP, 0, 10), G(glDrawArrays)(GL_LINE_STRIP, 0, 5);
    } else if (n == 11) {
        GLuint z = texture(GL_TEXTURE_2D, GL_DEPTH_COMPONENT24, 64, 64, 0, GL_DEPTH_COMPONENT, GL_UNSIGNED_INT, NULL, GL_NEAREST), one;
        G(glGenFramebuffers)(1, &one), G(glBindFramebuffer)(GL_FRAMEBUFFER, one), G(glFramebufferTexture2D)(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, GL_TEXTURE_2D, z, 0), G(glDrawBuffers)(1, (GLenum[]){GL_NONE});
        if (G(glCheckFramebufferStatus)(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE) return printf("%s: no framebuffer\n", webgl[n]), false;
        G(glViewport)(0, 0, 64, 64), G(glClearDepthf)(1), G(glClear)(GL_DEPTH_BUFFER_BIT), G(glEnable)(GL_DEPTH_TEST);
        GLuint w = program(VS QUAD "void main() { vec2 p = q(gl_VertexID); gl_Position = vec4(p * .6, p.x * .5, 1); k = vec4(1); t = p; }", FS "void main() { o = k; }");
        G(glUseProgram)(w), G(glDrawArrays)(GL_TRIANGLE_STRIP, 0, 4), G(glDisable)(GL_DEPTH_TEST), G(glBindFramebuffer)(GL_FRAMEBUFFER, fb), G(glViewport)(0, 0, W, H);
        G(glTexParameteri)(GL_TEXTURE_2D, GL_TEXTURE_COMPARE_MODE, GL_COMPARE_REF_TO_TEXTURE), G(glTexParameteri)(GL_TEXTURE_2D, GL_TEXTURE_COMPARE_FUNC, GL_LEQUAL);
        p = program(FULL, FS "uniform sampler2DShadow s; void main() { o = vec4(texture(s, vec3(t, .4)), texture(s, vec3(t, t.y)), .5, 1); }");
        G(glUseProgram)(p), use(p, "s", 0), G(glDrawArrays)(GL_TRIANGLE_STRIP, 0, 4);
    } else if (n == 12) {
        G(glGenRenderbuffers)(1, &x), G(glBindRenderbuffer)(GL_RENDERBUFFER, x), G(glRenderbufferStorage)(GL_RENDERBUFFER, GL_DEPTH_COMPONENT16, W, H), G(glFramebufferRenderbuffer)(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, GL_RENDERBUFFER, x);
        G(glClear)(GL_DEPTH_BUFFER_BIT), G(glEnable)(GL_DEPTH_TEST);
        p = program(FULL, FS "uniform float a; void main() { vec2 q = t - .5; if (length(q) > .48) discard; gl_FragDepth = fract(length(q) * 4. + a); o = vec4(fwidth(t.x) * 50., abs(dFdx(q.x * q.y)) * 90., a, 1); }"), G(glUseProgram)(p);
        for (int i = 0; i < 3; i++) G(glUniform1f)(G(glGetUniformLocation)(p, "a"), i * .3), G(glDrawArrays)(GL_TRIANGLE_STRIP, 0, 4);
    } else if (n == 13) {
        p = program(VS "layout(location=0) in vec2 p; layout(location=1) in uvec4 a; layout(location=2) in ivec2 b; layout(location=3) in vec4 c; layout(location=4) in vec4 d;"
                    "void main() { gl_Position = vec4(p, 0, 1); t = p; k = fract(vec4(a) / 255. + vec4(b, b) / 300. + c + d); }", FS "void main() { o = k; }");
        G(glUseProgram)(p), buffer(GL_ARRAY_BUFFER, quad, 32), G(glEnableVertexAttribArray)(0), G(glVertexAttribPointer)(0, 2, GL_FLOAT, 0, 0, 0);
        buffer(GL_ARRAY_BUFFER, noise, 256);
        for (int i = 1; i < 5; i++) G(glEnableVertexAttribArray)(i);
        G(glVertexAttribIPointer)(1, 4, GL_UNSIGNED_BYTE, 24, (void *)3), G(glVertexAttribIPointer)(2, 2, GL_SHORT, 24, (void *)8), G(glVertexAttribPointer)(3, 4, GL_UNSIGNED_INT_2_10_10_10_REV, 1, 24, (void *)12), G(glVertexAttribPointer)(4, 3, GL_SHORT, 1, 24, (void *)16);
        G(glDrawArrays)(GL_TRIANGLE_STRIP, 0, 4);
    } else if (n == 14 || n == 20) {
        p = program(VS QUAD "uniform vec4 a; void main() { gl_Position = vec4(q(gl_VertexID) * a.z + a.xy, 0, 1); t = q(gl_VertexID); k = a.xyzw; }", FS "uniform sampler2D s; uniform vec4 c; void main() { o = c + texture(s, t) * .5; }");
        G(glUseProgram)(p), use(p, "s", 0);
        const int count = n == 14 ? 2000 : 200;
        texture(GL_TEXTURE_2D, GL_RGBA8, 4, 4, 0, GL_RGBA, GL_UNSIGNED_BYTE, noise, GL_NEAREST);
        for (int i = 0; i < count; i++) {
            if (n == 20) texture(GL_TEXTURE_2D, GL_RGBA8, 4, 4, 0, GL_RGBA, GL_UNSIGNED_BYTE, noise + 64 * i, GL_NEAREST);
            G(glUniform4f)(G(glGetUniformLocation)(p, "a"), i * 37 % 100 / 50. - 1, i * 61 % 97 / 48. - 1, .04, 1), G(glUniform4f)(G(glGetUniformLocation)(p, "c"), i % 7 / 14., i % 5 / 10., i % 3 / 6., .5), G(glDrawArrays)(GL_TRIANGLE_STRIP, 0, 4);
        }
    } else if (n == 15) {
        p = program(VS QUAD "uniform vec3 a; void main() { gl_Position = vec4(q(gl_VertexID) * .22 + a.xy, a.z, 1); t = q(gl_VertexID) * .5 + .5; k = vec4(t, .3, t.x); }", FS "void main() { o = k; }");
        static const GLenum s[] = {GL_ONE, GL_SRC_ALPHA, GL_CONSTANT_COLOR, GL_DST_COLOR, GL_ONE_MINUS_DST_ALPHA, GL_SRC_ALPHA_SATURATE, GL_ONE, GL_ONE}, d[] = {GL_ONE, GL_ONE_MINUS_SRC_ALPHA, GL_ONE_MINUS_CONSTANT_ALPHA, GL_ZERO, GL_ONE, GL_ONE, GL_ONE, GL_ONE},
                            m[] = {GL_FUNC_ADD, GL_FUNC_ADD, GL_FUNC_ADD, GL_FUNC_ADD, GL_FUNC_SUBTRACT, GL_FUNC_REVERSE_SUBTRACT, GL_MIN, GL_MAX};
        G(glUseProgram)(p), G(glEnable)(GL_BLEND), G(glBlendColor)(.2, .5, .7, .4);
        for (int i = 0; i < 16; i++) {
            G(glBlendFunc)(s[i & 7], d[i & 7]), G(glBlendEquationSeparate)(m[i & 7], m[(i + i / 8) & 7]), G(glColorMask)(i != 9, i != 10, i != 11, 1);
            G(glUniform3f)(G(glGetUniformLocation)(p, "a"), (i % 4) * .5 - .75, (i / 4) * .5 - .75, 0), G(glDrawArrays)(GL_TRIANGLE_STRIP, 0, 4);
        }
        G(glColorMask)(1, 1, 1, 1), G(glDisable)(GL_BLEND), G(glBlendEquation)(GL_FUNC_ADD);
    } else if (n == 16 || n == 21) {
        static const struct { GLenum in, of, type; } a[] = {{GL_R8, GL_RED, GL_UNSIGNED_BYTE}, {GL_RG8, GL_RG, GL_UNSIGNED_BYTE}, {GL_RGB8, GL_RGB, GL_UNSIGNED_BYTE}, {GL_RGB565, GL_RGB, GL_UNSIGNED_SHORT_5_6_5}, {GL_RGBA4, GL_RGBA, GL_UNSIGNED_SHORT_4_4_4_4}, {GL_RGB5_A1, GL_RGBA, GL_UNSIGNED_SHORT_5_5_5_1},
            {GL_SRGB8_ALPHA8, GL_RGBA, GL_UNSIGNED_BYTE}, {GL_RGB10_A2, GL_RGBA, GL_UNSIGNED_INT_2_10_10_10_REV}, {GL_R11F_G11F_B10F, GL_RGB, GL_UNSIGNED_INT_10F_11F_11F_REV}, {GL_RGB9_E5, GL_RGB, GL_UNSIGNED_INT_5_9_9_9_REV}, {GL_RGBA8_SNORM, GL_RGBA, GL_BYTE}, {GL_R8_SNORM, GL_RED, GL_BYTE},
            {GL_LUMINANCE, GL_LUMINANCE, GL_UNSIGNED_BYTE}, {GL_ALPHA, GL_ALPHA, GL_UNSIGNED_BYTE}, {GL_LUMINANCE_ALPHA, GL_LUMINANCE_ALPHA, GL_UNSIGNED_BYTE}, {GL_RGBA, GL_RGBA, GL_UNSIGNED_BYTE}};
        p = program(VS QUAD "uniform vec2 a; void main() { gl_Position = vec4(q(gl_VertexID) * .22 + a, 0, 1); t = q(gl_VertexID) * .5 + .5; k = vec4(t, .3, t.x); }", FS "uniform sampler2D s; void main() { vec4 c = texture(s, t); o = vec4(abs(c.rgb) * .7 + c.a * .3, 1); }");
        G(glUseProgram)(p), use(p, "s", 0);
        for (int i = n == 16 ? 0 : 12, k = 0; i < (n == 16 ? 12 : 16); i++, k++) {
            uint8_t few[64 * 4];
            for (int j = 0; j < 256; j++) few[j] = a[i].type == GL_UNSIGNED_INT_10F_11F_11F_REV ? (noise[j] & 0x37) : noise[j]; /* no infinity */
            texture(GL_TEXTURE_2D, a[i].in, 8, 8, 0, a[i].of, a[i].type, few, GL_NEAREST);
            G(glUniform2f)(G(glGetUniformLocation)(p, "a"), (k % 4) * .5 - .75, (k / 4) * .5 - .75), G(glDrawArrays)(GL_TRIANGLE_STRIP, 0, 4);
        }
    } else if (n == 19) {
        GLuint q[2], seen[2] = {9, 9};
        p = program(VS QUAD "uniform float z; void main() { gl_Position = vec4(q(gl_VertexID) * .5, z, 1); k = vec4(z, .5, 0, 1); t = vec2(0); }", FS "void main() { o = k; }");
        G(glGenRenderbuffers)(1, &x), G(glBindRenderbuffer)(GL_RENDERBUFFER, x), G(glRenderbufferStorage)(GL_RENDERBUFFER, GL_DEPTH_COMPONENT24, W, H), G(glFramebufferRenderbuffer)(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, GL_RENDERBUFFER, x);
        G(glClear)(GL_DEPTH_BUFFER_BIT), G(glEnable)(GL_DEPTH_TEST), G(glUseProgram)(p), G(glGenQueries)(2, q);
        for (int i = 0; i < 2; i++) G(glUniform1f)(G(glGetUniformLocation)(p, "z"), i * .5), G(glBeginQuery)(GL_ANY_SAMPLES_PASSED, q[i]), G(glDrawArrays)(GL_TRIANGLE_STRIP, 0, 4), G(glEndQuery)(GL_ANY_SAMPLES_PASSED);
        for (int i = 0; i < 2; i++) G(glGetQueryObjectuiv)(q[i], GL_QUERY_RESULT, seen + i);
        if (seen[0] != 1 || seen[1]) return printf("%s: %u %u\n", webgl[n], seen[0], seen[1]), false;
    } else if (n == 22) {
        p = program(FULL, FS "uniform sampler2D s; void main() { o = t.y < .5 ? texture(s, vec2(t.x, t.y * 9.)) : textureLod(s, t, floor(t.x * 7.) + .2); }");
        texture(GL_TEXTURE_2D, GL_RGBA8, 64, 64, 0, GL_RGBA, GL_UNSIGNED_BYTE, noise, GL_LINEAR), G(glGenerateMipmap)(GL_TEXTURE_2D);
        G(glTexParameteri)(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST_MIPMAP_NEAREST), G(glTexParameteri)(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST), G(glTexParameteri)(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_REPEAT);
        G(glUseProgram)(p), use(p, "s", 0), G(glDrawArrays)(GL_TRIANGLE_STRIP, 0, 4);
    } else if (n == 23) {
        p = program(VS "layout(location=0) in vec2 p; layout(location=1) in vec4 a; layout(location=2) in vec2 b; layout(location=3) in vec3 c; layout(location=4) in vec4 d;"
                    "void main() { gl_Position = vec4(p, 0, 1); t = p; k = fract(a / 255. + b.xyxy / 300. + c.xyzx / 700. + d / 200.); }", FS "void main() { o = k; }");
        G(glUseProgram)(p), buffer(GL_ARRAY_BUFFER, quad, 32), G(glEnableVertexAttribArray)(0), G(glVertexAttribPointer)(0, 2, GL_FLOAT, 0, 0, 0), buffer(GL_ARRAY_BUFFER, noise, 256);
        static const GLenum type[] = {GL_UNSIGNED_BYTE, GL_SHORT, GL_UNSIGNED_SHORT, GL_BYTE};
        for (int i = 1; i < 5; i++) G(glEnableVertexAttribArray)(i), G(glVertexAttribPointer)(i, (int[]){4, 2, 3, 4}[i - 1], type[i - 1], 0, 24, (void *)(long)(4 * i));
        G(glDrawArrays)(GL_TRIANGLE_STRIP, 0, 4);
    } else {
        GLuint z = texture(GL_TEXTURE_2D, GL_RGBA8, 64, 64, 0, GL_RGBA, GL_UNSIGNED_BYTE, noise, GL_NEAREST);
        p = program(FULL, FS "uniform sampler2D s; void main() { o = texture(s, t); }"), G(glUseProgram)(p), use(p, "s", 0), G(glDrawArrays)(GL_TRIANGLE_STRIP, 0, 4);
        G(glTexSubImage2D)(GL_TEXTURE_2D, 0, 5, 9, 30, 20, GL_RGBA, GL_UNSIGNED_BYTE, noise + 777), G(glCopyTexSubImage2D)(GL_TEXTURE_2D, 0, 40, 40, 10, 10, 20, 20);
        G(glEnable)(GL_SCISSOR_TEST), G(glScissor)(20, 30, 200, 180), G(glDrawArrays)(GL_TRIANGLE_STRIP, 0, 4), G(glDisable)(GL_SCISSOR_TEST), (void)z;
    }
    G(glReadPixels)(0, 0, W, H, GL_RGBA, GL_UNSIGNED_BYTE, to);
    const GLenum e = G(glGetError)();
    G(glBindVertexArray)(0);
    GLenum (*lost)(void) = dlsym(gl, "glGetGraphicsResetStatusEXT");
    if (e) printf("%s: error %x, context %x\n", webgl[n], e, lost ? lost() : 1);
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
    for (int i = 0; i < KINDS; i++)
        if (!getenv("ONLY") || atoi(getenv("ONLY")) == i) drawn[i] = i < OLD ? scene(i, to[i]) : page(i - OLD, to[i]);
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
    static uint8_t x[KINDS][W * H * 4], y[KINDS][W * H * 4];
    bool dx[KINDS] = {0}, dy[KINDS] = {0};
    @autoreleasepool {
        if (!all(x, dx)) return printf("this Mac's GPU does not do it\n"), 2;
        NSBundle *b = [NSBundle bundleWithPath:@(argv[2])];
        our_device = [b load] ? [[b.principalClass alloc] initWithAcceleratorPort:host_service()] : nil;
        if (!our_device) return printf("no plug-in\n"), 2;
        if (getenv("FAMILY")) /* else the plug-in sees who asks */
            old_family = (void *)method_setImplementation(class_getInstanceMethod(object_getClass(our_device), @selector(supportsFamily:)), (IMP)family);
        const unsigned long before = host_jobs();
        int bad = !all(y, dy);
        for (int n = 0; n < KINDS; n++) {
            if (getenv("ONLY") && atoi(getenv("ONLY")) != n) continue;
            const char *kind = n < OLD ? kinds[n] : webgl[n - OLD];
            unsigned most = 0, off = 0;
            for (int i = 0; i < W * H * 4; i++) { const unsigned v = abs(x[n][i] - y[n][i]); most = MAX(most, v), off += v > 4; }
            for (int k = 0; argc > 3 && k < 2; k++) { // raw pictures, RGBA
                snprintf(path, sizeof(path), "%s/gl-%d-%s.rgba", argv[3], n, k ? "ours" : "mac");
                FILE *f = fopen(path, "wb");
                if (f) fwrite(k ? y[n] : x[n], 1, sizeof(x[n]), f), fclose(f);
            }
            const bool good = dx[n] && dy[n] && off < 40; // edges
            bad += !good;
            printf("%s: this Mac %s, ours %s, %u values off by more than 4, at most %u%s\n", kind, dx[n] ? "yes" : "NO", dy[n] ? "yes" : "NO", off, most, good ? "" : "  WRONG");
        }
        printf("OpenGL ES: %s, %lu jobs\n", bad ? "FAILED" : "PASSED", host_jobs() - before);
        return bad != 0;
    }
}

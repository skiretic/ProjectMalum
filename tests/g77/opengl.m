// SPDX-License-Identifier: MIT
/* Apple's OpenGL on our Metal device (AppleMetalOpenGLRenderer), against Apple's own software renderer in the same process.
 *   opengl list                     every renderer that OpenGL offers here, and which one a program gets that asks for none
 *   opengl draw [FOLDER]            scenes into framebuffer objects, no window; FOLDER: raw pictures, RGBA, 256 x 256
 *   opengl window [SECONDS] [vsync] a window with 2000 cubes for so long, 10 s if not given; prints frames a second (needs the session of a user). Fails if a command buffer does, or if buffers or
 *                                   addresses of the GPU are used up little by little (more than 64 buffers, for which it needs a few hundred pictures)
 *   opengl PLUGIN.bundle answers    on a Mac: every message that the renderer knows and an object of Apple's GPU answers, ours answers too
 *   opengl PLUGIN.bundle families   the GPU families that a program which isn't Apple's OpenGL is told; must be FAMILIES (as before OpenGL came)
 *   opengl PLUGIN.bundle memory [FRAMES]  what a game does in each frame; the GPU memory that is in use must not grow (90 or more; G77_IDLE=1: no pictures). ONLY=n: one kind of work. POOL=1: an
 *                                   autorelease pool for each frame, which a program in C++ doesn't have
 *   opengl PLUGIN.bundle shown [FRAMES]   the same for pictures that a window shows, without a window
 *   opengl PLUGIN.bundle points     [[point_coord]] in a Metal program, on this Mac's GPU and on ours
 * Exit: 0 right, 1 wrong pixels or an error, 3 no renderer that uses the GPU.
 * On a Mac: opengl PLUGIN.bundle list|draw: with the plug-in on the simulated GPU in place of this Mac's. ONLY=n: one scene; MAC=1: this Mac's own GPU. */
#define GL_SILENCE_DEPRECATION 1
#import <AppKit/AppKit.h>
#import <Metal/Metal.h>
#include <OpenGL/OpenGL.h>
#include <OpenGL/CGLIOSurface.h>
#include <IOSurface/IOSurface.h>
#include <OpenGL/CGLRenderers.h>
#include <OpenGL/gl3.h>
#include <OpenGL/gl3ext.h>
#include <dlfcn.h>
#include <objc/message.h>
#include <mach-o/getsect.h>
#include <mach/mach_time.h>
#include <objc/runtime.h>
/* of gl.h, which can't be included next to gl3.h */
#define OLD(X) \
    X(void, glBegin, GLenum) X(void, glEnd, void) X(void, glVertex3f, GLfloat, GLfloat, GLfloat) X(void, glVertex2f, GLfloat, GLfloat) X(void, glColor4f, GLfloat, GLfloat, GLfloat, GLfloat) \
    X(void, glNormal3f, GLfloat, GLfloat, GLfloat) X(void, glTexCoord2f, GLfloat, GLfloat) X(void, glMatrixMode, GLenum) X(void, glLoadIdentity, void) X(void, glRotatef, GLfloat, GLfloat, GLfloat, GLfloat) \
    X(void, glFrustum, GLdouble, GLdouble, GLdouble, GLdouble, GLdouble, GLdouble) X(void, glTranslatef, GLfloat, GLfloat, GLfloat) X(void, glLightfv, GLenum, GLenum, const GLfloat *) \
    X(void, glShadeModel, GLenum) X(void, glAlphaFunc, GLenum, GLfloat) X(void, glFogi, GLenum, GLint) X(void, glFogf, GLenum, GLfloat) X(void, glFogfv, GLenum, const GLfloat *) X(void, glTexEnvi, GLenum, GLenum, GLint) \
    X(void, glVertexPointer, GLint, GLenum, GLsizei, const void *) X(void, glColorPointer, GLint, GLenum, GLsizei, const void *) X(void, glEnableClientState, GLenum) X(void, glDisableClientState, GLenum)
#define DECLARE(ret, name, ...) extern ret name(__VA_ARGS__);
OLD(DECLARE)
#ifndef DEVICE
unsigned host_service(void);
unsigned long host_jobs(void);
void host_live(uint64_t *bytes, unsigned *buffers);
void host_sizes(void);
extern id<MTLDevice> our_device;
@interface NSObject (Device)
- (id)initWithAcceleratorPort:(mach_port_t)port;
@end
static uint64_t mac_id;
static id<MTLDevice> mac; /* once ours is there, everybody who asks for the default device gets it */
static uint64_t as_this_mac(id self, SEL _cmd) { return mac_id; } /* OpenGL looks for the device of the display's accelerator */
#endif
enum { W = 256, H = 256, SOFTWARE = kCGLRendererGenericFloatID };
static GLuint shader(GLenum type, const char *text) {
    GLuint s = glCreateShader(type);
    GLint ok;
    char log[2000] = "";
    glShaderSource(s, 1, &text, NULL), glCompileShader(s), glGetShaderiv(s, GL_COMPILE_STATUS, &ok);
    if (!ok) glGetShaderInfoLog(s, sizeof(log), NULL, log), printf("shader: %s\n", log);
    return s;
}
static GLuint linked(GLuint p) {
    GLint ok;
    char log[2000] = "";
    glLinkProgram(p), glGetProgramiv(p, GL_LINK_STATUS, &ok);
    if (!ok) glGetProgramInfoLog(p, sizeof(log), NULL, log), printf("program: %s\n", log);
    glUseProgram(p);
    return p;
}
static GLuint program(const char *v, const char *f) {
    GLuint p = glCreateProgram();
    glAttachShader(p, shader(GL_VERTEX_SHADER, v));
    if (f) glAttachShader(p, shader(GL_FRAGMENT_SHADER, f));
    return linked(p);
}
static void set(const char *name, float x, float y, float z, float w) {
    GLint p;
    glGetIntegerv(GL_CURRENT_PROGRAM, &p), glUniform4f(glGetUniformLocation(p, name), x, y, z, w);
}
#define GL4 "#version 410 core\n"
static const char *plain_v = GL4 "layout(location=0) in vec4 p; layout(location=1) in vec4 c; uniform vec4 move; out vec4 k; out vec2 t; void main() { gl_Position = p + move; k = c; t = p.xy * .5 + .5; }";
static const char *plain_f = GL4 "in vec4 k; in vec2 t; out vec4 o; void main() { o = k; }";
static const char *picture_f = GL4 "in vec4 k; in vec2 t; uniform sampler2D s; uniform vec4 by; out vec4 o; void main() { o = texture(s, t * by.xy) * by.z + k * by.w; }";
static const float tri[] = {-.9, -.8, .2, 1, 1, 0, 0, 1, .9, -.7, .2, 1, 0, 1, 0, 1, 0, .9, .2, 1, 0, 0, 1, 1, /* and one across it */
                            -.7, .7, -.4, 1, 1, 0, .5, .5, .8, .8, .6, 1, 0, 1, 1, .5, .1, -.9, .1, 1, 1, 0, 1, .5};
static const float quad[] = {-1, -1, 0, 1, 1, 1, 1, 1, 1, -1, 0, 1, 1, .5, 1, 1, -1, 1, 0, 1, .2, 1, 1, 1, 1, 1, 0, 1, 1, 1, .1, 1};
static GLuint buffer(GLenum where, const void *from, size_t n) {
    GLuint b;
    glGenBuffers(1, &b), glBindBuffer(where, b), glBufferData(where, n, from, GL_STATIC_DRAW);
    return b;
}
static void vertices(const float *from, size_t n) { /* position and color, 4 floats each */
    GLuint a;
    glGenVertexArrays(1, &a), glBindVertexArray(a), buffer(GL_ARRAY_BUFFER, from, n);
    for (int i = 0; i < 2; i++) glEnableVertexAttribArray(i), glVertexAttribPointer(i, 4, GL_FLOAT, 0, 32, (void *)(16L * i));
}
static GLuint texture(GLenum format, int w, int h, const void *from) {
    GLuint t;
    glGenTextures(1, &t), glBindTexture(GL_TEXTURE_2D, t), glTexImage2D(GL_TEXTURE_2D, 0, format, w, h, 0, GL_RGBA, GL_UNSIGNED_BYTE, from);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST), glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    return t;
}
/* The kernel gives a buffer the lowest addresses where it fits, so those of a large one say how far the others reach. */
static uint64_t reach(id<MTLDevice> d) {
    id<MTLBuffer> b = [d newBufferWithLength:16 << 20 options:MTLResourceStorageModeShared];
    const uint64_t at = b.gpuAddress;
    [b release];
    return at;
}
static uint8_t noise[1 << 16];
static uint32_t dots[64];
static void perspective(float turn) {
    glMatrixMode(0x1701 /* GL_PROJECTION */), glLoadIdentity(), glFrustum(-.5, .5, -.5, .5, 1, 10);
    glMatrixMode(0x1700 /* GL_MODELVIEW */), glLoadIdentity(), glTranslatef(0, 0, -3), glRotatef(turn, .4, 1, .2);
}
static void cube(void) {
    static const int f[6][4] = {{0, 1, 3, 2}, {5, 4, 6, 7}, {4, 0, 2, 6}, {1, 5, 7, 3}, {2, 3, 7, 6}, {4, 5, 1, 0}};
    static const float n[6][3] = {{0, 0, -1}, {0, 0, 1}, {-1, 0, 0}, {1, 0, 0}, {0, 1, 0}, {0, -1, 0}};
    glBegin(7 /* GL_QUADS */);
    for (int i = 0; i < 6; i++)
        for (int k = 0; k < 4; k++) {
            const int v = f[i][k];
            glNormal3f(n[i][0], n[i][1], n[i][2]), glColor4f(v & 1, v >> 1 & 1, v >> 2, .75), glTexCoord2f(k == 1 || k == 2, k > 1);
            glVertex3f((v & 1) * 1.4 - .7, (v >> 1 & 1) * 1.4 - .7, (v >> 2) * 1.4 - .7);
        }
    glEnd();
}
/* ---- scenes. The first NEW ones are OpenGL 4.1, the others 2.1 ---- */
static const char *kinds[] = {"clear", "triangle", "texture, levels and blending", "depth and stencil", "depth range and clipping", "4x samples", "point size and coordinates", "lines", "flat colors",
                              "strips that restart", "polygons as lines", "uniform blocks", "two targets, one of floats", "instances", "transform feedback", "logic operation", "BC1, BC3, BC4 and BC5", "geometry shader",
                              "tessellation", "cube map and shadow", "many small changes", "integer texture", "copies and part of a texture",
                              "old: quads, fans and polygons", "old: lights", "old: texture environment, fog and alpha test", "old: vertex arrays in memory", "old: flat quads", "old: polygons as points and lines"};
enum { KINDS = sizeof(kinds) / sizeof(*kinds), NEW = 23 };
static void draw(int n) {
    switch (n) {
    case 0: break;
    case 1: program(plain_v, plain_f), vertices(tri, sizeof(tri)), glDrawArrays(GL_TRIANGLES, 0, 3); break;
    case 2:
        program(plain_v, picture_f), vertices(tri, sizeof(tri)), texture(GL_RGBA8, 8, 8, dots), glGenerateMipmap(GL_TEXTURE_2D);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST_MIPMAP_NEAREST), glEnable(GL_BLEND), glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
        set("by", 3, 3, .5, .5), glDrawArrays(GL_TRIANGLES, 0, 3), set("by", 90, 90, 1, 0), glDrawArrays(GL_TRIANGLES, 3, 3);
        break;
    case 3:
        program(plain_v, plain_f), vertices(tri, sizeof(tri)), glEnable(GL_DEPTH_TEST), glEnable(GL_STENCIL_TEST), glStencilOp(GL_KEEP, GL_INCR, GL_REPLACE);
        glStencilFunc(GL_ALWAYS, 0, 255), glDrawArrays(GL_TRIANGLES, 0, 3), glDrawArrays(GL_TRIANGLES, 3, 3), glDisable(GL_DEPTH_TEST);
        set("move", .2, 0, 0, 0), glStencilFunc(GL_EQUAL, 2, 255), glDrawArrays(GL_TRIANGLES, 3, 3);
        break;
    case 4: /* OpenGL's depth is -1 to 1 before the range is applied */
        program(GL4 "layout(location=0) in vec4 p; layout(location=1) in vec4 c; uniform vec4 move; out vec4 k; void main() { gl_Position = vec4(p.xy, p.x * move.x + move.y, 1); k = c; }",
                GL4 "in vec4 k; out vec4 o; void main() { o = vec4(gl_FragCoord.z, k.yz, 1); }");
        vertices(quad, sizeof(quad)), glEnable(GL_DEPTH_TEST), glDepthFunc(GL_LEQUAL), set("move", 1.5, 0, 0, 0), glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
        glDepthRange(.25, .5), glScissor(0, 0, W, H / 2), glEnable(GL_SCISSOR_TEST), set("move", -.9, 0, 0, 0), glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
        glDepthRange(0, 1), glScissor(0, 0, W, H / 4), glEnable(GL_DEPTH_CLAMP), set("move", -2, .1, 0, 0), glDrawArrays(GL_TRIANGLE_STRIP, 0, 4), glDisable(GL_DEPTH_CLAMP), glDisable(GL_SCISSOR_TEST);
        break;
    case 5: program(plain_v, plain_f), vertices(tri, sizeof(tri)), glDrawArrays(GL_TRIANGLES, 0, 6); break;
    case 6:
        program(GL4 "layout(location=0) in vec4 p; layout(location=1) in vec4 c; out vec4 k; void main() { gl_Position = p; gl_PointSize = 40.; k = c; }",
                GL4 "in vec4 k; out vec4 o; void main() { o = vec4(gl_PointCoord, k.x, 1); }");
        vertices(tri, sizeof(tri)), glEnable(GL_PROGRAM_POINT_SIZE), glDrawArrays(GL_POINTS, 0, 3), glPointParameteri(GL_POINT_SPRITE_COORD_ORIGIN, GL_LOWER_LEFT), glDrawArrays(GL_POINTS, 3, 1);
        program(plain_v, plain_f), glDisable(GL_PROGRAM_POINT_SIZE), glPointSize(12), glDrawArrays(GL_POINTS, 4, 2);
        break;
    case 7: {
        /* through the middle of pixels: where a line is a tie the two renderers choose differently, and so does an Apple GPU */
        static const float l[] = {-.7539, -.5039, 0, 1, 1, 0, 0, 1, .7539, -.5039, 0, 1, 0, 1, 0, 1, .5039, .7539, 0, 1, 0, 0, 1, 1, .5039, -.7539, 0, 1, 1, 1, 1, 1,
                                  -.5039, 0.0039, 0, 1, 1, 0, 1, 1, .2539, 0.0039, 0, 1, 1, 1, 0, 1, .2539, .5039, 0, 1, 0, 1, 1, 1, -.5039, .5039, 0, 1, 1, 1, 1, 1};
        program(plain_v, plain_f), vertices(l, sizeof(l)), glDrawArrays(GL_LINES, 0, 4), glDrawArrays(GL_LINE_LOOP, 4, 4);
        break;
    }
    case 8:
        program(GL4 "layout(location=0) in vec4 p; layout(location=1) in vec4 c; flat out vec4 k; void main() { gl_Position = p; k = c; }", GL4 "flat in vec4 k; out vec4 o; void main() { o = k; }");
        vertices(tri, sizeof(tri)), glDrawArrays(GL_TRIANGLES, 0, 3), glProvokingVertex(GL_FIRST_VERTEX_CONVENTION), glDrawArrays(GL_TRIANGLES, 3, 3);
        glProvokingVertex(GL_LAST_VERTEX_CONVENTION);
        break;
    case 9: {
        static const uint16_t i[] = {0, 1, 2, 77, 3, 4, 5}, high[] = {0, 1, 2, 65535, 3, 4, 5};
        program(plain_v, plain_f), vertices(tri, sizeof(tri)), glEnable(GL_PRIMITIVE_RESTART), glPrimitiveRestartIndex(65535);
        buffer(GL_ELEMENT_ARRAY_BUFFER, high, sizeof(high)), glDrawElements(GL_TRIANGLE_STRIP, 7, GL_UNSIGNED_SHORT, 0);
        glPrimitiveRestartIndex(77), buffer(GL_ELEMENT_ARRAY_BUFFER, i, sizeof(i)), set("move", .3, 0, 0, 0), glDrawElements(GL_LINE_STRIP, 7, GL_UNSIGNED_SHORT, 0), glDisable(GL_PRIMITIVE_RESTART);
        break;
    }
    case 10: program(plain_v, plain_f), vertices(tri, sizeof(tri)), glPolygonMode(GL_FRONT_AND_BACK, GL_LINE), glDrawArrays(GL_TRIANGLES, 0, 6), glPolygonMode(GL_FRONT_AND_BACK, GL_FILL); break;
    case 11: {
        static const float u[] = {.2, .4, .6, 1, .5, .3, .1, 1, 1, .5, 0, 1};
        const GLuint p = program(plain_v, GL4 "in vec2 t; layout(std140) uniform B { vec4 a[3]; }; uniform mat3 m; uniform float f[2]; out vec4 o; void main() { o = a[int(t.x * 3.)] * f[1] + vec4(m * vec3(t, 1), 0) * f[0]; }");
        vertices(quad, sizeof(quad)), glUniformBlockBinding(p, glGetUniformBlockIndex(p, "B"), 2), glBindBufferBase(GL_UNIFORM_BUFFER, 2, buffer(GL_UNIFORM_BUFFER, u, sizeof(u)));
        glUniformMatrix3fv(glGetUniformLocation(p, "m"), 1, 1, (float[]){0, 1, 0, 1, 0, 0, .5, .5, 0}), glUniform1fv(glGetUniformLocation(p, "f"), 2, (float[]){.5, .75}), glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
        break;
    }
    case 12: {
        GLint to;
        GLuint f, t[2];
        glGetIntegerv(GL_FRAMEBUFFER_BINDING, &to), glGenFramebuffers(1, &f), glBindFramebuffer(GL_FRAMEBUFFER, f);
        for (int i = 0; i < 2; i++) t[i] = texture(i ? GL_RGBA16F : GL_RGBA8, W, H, NULL), glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0 + i, GL_TEXTURE_2D, t[i], 0);
        glDrawBuffers(2, (GLenum[]){GL_COLOR_ATTACHMENT0, GL_COLOR_ATTACHMENT1}), glClear(GL_COLOR_BUFFER_BIT);
        program(plain_v, GL4 "in vec4 k; layout(location=0) out vec4 a; layout(location=1) out vec4 b; void main() { a = k; b = k.zxyw * 4. - 1.; }");
        vertices(tri, sizeof(tri)), glDrawArrays(GL_TRIANGLES, 0, 3), glBindFramebuffer(GL_FRAMEBUFFER, to), vertices(quad, sizeof(quad));
        const GLuint p = program(plain_v, GL4 "in vec2 t; uniform sampler2D x, y; out vec4 o; void main() { o = t.x < .5 ? texture(x, t) : texture(y, t) * .25; }");
        glUniform1i(glGetUniformLocation(p, "y"), 1), glActiveTexture(GL_TEXTURE1), glBindTexture(GL_TEXTURE_2D, t[1]), glActiveTexture(GL_TEXTURE0), glBindTexture(GL_TEXTURE_2D, t[0]);
        glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
        break;
    }
    case 13:
        program(GL4 "layout(location=0) in vec4 p; layout(location=1) in vec4 c; out vec4 k; void main() { float i = float(gl_InstanceID); gl_Position = vec4(p.xy * .2 + vec2(mod(i, 4.) - 1.5, floor(i / 4.) - 1.5) * .5, 0, 1); k = c * (i / 16.); }",
                plain_f);
        vertices(tri, sizeof(tri)), glVertexAttribDivisor(1, 5), glDrawArraysInstanced(GL_TRIANGLES, 0, 3, 16);
        break;
    case 14: {
        GLuint p = glCreateProgram();
        glAttachShader(p, shader(GL_VERTEX_SHADER, GL4 "layout(location=0) in vec4 p; layout(location=1) in vec4 c; out vec4 a, b; void main() { a = vec4(p.yx * .8, 0, 1); b = c.zyxw; }"));
        glTransformFeedbackVaryings(p, 2, (const char *[]){"a", "b"}, GL_INTERLEAVED_ATTRIBS), linked(p), vertices(tri, sizeof(tri));
        const GLuint b = buffer(GL_TRANSFORM_FEEDBACK_BUFFER, NULL, sizeof(tri));
        glBindBufferBase(GL_TRANSFORM_FEEDBACK_BUFFER, 0, b), glEnable(GL_RASTERIZER_DISCARD), glBeginTransformFeedback(GL_TRIANGLES), glDrawArrays(GL_TRIANGLES, 0, 6), glEndTransformFeedback(), glDisable(GL_RASTERIZER_DISCARD);
        program(plain_v, plain_f), glBindBuffer(GL_ARRAY_BUFFER, b);
        for (int i = 0; i < 2; i++) glVertexAttribPointer(i, 4, GL_FLOAT, 0, 32, (void *)(16L * i));
        glDrawArrays(GL_TRIANGLES, 0, 6);
        break;
    }
    case 15: program(plain_v, plain_f), vertices(tri, sizeof(tri)), glEnable(GL_COLOR_LOGIC_OP), glLogicOp(GL_XOR), glDrawArrays(GL_TRIANGLES, 0, 6), glLogicOp(GL_COPY), glDisable(GL_COLOR_LOGIC_OP); break;
    case 16: /* 0x83F1: COMPRESSED_RGBA_S3TC_DXT1_EXT, 0x83F3: DXT5 */
        program(plain_v, picture_f), vertices(quad, sizeof(quad)), texture(GL_RGBA8, 4, 4, dots), glCompressedTexImage2D(GL_TEXTURE_2D, 0, 0x83F1, 32, 32, 0, 512, noise), set("by", 1, 1, 1, 0);
        glDrawArrays(GL_TRIANGLE_STRIP, 0, 4), glCompressedTexImage2D(GL_TEXTURE_2D, 0, 0x83F3, 32, 32, 0, 1024, noise + 999), set("move", .5, 1, 0, 0), glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
        glCompressedTexImage2D(GL_TEXTURE_2D, 0, GL_COMPRESSED_RG_RGTC2, 32, 32, 0, 1024, noise + 3000), set("move", -1, 1, 0, 0), glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
        glCompressedTexImage2D(GL_TEXTURE_2D, 0, GL_COMPRESSED_RED_RGTC1, 32, 32, 0, 512, noise + 5000), set("move", 1, 1, 0, 0), glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
        break;
    case 17: {
        GLuint p = glCreateProgram();
        glAttachShader(p, shader(GL_VERTEX_SHADER, GL4 "layout(location=0) in vec4 p; layout(location=1) in vec4 c; out vec4 g; void main() { gl_Position = p; g = c; }")), glAttachShader(p, shader(GL_FRAGMENT_SHADER, plain_f));
        glAttachShader(p, shader(GL_GEOMETRY_SHADER, GL4 "layout(triangles) in; layout(triangle_strip, max_vertices=6) out; in vec4 g[]; out vec4 k; out vec2 t; void main() { for (int n = 0; n < 2; n++) { for (int i = 0; i < 3; i++) { "
                                                         "gl_Position = vec4(gl_in[i].gl_Position.xy * .5 + (n == 0 ? -.4 : .4), 0, 1); k = n == 0 ? g[i] : g[i].zxyw; t = vec2(0); EmitVertex(); } EndPrimitive(); } }"));
        linked(p), vertices(tri, sizeof(tri)), glDrawArrays(GL_TRIANGLES, 0, 3);
        break;
    }
    case 18: {
        GLuint p = glCreateProgram();
        glAttachShader(p, shader(GL_VERTEX_SHADER, GL4 "layout(location=0) in vec4 p; void main() { gl_Position = p; }")), glAttachShader(p, shader(GL_FRAGMENT_SHADER, GL4 "in vec4 k; out vec4 o; void main() { o = k; }"));
        glAttachShader(p, shader(GL_TESS_CONTROL_SHADER, GL4 "layout(vertices=3) out; void main() { gl_out[gl_InvocationID].gl_Position = gl_in[gl_InvocationID].gl_Position; "
                                                             "gl_TessLevelOuter[0] = gl_TessLevelOuter[1] = gl_TessLevelOuter[2] = gl_TessLevelInner[0] = 5.; }"));
        glAttachShader(p, shader(GL_TESS_EVALUATION_SHADER, GL4 "layout(triangles, equal_spacing, ccw) in; out vec4 k; void main() { vec3 c = gl_TessCoord; vec4 p = c.x * gl_in[0].gl_Position + c.y * gl_in[1].gl_Position + c.z * gl_in[2].gl_Position; "
                                                                "gl_Position = vec4(p.xy * (1. - .3 * dot(c * c, vec3(1))), 0, 1); k = vec4(c, 1); }"));
        linked(p), vertices(tri, sizeof(tri)), glPatchParameteri(GL_PATCH_VERTICES, 3), glDrawArrays(GL_PATCHES, 0, 3);
        /* squares, with indices and instances */
        p = glCreateProgram();
        glAttachShader(p, shader(GL_VERTEX_SHADER, GL4 "layout(location=0) in vec4 p; void main() { gl_Position = vec4(p.xy * .25 + vec2(-.7 + .5 * gl_InstanceID, -.7), 0, 1); }")), glAttachShader(p, shader(GL_FRAGMENT_SHADER, GL4 "in vec4 k; out vec4 o; void main() { o = k; }"));
        glAttachShader(p, shader(GL_TESS_CONTROL_SHADER, GL4 "layout(vertices=4) out; void main() { gl_out[gl_InvocationID].gl_Position = gl_in[gl_InvocationID].gl_Position; "
                                                             "for (int i = 0; i < 4; i++) gl_TessLevelOuter[i] = 4.; gl_TessLevelInner[0] = gl_TessLevelInner[1] = 3.; }"));
        glAttachShader(p, shader(GL_TESS_EVALUATION_SHADER, GL4 "layout(quads, equal_spacing, ccw) in; out vec4 k; void main() { vec2 c = gl_TessCoord.xy; k = vec4(c, .5, 1); "
                                                                "gl_Position = mix(mix(gl_in[0].gl_Position, gl_in[1].gl_Position, c.x), mix(gl_in[2].gl_Position, gl_in[3].gl_Position, c.x), c.y); }"));
        static const GLushort order[] = {0, 1, 2, 3};
        GLuint indices;
        linked(p), vertices(quad, sizeof(quad)), glGenBuffers(1, &indices), glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, indices), glBufferData(GL_ELEMENT_ARRAY_BUFFER, sizeof(order), order, GL_STATIC_DRAW);
        glPatchParameteri(GL_PATCH_VERTICES, 4), glDrawElementsInstanced(GL_PATCHES, 4, GL_UNSIGNED_SHORT, 0, 3);
        break;
    }
    case 19: {
        const GLuint p = program(plain_v, GL4 "in vec2 t; uniform samplerCube c; uniform sampler2DShadow d; out vec4 o; void main() { o = texture(c, vec3(t * 2. - 1., .4 - t.y)) * (.5 + .5 * texture(d, vec3(t, .5))); }");
        GLuint c, d;
        float depths[64];
        for (int i = 0; i < 64; i++) depths[i] = noise[i] / 255.f;
        glGenTextures(1, &c), glBindTexture(GL_TEXTURE_CUBE_MAP, c), glTexParameteri(GL_TEXTURE_CUBE_MAP, GL_TEXTURE_MIN_FILTER, GL_NEAREST), glTexParameteri(GL_TEXTURE_CUBE_MAP, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        for (int i = 0; i < 6; i++) glTexImage2D(GL_TEXTURE_CUBE_MAP_POSITIVE_X + i, 0, GL_RGBA8, 4, 4, 0, GL_RGBA, GL_UNSIGNED_BYTE, noise + 64 * i);
        glActiveTexture(GL_TEXTURE1), glGenTextures(1, &d), glBindTexture(GL_TEXTURE_2D, d), glTexImage2D(GL_TEXTURE_2D, 0, GL_DEPTH_COMPONENT32F, 8, 8, 0, GL_DEPTH_COMPONENT, GL_FLOAT, depths);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST), glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST), glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_COMPARE_MODE, GL_COMPARE_REF_TO_TEXTURE);
        glUniform1i(glGetUniformLocation(p, "d"), 1), glActiveTexture(GL_TEXTURE0), vertices(quad, sizeof(quad)), glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
        break;
    }
    case 20:
        program(plain_v, plain_f), vertices(tri, sizeof(tri));
        for (int i = 0; i < 64; i++) {
            float now[24];
            for (int k = 0; k < 24; k++) now[k] = k % 8 < 2 ? tri[k] * .1f + ((k % 8 ? i / 8 : i % 8) - 3.5f) * .25f : k % 8 > 3 && k % 8 < 7 ? noise[i * 24 + k] / 255.f : tri[k];
            glBufferSubData(GL_ARRAY_BUFFER, 0, sizeof(now), now), glDrawArrays(GL_TRIANGLES, 0, 3);
        }
        break;
    case 21: {
        GLuint t;
        glGenTextures(1, &t), glBindTexture(GL_TEXTURE_2D, t), glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8UI, 16, 16, 0, GL_RGBA_INTEGER, GL_UNSIGNED_BYTE, noise);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST), glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        program(plain_v, GL4 "in vec2 t; uniform usampler2D s; out vec4 o; void main() { uvec4 v = texelFetch(s, ivec2(t * 16.), 0); o = vec4(v ^ (v >> 3u)) / 255.; }"), vertices(quad, sizeof(quad)), glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
        break;
    }
    case 22:
        program(plain_v, picture_f), vertices(quad, sizeof(quad)), texture(GL_RGBA8, 64, 64, noise), set("by", 1, 1, 1, 0), glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
        glPixelStorei(GL_UNPACK_ROW_LENGTH, 50), glTexSubImage2D(GL_TEXTURE_2D, 0, 5, 9, 30, 20, GL_RGBA, GL_UNSIGNED_BYTE, noise + 777), glPixelStorei(GL_UNPACK_ROW_LENGTH, 0), glCopyTexSubImage2D(GL_TEXTURE_2D, 0, 40, 40, 10, 10, 20, 20);
        glEnable(GL_SCISSOR_TEST), glScissor(20, 30, 200, 180), glDrawArrays(GL_TRIANGLE_STRIP, 0, 4), glDisable(GL_SCISSOR_TEST);
        break;
    case 23:
        for (int k = 0; k < 3; k++) {
            glBegin((GLenum[]){7 /* GL_QUADS */, GL_TRIANGLE_FAN, 9 /* GL_POLYGON */}[k]);
            for (int i = 0; i < (k ? 6 : 4); i++) { const float x = cosf(i * (k ? 1.f : 1.57f)), y = sinf(i * (k ? 1.f : 1.57f)); glColor4f(x * .4f + .5f, y * .4f + .5f, k / 2., 1), glVertex2f(x * .35f + (k - 1) * .6f, y * .35f); } /* a color for each place, so it doesn't matter how it is cut */
            glEnd();
        }
        break;
    case 24:
        perspective(40), glEnable(GL_DEPTH_TEST), glEnable(0x0B50 /* GL_LIGHTING */), glEnable(0x4000 /* GL_LIGHT0 */), glLightfv(0x4000, 0x1203 /* GL_POSITION */, (float[]){1, 2, 3, 0});
        glLightfv(0x4000, 0x1201 /* GL_DIFFUSE */, (float[]){1, .8, .5, 1}), glEnable(0x0B57 /* GL_COLOR_MATERIAL */), cube(), glDisable(0x0B50), glDisable(0x0B57);
        break;
    case 25:
        perspective(-30), glEnable(GL_DEPTH_TEST), texture(GL_RGBA8, 8, 8, dots), glEnable(GL_TEXTURE_2D), glTexEnvi(0x2300 /* GL_TEXTURE_ENV */, 0x2200 /* MODE */, 0x2100 /* GL_MODULATE */), glEnable(0x0BC0 /* GL_ALPHA_TEST */);
        glAlphaFunc(GL_GREATER, .5), glEnable(0x0B60 /* GL_FOG */), glFogi(0x0B65 /* MODE */, GL_LINEAR), glFogf(0x0B63 /* START */, 2), glFogf(0x0B64 /* END */, 4.5), glFogfv(0x0B66 /* COLOR */, (float[]){.5, .5, .6, 1}), cube();
        glDisable(0x0B60), glDisable(0x0BC0), glDisable(GL_TEXTURE_2D);
        break;
    case 26:
        glMatrixMode(0x1701), glLoadIdentity(), glMatrixMode(0x1700), glLoadIdentity(), glEnableClientState(0x8074), glEnableClientState(0x8076), glVertexPointer(4, GL_FLOAT, 32, tri), glColorPointer(4, GL_FLOAT, 32, tri + 4);
        glDrawElements(GL_TRIANGLES, 6, GL_UNSIGNED_BYTE, "\0\1\2\3\4\5"), glDisableClientState(0x8074), glDisableClientState(0x8076);
        break;
    case 27: perspective(25), glEnable(GL_DEPTH_TEST), glShadeModel(0x1D00 /* GL_FLAT */), cube(), glShadeModel(0x1D01); break;
    case 28: perspective(25), glPolygonMode(GL_FRONT_AND_BACK, GL_LINE), cube(), perspective(60), glPointSize(5), glPolygonMode(GL_FRONT_AND_BACK, GL_POINT), cube(), glPolygonMode(GL_FRONT_AND_BACK, GL_FILL); break;
    }
}
static bool scene(int n, uint8_t *to) {
    GLuint f[2], c[2], zs;
    while (glGetError()) {}
    const int samples = n == 5 ? 4 : 0;
    glGenFramebuffers(2, f), glGenRenderbuffers(2, c), glGenRenderbuffers(1, &zs), glBindFramebuffer(GL_FRAMEBUFFER, f[0]);
    glBindRenderbuffer(GL_RENDERBUFFER, c[0]), glRenderbufferStorageMultisample(GL_RENDERBUFFER, samples, GL_RGBA8, W, H), glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_RENDERBUFFER, c[0]);
    glBindRenderbuffer(GL_RENDERBUFFER, zs), glRenderbufferStorageMultisample(GL_RENDERBUFFER, samples, GL_DEPTH24_STENCIL8, W, H), glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_DEPTH_STENCIL_ATTACHMENT, GL_RENDERBUFFER, zs);
    if (glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE) return printf("%s: no framebuffer\n", kinds[n]), false;
    glViewport(0, 0, W, H), glClearColor(.1, .2, .3, 1), glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT | GL_STENCIL_BUFFER_BIT);
    draw(n);
    if (n < NEW) glUseProgram(0);
    glDisable(GL_BLEND), glDisable(GL_DEPTH_TEST), glDisable(GL_STENCIL_TEST);
    if (samples) {
        glBindFramebuffer(GL_DRAW_FRAMEBUFFER, f[1]), glBindRenderbuffer(GL_RENDERBUFFER, c[1]), glRenderbufferStorage(GL_RENDERBUFFER, GL_RGBA8, W, H);
        glFramebufferRenderbuffer(GL_DRAW_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_RENDERBUFFER, c[1]), glBlitFramebuffer(0, 0, W, H, 0, 0, W, H, GL_COLOR_BUFFER_BIT, GL_NEAREST), glBindFramebuffer(GL_FRAMEBUFFER, f[1]);
    }
    glReadPixels(0, 0, W, H, GL_RGBA, GL_UNSIGNED_BYTE, to);
    const GLenum e = glGetError();
    if (e) printf("%s: error %x\n", kinds[n], e);
    return !e;
}
/* renderer 0: one that uses the GPU */
static CGLContextObj context(int renderer, int profile) {
    const CGLPixelFormatAttribute a[] = {kCGLPFAOpenGLProfile, profile, kCGLPFAColorSize, 24, kCGLPFADepthSize, 24, renderer ? kCGLPFARendererID : kCGLPFAAccelerated, renderer, 0};
    CGLPixelFormatObj f = NULL;
    CGLContextObj c = NULL;
    GLint n = 0;
    if (CGLChoosePixelFormat(a, &f, &n) || !f) return NULL;
    CGLCreateContext(f, NULL, &c), CGLDestroyPixelFormat(f);
    if (c) CGLSetCurrentContext(c);
    return c;
}
static void say(const char *who) { printf("%s: %s, %s, %s\n", who, glGetString(GL_RENDERER), glGetString(GL_VENDOR), glGetString(GL_VERSION)); }
static int list(void) {
    CGLRendererInfoObj info = NULL;
    GLint count = 0, gpu = 0;
    if (CGLQueryRendererInfo(~0u, &info, &count)) return printf("CGLQueryRendererInfo failed\n"), 1;
    for (GLint i = 0; i < count; i++) {
        GLint id = 0, accelerated = 0, version = 0, mb = 0;
        CGLDescribeRenderer(info, i, kCGLRPRendererID, &id), CGLDescribeRenderer(info, i, kCGLRPAccelerated, &accelerated);
        CGLDescribeRenderer(info, i, kCGLRPMajorGLVersion, &version), CGLDescribeRenderer(info, i, kCGLRPVideoMemoryMegabytes, &mb);
        printf("renderer %x: %s, OpenGL %d, %d MB\n", id, accelerated ? "uses the GPU" : "draws with the CPU", version, mb), gpu += accelerated;
    }
    CGLDestroyRendererInfo(info);
    const CGLPixelFormatAttribute any[] = {kCGLPFAColorSize, 24, 0};
    CGLPixelFormatObj f = NULL;
    CGLContextObj c = NULL;
    GLint n = 0;
    CGLChoosePixelFormat(any, &f, &n);
    if (f) CGLCreateContext(f, NULL, &c), CGLDestroyPixelFormat(f);
    if (c) CGLSetCurrentContext(c), say("a program that asks for nothing gets"), CGLSetCurrentContext(NULL), CGLDestroyContext(c);
    return gpu ? 0 : (printf("no renderer that uses the GPU\n"), 3);
}
static int compare(const char *folder) {
    static uint8_t x[KINDS][W * H * 4], y[KINDS][W * H * 4];
    bool ok[2][KINDS] = {0};
    int bad = 0;
    for (int k = 0; k < 2; k++) /* the software first */
        for (int old = 0; old < 2; old++) {
            CGLContextObj c = context(k ? 0 : SOFTWARE, old ? kCGLOGLPVersion_Legacy : kCGLOGLPVersion_GL4_Core);
            if (!c) return printf("no context: %s, %s\n", k ? "GPU" : "software", old ? "2.1" : "4.1"), k ? 3 : 1;
            say(k ? "ours" : "Apple's software");
            for (int n = old ? NEW : 0; n < (old ? KINDS : NEW); n++)
                if (!getenv("ONLY") || atoi(getenv("ONLY")) == n) ok[k][n] = scene(n, k ? y[n] : x[n]);
            CGLSetCurrentContext(NULL), CGLDestroyContext(c);
        }
    for (int n = 0; n < KINDS; n++) {
        if (getenv("ONLY") && atoi(getenv("ONLY")) != n) continue;
        unsigned most = 0, off = 0;
        for (int i = 0; i < W * H; i++) {
            unsigned worst = 0;
            for (int j = 0; j < 4; j++) worst = MAX(worst, (unsigned)abs(x[n][4 * i + j] - y[n][4 * i + j]));
            most = MAX(most, worst), off += worst > 4;
        }
        for (int k = 0; folder && k < 2; k++) {
            FILE *f = fopen([NSString stringWithFormat:@"%s/gl-%02d-%s.rgba", folder, n, k ? "ours" : "apple"].UTF8String, "wb");
            if (f) fwrite(k ? y[n] : x[n], 1, sizeof(x[n]), f), fclose(f);
        }
        const bool good = ok[0][n] && ok[1][n] && off < 500; /* edges: the two don't have the same rules for a tie */
        bad += !good, printf("%2d %s: %u pixels of %u differ by more than 4, at most %u%s%s\n", n, kinds[n], off, W * H, most, ok[1][n] ? "" : ", error", good ? "" : "  WRONG");
    }
    return bad != 0;
}
#ifndef DEVICE
static NSArray *objects(id<MTLDevice> d) {
    MTLTextureDescriptor *t = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:64 height:64 mipmapped:NO];
    t.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, t.storageMode = MTLStorageModePrivate;
    id<MTLTexture> x = [d newTextureWithDescriptor:t];
    id<MTLCommandQueue> q = [d newCommandQueue];
    MTLRenderPassDescriptor *p = [MTLRenderPassDescriptor renderPassDescriptor];
    p.colorAttachments[0].texture = x, p.colorAttachments[0].loadAction = MTLLoadActionClear;
    id<MTLCommandBuffer> a = [q commandBuffer], b = [q commandBuffer], c = [q commandBuffer];
    id<MTLRenderCommandEncoder> r = [a renderCommandEncoderWithDescriptor:p];
    id<MTLBlitCommandEncoder> l = [b blitCommandEncoder];
    id<MTLComputeCommandEncoder> k = [c computeCommandEncoder];
    id<MTLLibrary> lib = [d newLibraryWithSource:@"kernel void f(device int *a [[buffer(0)]]) { *a = 1; } vertex float4 v() { return 0; }" options:nil error:NULL];
    MTLRenderPipelineDescriptor *rp = [MTLRenderPipelineDescriptor new];
    rp.vertexFunction = [lib newFunctionWithName:@"v"], rp.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
    NSArray *all = @[ d, x, q, a, r, l, k, [d newBufferWithLength:64 options:0], [d newSamplerStateWithDescriptor:[MTLSamplerDescriptor new]], [d newDepthStencilStateWithDescriptor:[MTLDepthStencilDescriptor new]], [d newFence], [d newEvent],
                      [d newSharedEvent], [d newComputePipelineStateWithFunction:[lib newFunctionWithName:@"f"] error:NULL], [d newRenderPipelineStateWithDescriptor:rp error:NULL] ];
    [r endEncoding], [l endEncoding], [k endEncoding];
    return all;
}
/* what the renderer has in it but doesn't send to our objects */
static bool needless(const char *name) {
    static const char *const all[] = {
        /* it asks if there is an answer first */
        "getSurfaceMode:width:height:forId:", "gpuCoreCount", "canGenerateMipmapLevels", "generateMipmapLevel:slice:",
        /* only for a GPU whose entry in its table says so, and Apple7's doesn't. Scene 18 has the tessellation, 5 the samples. */
        "setViewportTransformEnabled:", "drawPatches:patchStart:patchCount:patchIndexBuffer:patchIndexBufferOffset:instanceCount:baseInstance:",
        "setTessellationFactorBuffer:offset:instanceStride:", "setColorResolveTexture:slice:depthPlane:level:yInvert:atIndex:",
        "setDepthResolveTexture:slice:depthPlane:level:yInvert:", "setStencilResolveTexture:slice:depthPlane:level:yInvert:",
        /* meant for another object: a texture, a compute pipeline */
        "pixelFormat", "staticThreadgroupMemoryLength",
    };
    if (!strncmp(name, ".cxx_", 5)) return true;
    for (unsigned i = 0; i < sizeof(all) / sizeof(*all); i++)
        if (!strcmp(all[i], name)) return true;
    return false;
}
static int answers(void) {
    void *renderer = dlopen("/System/Library/Extensions/AppleMetalOpenGLRenderer.bundle/Contents/MacOS/AppleMetalOpenGLRenderer", RTLD_NOW);
    Dl_info at;
    unsigned long bytes = 0;
    if (!renderer || !dladdr(dlsym(renderer, "gldGetVersion"), &at)) return printf("no renderer\n"), 1;
    const SEL *known = (const SEL *)getsectiondata(at.dli_fbase, "__DATA", "__objc_selrefs", &bytes);
    if (!known) known = (const SEL *)getsectiondata(at.dli_fbase, "__DATA_CONST", "__objc_selrefs", &bytes);
    if (!known) return printf("no list of messages\n"), 1;
    NSArray *theirs = objects(mac), *mine = objects(our_device);
    int missing = 0;
    if (object_getClass(mac) == object_getClass(our_device)) return printf("the same device twice\n"), 1;
    for (unsigned k = 0; k < theirs.count; k++)
        for (unsigned i = 0; i < bytes / sizeof(SEL); i++)
            if ([theirs[k] respondsToSelector:known[i]] && ![mine[k] respondsToSelector:known[i]] && !needless(sel_getName(known[i]))) missing++, printf("%s (%s): %s\n", object_getClassName(mine[k]), object_getClassName(theirs[k]), sel_getName(known[i]));
    printf("%lu messages, %d without an answer\n", bytes / sizeof(SEL), missing);
    return missing != 0;
}
#endif
#ifndef DEVICE
/* The plug-in says Apple7 to the OpenGL renderer alone. It would change what Metal programs and WindowServer do. */
static int families(void) {
    char told[400] = "";
    for (int f = 1001; f < 5100; f++)
        if ([our_device supportsFamily:(MTLGPUFamily)f]) snprintf(told + strlen(told), sizeof(told) - strlen(told), "%s%d", *told ? " " : "", f);
    const char *want = getenv("FAMILIES");
    printf("families: %s\n", told);
    return want ? strcmp(want, told) != 0 : [our_device supportsFamily:MTLGPUFamilyApple5] || [our_device supportsFamily:MTLGPUFamilyApple7];
}
/* [[point_coord]] of a Metal program begins at the upper left corner; with pointCoordYFlipEnabled at the lower left one */
static int points(void) {
    static const char *source = "#include <metal_stdlib>\nusing namespace metal; struct V { float4 p [[position]]; float s [[point_size]]; };"
                                "vertex V v() { return {float4(0, 0, 0, 1), 16}; } fragment float4 f(float2 c [[point_coord]]) { return float4(c, 0, 1); }";
    int bad = 0;
    for (int which = 0; which < 2; which++) {
        id<MTLDevice> d = which ? our_device : mac;
        NSError *e = nil;
        id<MTLLibrary> l = [d newLibraryWithSource:@(source) options:nil error:&e];
        MTLRenderPipelineDescriptor *p = [MTLRenderPipelineDescriptor new];
        p.vertexFunction = [l newFunctionWithName:@"v"], p.fragmentFunction = [l newFunctionWithName:@"f"], p.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        p.inputPrimitiveTopology = MTLPrimitiveTopologyClassPoint;
        id<MTLRenderPipelineState> s = [d newRenderPipelineStateWithDescriptor:p error:&e];
        if (!s) return printf("points: %s\n", e.description.UTF8String), 1;
        MTLTextureDescriptor *t = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:16 height:16 mipmapped:NO];
        t.usage = MTLTextureUsageRenderTarget;
        id<MTLTexture> x = [d newTextureWithDescriptor:t];
        id<MTLCommandQueue> q = [d newCommandQueue];
        for (int flip = 0; flip < 2; flip++) {
            MTLRenderPassDescriptor *r = [MTLRenderPassDescriptor renderPassDescriptor];
            r.colorAttachments[0].texture = x, r.colorAttachments[0].loadAction = MTLLoadActionClear, r.colorAttachments[0].storeAction = MTLStoreActionStore;
            ((void (*)(id, SEL, BOOL))objc_msgSend)(r, sel_registerName("setPointCoordYFlipEnabled:"), flip);
            id<MTLCommandBuffer> b = [q commandBuffer];
            id<MTLRenderCommandEncoder> c = [b renderCommandEncoderWithDescriptor:r];
            [c setRenderPipelineState:s], [c drawPrimitives:MTLPrimitiveTypePoint vertexStart:0 vertexCount:1], [c endEncoding], [b commit], [b waitUntilCompleted];
            uint8_t top[4] = {0};
            [x getBytes:top bytesPerRow:64 fromRegion:MTLRegionMake2D(2, 1, 1, 1) mipmapLevel:0];
            const bool right = top[0] > 30 && top[0] < 50 && (flip ? top[1] > 220 : top[1] < 35);
            printf("points: %s, flip %d: %d %d%s\n", which ? "ours" : "this Mac's", flip, top[0], top[1], right ? "" : "  WRONG");
            bad += !right;
        }
    }
    return bad;
}
/* What the GPU's memory holds: with MAC=1 as this Mac's driver counts it. */
static void live(uint64_t *bytes, unsigned *buffers) {
    if (our_device) return host_live(bytes, buffers);
    static id<MTLDevice> own;
    if (!own) own = MTLCreateSystemDefaultDevice();
    *bytes = own.currentAllocatedSize, *buffers = 0;
}
/* A game's frame, each part by itself or all together. The buffers and textures stay the same: only what is in them changes. */
static const char *works[] = {"glBufferData", "glBufferSubData", "glMapBufferRange", "uniform block", "texture buffer", "glTexSubImage2D", "framebuffers", "many draws", "new textures", "mipmaps", "buffers that change size", "new buffers", "new framebuffers", "glTexImage2D", "a window's surfaces", "a window"};
enum { WORKS = sizeof(works) / sizeof(*works), VERTICES = 3000, SIDE = 128 };
static void work(int n, int frame, const GLuint *b, const GLuint *t, const GLuint *f, const GLuint *p, const float *v) {
    static uint8_t texels[SIDE * SIDE * 4];
    glBindFramebuffer(GL_FRAMEBUFFER, f[0]), glViewport(0, 0, W, H), glUseProgram(p[0]), glActiveTexture(GL_TEXTURE0), glBindBuffer(GL_ARRAY_BUFFER, b[0]);
    for (int i = 0; i < SIDE; i++) texels[4 * i + frame % 4] = frame;
    switch (n) {
    case 0: for (int i = 0; i < 6; i++) glBufferData(GL_ARRAY_BUFFER, VERTICES * 32, v, GL_STREAM_DRAW), glDrawArrays(GL_TRIANGLES, 0, 30); break;
    case 1: for (int i = 0; i < 6; i++) glBufferSubData(GL_ARRAY_BUFFER, 0, VERTICES * 32, v), glDrawArrays(GL_TRIANGLES, 0, 30); break;
    case 2:
        for (int i = 0; i < 6; i++) {
            void *to = glMapBufferRange(GL_ARRAY_BUFFER, 0, VERTICES * 32, GL_MAP_WRITE_BIT | GL_MAP_UNSYNCHRONIZED_BIT | GL_MAP_INVALIDATE_BUFFER_BIT);
            if (to) memcpy(to, v, VERTICES * 32);
            glUnmapBuffer(GL_ARRAY_BUFFER), glDrawArrays(GL_TRIANGLES, 0, 30);
        }
        break;
    case 3: glUseProgram(p[1]), glBindBuffer(GL_UNIFORM_BUFFER, b[1]), glBindBufferBase(GL_UNIFORM_BUFFER, 0, b[1]); for (int i = 0; i < 6; i++) glBufferSubData(GL_UNIFORM_BUFFER, 0, 16384, texels), glDrawArrays(GL_TRIANGLES, 0, 3); break;
    case 4: glUseProgram(p[2]), glBindBuffer(GL_TEXTURE_BUFFER, b[2]), glBindTexture(GL_TEXTURE_BUFFER, t[2]); for (int i = 0; i < 3; i++) glBufferSubData(GL_TEXTURE_BUFFER, 0, 65536, texels), glDrawArrays(GL_TRIANGLES, 0, 3); break;
    case 5: glUseProgram(p[3]), glBindTexture(GL_TEXTURE_2D, t[0]); for (int i = 0; i < 4; i++) glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, SIDE, SIDE, GL_RGBA, GL_UNSIGNED_BYTE, texels), glDrawArrays(GL_TRIANGLES, 0, 3); break;
    case 6:
        for (int i = 0; i < 6; i++) glBindFramebuffer(GL_FRAMEBUFFER, f[i & 1]), glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT), glDrawArrays(GL_TRIANGLES, 0, 3);
        glUseProgram(p[3]), glBindFramebuffer(GL_FRAMEBUFFER, f[0]), glBindTexture(GL_TEXTURE_2D, t[1]), glDrawArrays(GL_TRIANGLES, 0, 3);
        break;
    case 7: for (int i = 0; i < 300; i++) set("move", i * .001, 0, 0, 0), glDrawArrays(GL_TRIANGLES, i % 100 * 3, 3); break;
    case 8: {
        GLuint x;
        glUseProgram(p[3]), glGenTextures(1, &x), glBindTexture(GL_TEXTURE_2D, x), glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, SIDE, SIDE, 0, GL_RGBA, GL_UNSIGNED_BYTE, texels);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST), glDrawArrays(GL_TRIANGLES, 0, 3), glDeleteTextures(1, &x);
        break;
    }
    case 10: for (int i = 0; i < 3; i++) glBufferData(GL_ARRAY_BUFFER, 960 + (frame * 7 + i) % 97 * 1920, v, GL_STREAM_DRAW), glDrawArrays(GL_TRIANGLES, 0, 30); glBufferData(GL_ARRAY_BUFFER, VERTICES * 32, v, GL_STREAM_DRAW); break;
    case 11: {
        GLuint x[2];
        glGenVertexArrays(1, x), glBindVertexArray(x[0]), glGenBuffers(1, x + 1), glBindBuffer(GL_ARRAY_BUFFER, x[1]), glBufferData(GL_ARRAY_BUFFER, VERTICES * 32, v, GL_STREAM_DRAW);
        for (int i = 0; i < 2; i++) glEnableVertexAttribArray(i), glVertexAttribPointer(i, 4, GL_FLOAT, 0, 32, (void *)(16L * i));
        glDrawArrays(GL_TRIANGLES, 0, 30), glDeleteBuffers(1, x + 1), glDeleteVertexArrays(1, x), glBindVertexArray(b[3]);
        break;
    }
    case 12: {
        GLuint x[3];
        glGenFramebuffers(1, x), glGenTextures(2, x + 1), glBindFramebuffer(GL_FRAMEBUFFER, x[0]);
        for (int i = 1; i < 3; i++) {
            glBindTexture(GL_TEXTURE_2D, x[i]), glTexImage2D(GL_TEXTURE_2D, 0, i == 1 ? GL_RGBA8 : GL_DEPTH_COMPONENT24, SIDE, SIDE, 0, i == 1 ? GL_RGBA : GL_DEPTH_COMPONENT, i == 1 ? GL_UNSIGNED_BYTE : GL_UNSIGNED_INT, NULL);
            glFramebufferTexture2D(GL_FRAMEBUFFER, i == 1 ? GL_COLOR_ATTACHMENT0 : GL_DEPTH_ATTACHMENT, GL_TEXTURE_2D, x[i], 0);
        }
        glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT), glDrawArrays(GL_TRIANGLES, 0, 3), glBindFramebuffer(GL_FRAMEBUFFER, f[0]), glDeleteFramebuffers(1, x), glDeleteTextures(2, x + 1);
        break;
    }
    case 13: glUseProgram(p[3]), glBindTexture(GL_TEXTURE_2D, t[3]), glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, SIDE, SIDE, 0, GL_RGBA, GL_UNSIGNED_BYTE, texels), glDrawArrays(GL_TRIANGLES, 0, 3); break;
    case 14: { /* two surfaces in turn, each time through a new texture, as OpenGL gets its window's picture */
        static IOSurfaceRef both[2];
        GLuint x[2];
        if (!both[frame & 1]) both[frame & 1] = IOSurfaceCreate((CFDictionaryRef)@{@"IOSurfaceWidth": @(W), @"IOSurfaceHeight": @(H), @"IOSurfaceBytesPerElement": @4, @"IOSurfacePixelFormat": @(0x42475241)});
        glGenTextures(1, x), glBindTexture(GL_TEXTURE_RECTANGLE, x[0]), CGLTexImageIOSurface2D(CGLGetCurrentContext(), GL_TEXTURE_RECTANGLE, GL_RGBA, W, H, GL_BGRA, GL_UNSIGNED_INT_8_8_8_8_REV, both[frame & 1], 0);
        glGenFramebuffers(1, x + 1), glBindFramebuffer(GL_FRAMEBUFFER, x[1]), glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_RECTANGLE, x[0], 0);
        glClear(GL_COLOR_BUFFER_BIT), glDrawArrays(GL_TRIANGLES, 0, 3), glBindFramebuffer(GL_FRAMEBUFFER, f[0]), glDeleteFramebuffers(1, x + 1), glDeleteTextures(1, x);
        break;
    }
    case 15: { /* the pictures of "window": 2,000 cubes, each with a uniform of its own */
        static IOSurfaceRef both[2];
        static GLuint x[2], g[2], d;
        for (int i = 0; i < 2 && !d; i++) {
            both[i] = IOSurfaceCreate((CFDictionaryRef)@{@"IOSurfaceWidth": @(W), @"IOSurfaceHeight": @(H), @"IOSurfaceBytesPerElement": @4, @"IOSurfacePixelFormat": @(0x42475241)});
            glGenTextures(1, x + i), glBindTexture(GL_TEXTURE_RECTANGLE, x[i]), CGLTexImageIOSurface2D(CGLGetCurrentContext(), GL_TEXTURE_RECTANGLE, GL_RGBA, W, H, GL_BGRA, GL_UNSIGNED_INT_8_8_8_8_REV, both[i], 0);
            glGenFramebuffers(1, g + i), glBindFramebuffer(GL_FRAMEBUFFER, g[i]), glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_RECTANGLE, x[i], 0);
            if (i) glGenRenderbuffers(1, &d);
        }
        glUseProgram(p[3]), glBindFramebuffer(GL_FRAMEBUFFER, g[frame & 1]), glClear(GL_COLOR_BUFFER_BIT);
        const GLint by = glGetUniformLocation(p[3], "by");
        for (int i = 0; i < 2000; i++) glUniform4f(by, 1, 1, i / 2000.f, 0), glDrawArrays(GL_TRIANGLES, 0, 36);
        glUniform4f(by, 1, 1, 1, 0), glEnable(GL_SCISSOR_TEST), glScissor(4, 4, 8, 8), glClear(GL_COLOR_BUFFER_BIT), glDisable(GL_SCISSOR_TEST), glBindFramebuffer(GL_FRAMEBUFFER, f[0]);
        break;
    }
    case 9: glUseProgram(p[3]), glBindTexture(GL_TEXTURE_2D, t[0]), glGenerateMipmap(GL_TEXTURE_2D), glDrawArrays(GL_TRIANGLES, 0, 3); break;
    }
}
static int memory(int frames) {
    static float v[VERTICES * 8];
    for (int i = 0; i < VERTICES; i++) memcpy(v + 8 * i, tri + i % 6 * 8, 32);
    int bad = 0;
    CGLContextObj c = context(0, kCGLOGLPVersion_GL4_Core);
    if (!c) return printf("no context\n"), 3;
    say("ours");
    GLuint b[4], t[4], f[2], z[2], p[4];
    vertices(v, sizeof(v)), glGetIntegerv(GL_VERTEX_ARRAY_BINDING, (GLint *)&b[3]), glGetIntegerv(GL_ARRAY_BUFFER_BINDING, (GLint *)&b[0]);
    b[1] = buffer(GL_UNIFORM_BUFFER, NULL, 16384), b[2] = buffer(GL_TEXTURE_BUFFER, NULL, 65536);
    p[0] = program(plain_v, plain_f);
    p[1] = program(plain_v, GL4 "in vec4 k; layout(std140) uniform U { vec4 u[1024]; }; out vec4 o; void main() { o = k + u[int(k.x * 9.)]; }"), glUniformBlockBinding(p[1], glGetUniformBlockIndex(p[1], "U"), 0);
    p[2] = program(plain_v, GL4 "in vec4 k; uniform samplerBuffer s; out vec4 o; void main() { o = k + texelFetch(s, int(k.x * 9.)); }");
    p[3] = program(plain_v, picture_f), set("by", 1, 1, 1, 0);
    t[0] = texture(GL_RGBA8, SIDE, SIDE, NULL), glGenerateMipmap(GL_TEXTURE_2D), glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST_MIPMAP_NEAREST), t[1] = texture(GL_RGBA8, W, H, NULL), t[3] = texture(GL_RGBA8, SIDE, SIDE, NULL);
    glGenTextures(1, &t[2]), glBindTexture(GL_TEXTURE_BUFFER, t[2]), glTexBuffer(GL_TEXTURE_BUFFER, GL_RGBA32F, b[2]);
    const GLuint colors[2] = {texture(GL_RGBA8, W, H, NULL), t[1]};
    glGenFramebuffers(2, f), glGenRenderbuffers(2, z), glEnable(GL_DEPTH_TEST);
    for (int i = 0; i < 2; i++) {
        glBindFramebuffer(GL_FRAMEBUFFER, f[i]), glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, colors[i], 0);
        glBindRenderbuffer(GL_RENDERBUFFER, z[i]), glRenderbufferStorage(GL_RENDERBUFFER, GL_DEPTH24_STENCIL8, W, H), glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_DEPTH_STENCIL_ATTACHMENT, GL_RENDERBUFFER, z[i]);
        if (glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE) return printf("no framebuffer\n"), 1;
    }
    for (int n = 0; n <= WORKS; n++) { /* the last one: all of them */
        if (getenv("ONLY") && atoi(getenv("ONLY")) != n) continue;
        uint64_t bytes = 0, early = 0;
        unsigned buffers = 0, before = 0;
        printf("%2d %-16s", n, n < WORKS ? works[n] : "everything");
        for (int i = 1; i <= frames; i++) {
            NSAutoreleasePool *pool = getenv("POOL") ? [NSAutoreleasePool new] : nil;
            for (int k = 0; k < WORKS; k++)
                if (k == n || n == WORKS) work(k, i, b, t, f, p, v);
            glFlush(), [pool drain];
            if (i == frames / 3) glFinish(), live(&early, &before);
            if (i % MAX(frames / 6, 1) == 0) live(&bytes, &buffers), printf(" %llu KiB in %u at %llu,", bytes >> 10, buffers, our_device ? reach(our_device) >> 20 : 0);
        }
        glFinish(), live(&bytes, &buffers);
        const GLenum e = glGetError();
        const long long more = (long long)bytes - (long long)early; /* over two thirds of the frames */
        /* one buffer kept in each frame is at least 60 more. Bytes say less: a job that overlaps another has 13 MiB of lists of its own */
        const bool good = !e && more < 40 << 20 && (int)(buffers - before) < 32;
        printf(" at the end %lld KiB and %d buffers more%s\n", more >> 10, (int)(buffers - before), e ? ", an OpenGL error  WRONG" : good ? "" : "  WRONG"), bad += !good;
        if (!good && our_device) host_sizes();
    }
    return bad != 0;
}
#endif
/* Buffers that are there: a driver gives out only so many, and a small one is hardly seen in the addresses. */
static _Atomic int there;
static IMP made, gone;
static id buffer_made(id self, SEL c, NSUInteger n, NSUInteger options) {
    id b = ((id (*)(id, SEL, NSUInteger, NSUInteger))made)(self, c, n, options);
    there += b != nil;
    return b;
}
static void buffer_gone(id self, SEL c) { there--, ((void (*)(id, SEL))gone)(self, c); }
static id<MTLDevice> our_gpu(void) {
#ifndef DEVICE
    if (our_device) return our_device;
#endif
    return MTLCreateSystemDefaultDevice();
}
/* Command buffers that failed. Apple's OpenGL writes a line about each to the log, and the program never hears of it. */
static _Atomic unsigned sent, failures;
static IMP commit;
static void counted(id self, SEL c) {
    [self addCompletedHandler:^(id<MTLCommandBuffer> b) {
        if (b.status == MTLCommandBufferStatusError && !failures++) printf("window: the first error, command buffer %u: %s\n", sent, b.error.localizedDescription.UTF8String);
    }];
    sent++, ((void (*)(id, SEL))commit)(self, c);
}
static void count_failures(id<MTLDevice> d) {
    id<MTLCommandQueue> q = [d newCommandQueue];
    Method m = class_getInstanceMethod(object_getClass([q commandBuffer]), @selector(commit));
    commit = method_getImplementation(m), method_setImplementation(m, (IMP)counted);
    id<MTLBuffer> b = [d newBufferWithLength:16 options:0];
    m = class_getInstanceMethod(object_getClass(b), sel_registerName("dealloc"));
    [b release];
    gone = method_getImplementation(m), method_setImplementation(m, (IMP)buffer_gone);
    m = class_getInstanceMethod(object_getClass(d), @selector(newBufferWithLength:options:));
    made = method_getImplementation(m), method_setImplementation(m, (IMP)buffer_made);
    [q release];
}
#ifndef DEVICE
/* What a window's OpenGL draws into and shows, without a window: AppKit's surface of a view. Counts what the kernel has given out. */
@interface NSObject (Surface)
- (void)setSize:(CGSize)size;
- (BOOL)attachCGLContext:(CGLContextObj)c;
- (void)flushRect:(CGRect)r;
@end
extern int host_no_windows;
static int shown(int frames) {
    [NSApplication sharedApplication];
    NSOpenGLPixelFormatAttribute a[] = {NSOpenGLPFADoubleBuffer, NSOpenGLPFAOpenGLProfile, NSOpenGLProfileVersion4_1Core, NSOpenGLPFAColorSize, 24, NSOpenGLPFADepthSize, 24, 0};
    NSOpenGLPixelFormat *p = [[NSOpenGLPixelFormat alloc] initWithAttributes:a];
    NSOpenGLContext *o = p ? [[NSOpenGLContext alloc] initWithFormat:p shareContext:nil] : nil;
    CGLContextObj c = o.CGLContextObj;
    if (!c) return printf("no context\n"), 3;
    [o makeCurrentContext], say("shown");
    NSObject *s = [[objc_getClass("NSCGLSurface") alloc] init];
    [s setSize:CGSizeMake(640, 480)];
    host_no_windows = 1; /* refused is all right, but OpenGL asks our device something then */
    const BOOL refused = ![s attachCGLContext:c];
    host_no_windows = 0;
    if (!refused) return printf("shown: there is a surface that the kernel doesn't know\n"), 1;
    const BOOL attached = [s attachCGLContext:c];
    if (!attached || glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE) return printf("shown: no surface, attached %d\n", attached), 1;
    count_failures(our_device);
    program(plain_v, plain_f), vertices(tri, sizeof(tri)), glEnable(GL_DEPTH_TEST);
    uint64_t bytes = 0, early = 0;
    unsigned buffers = 0, before = 0;
    for (int i = 1; i <= frames; i++) {
        glViewport(0, 0, 640, 480), glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT), glDrawArrays(GL_TRIANGLES, 0, 6);
        [s flushRect:CGRectMake(0, 0, 640, 480)];
        if (i == frames / 3) glFinish(), live(&early, &before);
        if (i % MAX(frames / 6, 1) == 0) live(&bytes, &buffers), printf("shown: picture %d, %llu KiB in %u buffers, addresses up to %llu MiB\n", i, bytes >> 10, buffers, reach(our_device) >> 20);
    }
    glFinish(), live(&bytes, &buffers);
    const int more = (int)(buffers - before);
    printf("shown: %d buffers more over two thirds of %d pictures, %u of %u command buffers failed%s\n", more, frames, failures, sent, more >= 32 || failures ? "  WRONG" : "");
    if (more >= 32) host_sizes();
    return more >= 32 || failures || glGetError();
}
#endif
static double now(void) { return CACurrentMediaTime(); }
static int window(double seconds, bool vsync) {
    enum { CUBES = 2000 };
    [NSApplication sharedApplication], [NSApp setActivationPolicy:NSApplicationActivationPolicyAccessory];
    NSOpenGLPixelFormatAttribute a[] = {NSOpenGLPFADoubleBuffer, NSOpenGLPFAOpenGLProfile, NSOpenGLProfileVersion4_1Core, NSOpenGLPFAColorSize, 24, NSOpenGLPFADepthSize, 24, 0};
    NSOpenGLPixelFormat *f = [[NSOpenGLPixelFormat alloc] initWithAttributes:a];
    NSWindow *w = [[NSWindow alloc] initWithContentRect:NSMakeRect(60, 60, 640, 480) styleMask:NSWindowStyleMaskTitled backing:NSBackingStoreBuffered defer:NO];
    NSOpenGLView *v = f && w ? [[NSOpenGLView alloc] initWithFrame:NSMakeRect(0, 0, 640, 480) pixelFormat:f] : nil;
    if (!v) return printf("no window or no pixel format\n"), 1;
    w.title = @"OpenGL", w.contentView = v;
    [w orderFrontRegardless], [NSApp finishLaunching];
    const id<MTLDevice> gpu = our_gpu();
    const unsigned long every = getenv("EVERY") ? atol(getenv("EVERY")) : 500;
    uint64_t first = 0, last_at = 0;
    int had = 0;
    count_failures(gpu);
    [v.openGLContext makeCurrentContext], say("window");
    [v.openGLContext setValues:&(GLint){vsync} forParameter:NSOpenGLContextParameterSwapInterval];
    static float box[36 * 8];
    static const uint8_t c[] = {0, 1, 3, 0, 3, 2, 5, 4, 6, 5, 6, 7, 4, 0, 2, 4, 2, 6, 1, 5, 7, 1, 7, 3, 2, 3, 7, 2, 7, 6, 4, 5, 1, 4, 1, 0};
    for (int i = 0; i < 36; i++)
        for (int k = 0; k < 3; k++) box[8 * i + k] = (c[i] >> k & 1) - .5f, box[8 * i + 4 + k] = c[i] >> k & 1, box[8 * i + 3] = box[8 * i + 7] = 1;
    const GLuint p = program(GL4 "layout(location=0) in vec4 p; layout(location=1) in vec4 c; uniform vec4 at; out vec4 k; void main() { float s = sin(at.w), o = cos(at.w); vec3 q = vec3(p.x * o - p.z * s, p.y, p.x * s + p.z * o) * .08 + at.xyz; "
                                 "gl_Position = vec4(q.xy, q.z * .5, 1.); k = c; }", plain_f);
    const GLint at = glGetUniformLocation(p, "at");
    vertices(box, sizeof(box)), glEnable(GL_DEPTH_TEST);
    unsigned long frames = 0;
    double begin = now(), last = begin, longest = 0;
    uint8_t mid[4] = {0};
    for (double t; (t = now()) - begin < seconds; frames++) {
        for (NSEvent *e; (e = [NSApp nextEventMatchingMask:NSEventMaskAny untilDate:nil inMode:NSDefaultRunLoopMode dequeue:YES]);) [NSApp sendEvent:e];
        if (frames) longest = MAX(longest, t - last);
        last = t;
        const NSSize size = [v convertSizeToBacking:v.bounds.size];
        glViewport(0, 0, size.width, size.height), glClearColor(.1, .2, .3, 1), glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
        for (int i = 0; i < CUBES; i++) glUniform4f(at, (i % 50) / 25.f - .98f, (i / 50) / 20.f - .97f, 0, t - begin + i), glDrawArrays(GL_TRIANGLES, 0, 36);
        glEnable(GL_SCISSOR_TEST), glScissor(4, 4, 8, 8), glClearColor(1, .5, .25, 1), glClear(GL_COLOR_BUFFER_BIT), glDisable(GL_SCISSOR_TEST);
        if (frames == 5) glReadPixels(8, 8, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, mid);
        [v.openGLContext flushBuffer];
        if (glGetError()) return printf("window: an OpenGL error in picture %lu\n", frames), 1;
        if (frames % every == every / 10) {
            last_at = reach(gpu);
            if (!first) first = last_at, had = there;
            printf("window: picture %lu, %d buffers since the first one, the GPU's addresses are used up to %llu MiB, %u of %u command buffers failed\n", frames, there, last_at >> 20, failures, sent);
        }
    }
    const double took = now() - begin;
    const bool right = abs(mid[0] - 255) < 3 && abs(mid[1] - 128) < 3 && abs(mid[2] - 64) < 3;
    printf("window: %lu pictures of %d cubes in %.1f s, %.1f a second, the longest wait %.0f ms, the corner is %s\n", frames, CUBES, took, frames / took, longest * 1e3, right ? "right" : "WRONG");
    [w orderOut:nil], glFinish();
    last_at = reach(gpu);
    const bool grows = !last_at || last_at > first + (64 << 20) || there > had + 64;
    printf("window: %u of %u command buffers failed, %d buffers more than after the first %lu pictures, addresses used up to %llu MiB then and %llu at the end%s\n", failures, sent, there - had, every / 10, first >> 20,
           last_at >> 20, failures || grows ? "  WRONG" : "");
    return !right || failures || grows;
}
int main(int argc, char **argv) {
    setvbuf(stdout, NULL, _IOLBF, 0);
    for (unsigned i = 0, r = 1; i < sizeof(noise); i++) r = r * 1103515245 + 12345, noise[i] = r >> 16;
    for (int i = 0; i < 64; i++) dots[i] = (i / 8 + i) & 1 ? 0xff20c0ffu : 0x80ff4010u;
    @autoreleasepool {
#ifndef DEVICE
        setenv("MALUM_G77_APP", "1", 0);
        if (argc < 2) return 2;
        if (!getenv("MAC")) {
            mac = MTLCreateSystemDefaultDevice(), mac_id = mac.registryID;
            NSBundle *b = [NSBundle bundleWithPath:@(argv[1])];
            our_device = [b load] ? [[b.principalClass alloc] initWithAcceleratorPort:host_service()] : nil;
            if (!our_device) return printf("no plug-in\n"), 2;
            method_setImplementation(class_getInstanceMethod(object_getClass(our_device), @selector(registryID)), (IMP)as_this_mac);
        }
        argc--, argv++;
#endif
        const char *what = argc > 1 ? argv[1] : "list";
        int r = 2;
        if (!strcmp(what, "list")) r = list();
        else if (!strcmp(what, "draw")) r = compare(argc > 2 ? argv[2] : NULL);
        else if (!strcmp(what, "window")) r = window(argc > 2 ? atof(argv[2]) : 10, argc > 3);
#ifndef DEVICE
        else if (!strcmp(what, "answers")) r = answers();
        else if (!strcmp(what, "families")) r = families();
        else if (!strcmp(what, "points")) r = points();
        else if (!strcmp(what, "shown")) r = shown(argc > 2 ? atoi(argv[2]) : 180);
        else if (!strcmp(what, "memory")) r = memory(argc > 2 ? atoi(argv[2]) : 180);
#endif
        printf("%s: %s\n", what, r == 0 ? "PASSED" : r == 3 ? "NO GPU RENDERER" : "FAILED");
#ifndef DEVICE
        if (our_device) printf("%lu jobs\n", host_jobs());
#endif
        return r;
    }
}

/* What OpenGL draws into for a window. AppleMetalOpenGLRenderer asks the device for such an object, tells it the number of
 * the window's surface, and draws into the IOSurfaces that it has. To show one, OpenGL.framework tells SkyLight its place, and
 * SkyLight, in the same program, asks the accelerator service of the kernel for it (mt6893_gl_surface.cpp).
 * Copied from MordorMinion's port to the RK3588 (github.com/MordorMinion/ProjectMalum, 2270dbcf,
 * malum-metal/programs/gldrawable.m), with other names. SPDX-License-Identifier: MIT. See THIRD_PARTY_NOTICES.md.
 * Part of MalumV3DMetal.m, which is compiled as a whole. */
enum { GL_PICTURES = 16 };
enum { GL_CLIENT = 0x20, GL_SET_ID_MODE = 7, GL_GET_SHAPE = 100, GL_PUT_PICTURE = 101 }; /* mt6893_gl_surface.cpp */
enum { GL_NOT_READY = (int)0xe00002d8 };                                                 /* kIOReturnNotReady */

/* As Metal's MTLIOAccelGLDrawable. Everything answers 0 when it went well. */
@interface MalumGLDrawable : NSObject {
@public
    mach_port_t _accelerator, _connect;
    uint32_t _surface, _width, _height, _shownWidth, _shownHeight;
    uint64_t _mode;
    void *_pictures[GL_PICTURES];
}
@end

@implementation MalumGLDrawable
- (void)dropPictures {
    for (uint64_t i = 0; i < GL_PICTURES; i++) {
        if (!_pictures[i]) continue;
        const uint64_t none[2] = {i, 0};
        IOConnectCallScalarMethod(_connect, GL_PUT_PICTURE, none, 2, NULL, NULL);
        CFRelease(_pictures[i]);
        _pictures[i] = NULL;
    }
}
- (int)clearDrawable {
    [self dropPictures];
    if (_connect) IOServiceClose(_connect);
    _connect = 0;
    _surface = 0;
    return KERN_SUCCESS;
}
- (void)dealloc {
    [self clearDrawable];
    [super dealloc];
}
- (int)setDrawableSurface:(unsigned)surface
                     mode:(uint64_t)mode
           colorDepthMode:(unsigned)depth
                     face:(unsigned)face
                    level:(unsigned)level
                 volatile:(unsigned)is_volatile
              fixedSource:(unsigned)fixed
             scaleOptions:(unsigned)options
              scaledWidth:(unsigned)width
             scaledHeight:(unsigned)height {
    (void)depth, (void)face, (void)level, (void)is_volatile, (void)options;
    if (surface != _surface || !_connect) {
        [self clearDrawable];
        kern_return_t result = IOServiceOpen(_accelerator, mach_task_self(), GL_CLIENT, &_connect);
        const uint64_t which[2] = {surface, 0};
        if (result == KERN_SUCCESS)
            result = IOConnectCallScalarMethod(_connect, GL_SET_ID_MODE, which, 2, NULL, NULL);
        if (result != KERN_SUCCESS) {
            [self clearDrawable];
            return result;
        }
        _surface = surface;
    }
    uint64_t shape[3] = {0};
    uint32_t count = 3;
    const kern_return_t result = IOConnectCallScalarMethod(_connect, GL_GET_SHAPE, NULL, 0, shape, &count);
    if (result != KERN_SUCCESS) return result;
    _shownWidth = (uint32_t)shape[0], _shownHeight = (uint32_t)shape[1];
    if (!fixed || !width || !height) width = _shownWidth, height = _shownHeight;
    /* a window that has no size yet: OpenGL comes again when it has one */
    if (!width || !height) return GL_NOT_READY;
    if (width != _width || height != _height || (mode ^ _mode) & 15) [self dropPictures];
    _width = width, _height = height, _mode = mode;
    return KERN_SUCCESS;
}
static void gl_number(id to, NSString *key, uint64_t v) {
    id n = [[objc_getClass("NSNumber") alloc] initWithUnsignedLongLong:v];
    [to setObject:n forKey:key];
    [n release];
}
/* Retained. */
- (void *)lookupIOSurfaceAtIndex:(NSUInteger)index {
    if (index >= GL_PICTURES || !_connect || !_width) return NULL;
    if (!_pictures[index]) {
        /* eIOAccelSurfaceModeBits: ten bits a colour, or floats of 16; everything else that OpenGL has here is 8888 */
        const unsigned depth = _mode & 15, bytes = depth == 11 || depth == 12 ? 8 : 4;
        id made_of = [[objc_getClass("NSMutableDictionary") alloc] init];
        gl_number(made_of, @"IOSurfaceWidth", _width);
        gl_number(made_of, @"IOSurfaceHeight", _height);
        gl_number(made_of, @"IOSurfaceBytesPerElement", bytes);
        gl_number(made_of, @"IOSurfaceBytesPerRow", ((uint64_t)_width * bytes + 63) & ~63ull);
        gl_number(made_of, @"IOSurfacePixelFormat",
                  bytes == 8 ? 0x52476841u : depth == 15 ? 0x6c313072u : 0x42475241u); /* RGhA, l10r, BGRA */
        void *made = IOSurfaceCreate(made_of);
        [made_of release];
        if (!made) return NULL;
        const uint64_t put[2] = {index, IOSurfaceGetID(made)};
        if (IOConnectCallScalarMethod(_connect, GL_PUT_PICTURE, put, 2, NULL, NULL) != KERN_SUCCESS) {
            CFRelease(made);
            return NULL;
        }
        _pictures[index] = made;
    }
    return CFRetain(_pictures[index]);
}
/* The rectangle and the interval are SkyLight's affair, which gets them from OpenGL.framework itself */
- (int)setSwapInterval:(int)interval limit:(int)limit {
    (void)interval, (void)limit;
    return KERN_SUCCESS;
}
- (int)setSwapRectX:(unsigned)x y:(unsigned)y w:(unsigned)w h:(unsigned)h {
    (void)x, (void)y, (void)w, (void)h;
    return KERN_SUCCESS;
}
- (unsigned)width {
    return _width;
}
- (unsigned)height {
    return _height;
}
- (unsigned)surfaceWidth {
    return _shownWidth;
}
- (unsigned)surfaceHeight {
    return _shownHeight;
}
- (uint64_t)windowMode {
    return _mode;
}
@end

/* The size and the kind of pixels of a window's surface. OpenGL asks the device for it when a view is drawn whose window isn't on the
 * screen. 0 when it went well; else OpenGL keeps the kind that it has. */
static int gl_surface_mode(mach_port_t accelerator, uint32_t surface, uint64_t *mode, uint32_t *width,
                           uint32_t *height) {
    mach_port_t connect = 0;
    kern_return_t result = IOServiceOpen(accelerator, mach_task_self(), GL_CLIENT, &connect);
    if (result != KERN_SUCCESS) return result;
    const uint64_t which[2] = {surface, 0};
    uint64_t shape[3] = {0};
    uint32_t count = 3;
    result = IOConnectCallScalarMethod(connect, GL_SET_ID_MODE, which, 2, NULL, NULL);
    if (result == KERN_SUCCESS)
        result = IOConnectCallScalarMethod(connect, GL_GET_SHAPE, NULL, 0, shape, &count);
    IOServiceClose(connect);
    if (result != KERN_SUCCESS) return result;
    if (!(shape[2] & 15)) return GL_NOT_READY; /* nobody has said it yet */
    if (width) *width = (uint32_t)shape[0];
    if (height) *height = (uint32_t)shape[1];
    if (mode) *mode = shape[2];
    return KERN_SUCCESS;
}

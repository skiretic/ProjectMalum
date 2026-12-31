/* SPDX-License-Identifier: MIT */
/* Core Animation layers with round corners on this Mac's GPU and on the plug-in with the simulated one, as WindowServer
 * and the applications draw them: layers PLUGIN.bundle [FOLDER for the pictures].
 * FROM=12: from that scene on, TO=13: up to that one. RUN=500 with G77_IDLE=1: the glass in motion, only the CPU time per picture, no comparison (MAC=1: Apple's GPU).
 * FRAMES=20: so many pictures of a desktop in motion, none waited for, all compared at the end (with PROG=WindowServer G77_LATE=3).
 * APPLES=1: Core Animation's own steps for this Mac's GPU, glass then differs by up to 27.
 * layers - FOLDER: only the GPU that macOS has, for a run on the device. Compare the pictures with those of another. */
#import <AppKit/AppKit.h>
#import <IOSurface/IOSurface.h>
#import <Metal/Metal.h>
#import <QuartzCore/QuartzCore.h>
#import <dlfcn.h>
#import <objc/message.h>
#import <objc/runtime.h>
/* ROUND=1: round corners wherever a scene has continuous ones, to look at the rest */
#define SMOOTH (getenv("ROUND") ? kCACornerCurveCircular : kCACornerCurveContinuous)
@interface NSObject (Device)
- (id)initWithAcceleratorPort:(mach_port_t)port;
@end
#ifdef ALONE /* without the simulated GPU */
static unsigned host_service(void) { return 0; }
static unsigned long host_jobs(void) { return 0; }
#else
unsigned host_service(void);
unsigned long host_jobs(void);
#endif
enum { W = 1024, H = 512, SCENES = 29 };
/* Core Animation draws in other steps for a GPU of Apple's: glass; the outline of a shape, which the GPU then draws itself
 * instead of taking a picture of it from the CPU (up to 62 off along the edge); all layers in one pass with more targets.
 * For a comparison of the drawing alone, this Mac's GPU gives it the plug-in's answers. APPLES=1: its own. */
static bool for_ca(void *caller) {
    Dl_info from = {0};
    return dladdr(caller, &from) && from.dli_fname && strstr(from.dli_fname, "QuartzCore");
}
static BOOL (*family)(id, SEL, NSInteger), (*ours_family)(id, SEL, NSInteger);
/* MAC_SAYS=1004, OURS_SAYS=1004: one of the two, or both, say that they are in that family, too. With 1004 (Apple4) Core Animation draws glass
 * another way. Its edge is then up to 15 of 255 different, on this Mac's GPU as on ours, and the two are equal if both say it or neither. */
static BOOL says(const char *who, NSInteger f) { return getenv(who) && atoi(getenv(who)) == f; }
static BOOL ours_too(id d, SEL c, NSInteger f) { return (for_ca(__builtin_return_address(0)) && says("OURS_SAYS", f)) || ours_family(d, c, f); }
static BOOL as_ours(id d, SEL c, NSInteger f) { return for_ca(__builtin_return_address(0)) ? f == MTLGPUFamilyCommon1 || says("MAC_SAYS", f) : family(d, c, f); }
static void same_answers(id<MTLDevice> mac, id<MTLDevice> ours) {
    if (getenv("OURS_SAYS")) ours_family = (void *)method_setImplementation(class_getInstanceMethod(object_getClass(ours), @selector(supportsFamily:)), (IMP)ours_too);
    Method m = class_getInstanceMethod(object_getClass(mac), @selector(supportsFamily:));
    family = (void *)method_setImplementation(m, (IMP)as_ours);
    for (NSString *name in @[ @"supportsMemorylessRenderTargets", @"supportsTileShaders", @"supportsNativeHardwareFP16", @"supportsSIMDGroup", @"supportsSIMDReduction", @"supportsYCBCRFormats12", @"supportsYCBCRPackedFormats12", @"supportsExtendedXR10Formats" ]) {
        const SEL ask = NSSelectorFromString(name);
        m = class_getInstanceMethod(object_getClass(mac), ask);
        if (!m || ([ours respondsToSelector:ask] && ((BOOL (*)(id, SEL))[(id)ours methodForSelector:ask])(ours, ask))) continue;
        BOOL (*own)(id, SEL) = (void *)method_getImplementation(m);
        method_setImplementation(m, imp_implementationWithBlock(^BOOL(id d) { return !for_ca(__builtin_return_address(0)) && own(d, ask); }));
    }
}
static CGColorRef grey(double g, double a) { return CGColorCreateGenericGray(g, a); }
static CGImageRef ring(void) { // a frame to be stretched in nine parts
    CGColorSpaceRef cs = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
    CGContextRef c = CGBitmapContextCreate(NULL, 41, 41, 8, 0, cs, kCGImageAlphaPremultipliedFirst | kCGBitmapByteOrder32Little);
    CGContextSetRGBStrokeColor(c, 1, 1, 1, .5);
    CGContextAddPath(c, CGPathCreateWithRoundedRect(CGRectMake(.5, .5, 40, 40), 18, 18, NULL)), CGContextStrokePath(c);
    return CGBitmapContextCreateImage(c);
}
static CGImageRef icon(int i);
/* The shape of a glass view with another radius for one corner, and a second shape beside it: then Core Animation draws the
 * distances into a texture first, as for Maps' side panel */
static void uneven(CALayer *l) {
    typedef struct { CGSize at[4]; } Radii;
    if ([l isKindOfClass:NSClassFromString(@"CASDFElementLayer")] && [l respondsToSelector:@selector(setCornerRadii:)]) {
        ((void (*)(id, SEL, Radii))objc_msgSend)(l, @selector(setCornerRadii:), (Radii){{{26, 26}, {26, 26}, {8, 8}, {26, 26}}});
        CALayer *more = [NSClassFromString(@"CASDFElementLayer") layer];
        more.frame = CGRectMake(l.frame.size.width - 40, 100, 90, 90), more.cornerRadius = 26, more.cornerCurve = kCACornerCurveContinuous;
        [l.superlayer addSublayer:more];
        return;
    }
    for (CALayer *s in l.sublayers) uneven(s);
}
/* The system's materials, dark or light, in a round view: a blurred copy of what is behind, one color over it, and one that only makes it lighter (or
 * darker). SwiftUI's (.thinMaterial, as Maps has under its "..." buttons) are round layers side by side, the color in the first one; UIKit's
 * (UIBlurEffect) lie in one that is round. Read from the layers that both make: a hosting view, a UIVisualEffectView in a Catalyst program */
static CALayer *material(CGRect at, bool swift, double saturate, double tint, double alpha, double limit) {
    const double radius = MIN(at.size.width, at.size.height) / 2;
    CALayer *whole = [CALayer layer], *back = [NSClassFromString(@"CABackdropLayer") layer], *color = [CALayer layer], *last = [CALayer layer];
    whole.frame = at, back.frame = color.frame = last.frame = whole.bounds, back.masksToBounds = YES;
    NSMutableArray *filters = [NSMutableArray new];
    for (NSString *n in swift ? @[ @"colorSaturate", @"gaussianBlur" ] : @[ @"sdrNormalize", @"gaussianBlur", @"colorSaturate" ]) {
        id f = [NSClassFromString(@"CAFilter") performSelector:@selector(filterWithType:) withObject:n];
        if (!f) continue;
        if ([n isEqual:@"gaussianBlur"]) [f setValue:swift ? @60 : @30 forKey:@"inputRadius"], [f setValue:@YES forKey:@"inputNormalizeEdges"];
        if ([n isEqual:@"colorSaturate"]) [f setValue:@(saturate) forKey:@"inputAmount"];
        [filters addObject:f];
    }
    back.filters = filters, [back setValue:swift ? @.25 : @.125 forKey:@"scale"];
    CALayer *under = swift ? back : color;
    under.backgroundColor = CGColorCreateSRGB(tint, tint, tint, alpha);
    last.backgroundColor = CGColorCreateSRGB(limit, limit, limit, 1), last.compositingFilter = tint < .5 ? @"lightenBlendMode" : @"darkenBlendMode";
    if (swift) back.cornerRadius = last.cornerRadius = radius, last.masksToBounds = YES, [whole setValue:@NO forKey:@"allowsGroupBlending"]; // the last one blends with all that is behind
    else whole.cornerRadius = radius, whole.masksToBounds = YES;
    [whole addSublayer:back], [whole addSublayer:last];
    if (!swift) [whole insertSublayer:color below:last];
    return whole;
}
static CALayer *scene(int n, double at) {
    CALayer *root = [CALayer layer], *l = [CALayer layer];
    root.frame = CGRectMake(0, 0, W, H), root.backgroundColor = CGColorCreateSRGB(.2, .35, .5, 1);
    l.frame = CGRectMake(20 + at, 15 + at, 270, 160), l.backgroundColor = grey(.16, 1);
    [root addSublayer:l];
    l.cornerRadius = 18;
    CALayer *in = [CALayer layer];
    in.frame = CGRectMake(120, 0, 150, 160), in.backgroundColor = grey(.3, 1);
    switch (n) {
    case 0: break;
    case 1: l.cornerCurve = SMOOTH; break;
    case 2: l.cornerCurve = SMOOTH, l.borderWidth = 1, l.borderColor = grey(1, .4); break;
    case 3: l.masksToBounds = YES, [l addSublayer:in]; break;
    case 4: l.masksToBounds = YES, l.cornerCurve = SMOOTH, [l addSublayer:in]; break;
    case 5: l.maskedCorners = kCALayerMaxXMaxYCorner, l.masksToBounds = YES, l.cornerCurve = SMOOTH, [l addSublayer:in]; break;
    case 6: l.cornerRadius = 0, l.contents = (id)ring(), l.contentsCenter = CGRectMake(20 / 41., 20 / 41., 1 / 41., 1 / 41.); break;
    case 7: l.shadowOpacity = .7, l.shadowRadius = 9, l.shadowOffset = CGSizeMake(0, -4); break;
    case 8: l.masksToBounds = YES, l.opacity = .6, l.cornerCurve = SMOOTH, [l addSublayer:in]; break;
    case 10: case 11: // System Settings' boxes: a thin white over dark, in a window with round corners
        l.frame = CGRectMake(96 + at, 40 + at, 741, 440), l.masksToBounds = n == 10, l.cornerCurve = SMOOTH, l.borderWidth = n - 10, l.borderColor = grey(1, .1);
        for (int i = 0; i < 4; i++) {
            CALayer *box = [CALayer layer];
            box.frame = CGRectMake(253, 12 + i * 107, 468, 97), box.backgroundColor = grey(1, .04), box.cornerRadius = i < 2 ? 16 : 18;
            box.cornerCurve = i & 1 ? SMOOTH : kCACornerCurveCircular;
            [l addSublayer:box];
        }
        break;
    case 14: // more textures than one job can name: the pass is split between two draws
        l.hidden = YES;
        for (int i = 0; i < 160; i++) {
            CALayer *s = [CALayer layer];
            enum { N = 17 }; // with 16 the middle of every fifth pixel is on the border of two texels, and either is right
            uint32_t *px = malloc(N * N * 4);
            for (int k = 0; k < N * N; k++) px[k] = 0xff000000u | (i * 53 & 255) << 16 | (i * 97 & 255) << 8 | (k * 3 & 255);
            CGContextRef c = CGBitmapContextCreate(px, N, N, 8, N * 4, CGColorSpaceCreateWithName(kCGColorSpaceSRGB), kCGImageAlphaNoneSkipFirst | kCGBitmapByteOrder32Little);
            s.frame = CGRectMake(10 + i % 20 * 50 + at, 10 + i / 20 * 60, 40, 48), s.contents = (id)CGBitmapContextCreateImage(c), s.magnificationFilter = kCAFilterNearest;
            [root addSublayer:s];
        }
        break;
    case 17: // MALUM_WS_AIR=2m: shaders that use some of the vertex attributes only, not those before the color
        l.hidden = YES;
        for (int i = 0; i < 24; i++) {
            const CGRect b = CGRectMake(0, 0, 110, 140);
            CGColorRef blue = CGColorCreateSRGB(0, .47, 1, 1), red = CGColorCreateSRGB(1, .2, .2, .7);
            CALayer *s;
            if (i % 8 < 4) {
                CAShapeLayer *q = [CAShapeLayer layer];
                q.path = i & 1 ? CGPathCreateWithRoundedRect(CGRectInset(b, 5, 5), 20, 20, NULL) : CGPathCreateWithEllipseInRect(CGRectInset(b, 5, 5), NULL);
                q.fillColor = i & 2 ? NULL : blue, q.strokeColor = i & 2 ? red : NULL, q.lineWidth = 6, s = q;
            } else if (i % 8 < 6) {
                CAGradientLayer *g = [CAGradientLayer layer];
                g.colors = @[ (id)blue, (id)red, (id)CGColorCreateSRGB(1, 1, 0, 1) ], g.cornerRadius = 12;
                if (i & 1) g.type = kCAGradientLayerRadial, g.startPoint = CGPointMake(.5, .5), g.endPoint = CGPointMake(1, 1);
                s = g;
            } else
                s = [CALayer layer], s.contents = (id)ring();
            s.frame = CGRectMake(15 + i % 8 * 125 + at, 20 + i / 8 * 160, 110, 140);
            if (i / 8 == 1) s.shadowOpacity = .8, s.shadowColor = red, s.shadowRadius = 8, s.opacity = .9;
            if (i / 8 == 2) s.masksToBounds = YES, s.cornerRadius = 30, s.cornerCurve = SMOOTH, s.borderWidth = 2, s.borderColor = blue;
            [root addSublayer:s];
        }
        break;
    case 18: case 19: // distance fields, as glass draws its bright edges and fills itself: round or continuous corners, one shape or two merged
        l.hidden = YES;
        for (int i = 0; i < 6; i++) {
            CALayer *f = [NSClassFromString(@"CASDFLayer") layer];
            f.frame = CGRectMake(20 + i % 3 * 330 + at, 20 + i / 3 * 240, 300, 200);
            id e = [NSClassFromString(@"CASDFKeyFillHighlightEffect") new];
            for (NSString *k in @[ @"key", @"fill" ]) {
                const double s = [k isEqual:@"key"] ? 1 : .6;
                /* Not the whole amount: with 1, rounding decides about the pixels where the light ends. */
                [e setValue:@(3 * s) forKey:[k stringByAppendingString:@"Height"]], [e setValue:@(.8 * s) forKey:[k stringByAppendingString:@"Amount"]];
                [e setValue:@(M_PI / 4 * (s == 1 ? 1 : 5)) forKey:[k stringByAppendingString:@"Angle"]], [e setValue:@(M_PI / 2) forKey:[k stringByAppendingString:@"Spread"]];
                [e setValue:(id)grey(1, s) forKey:[k stringByAppendingString:@"Color"]];
            }
            [f setValue:e forKey:@"effect"];
            if (n == 19) e = [NSClassFromString(@"CASDFFillEffect") new], [e setValue:(id)CGColorCreateSRGB(1, .4, .1, .6) forKey:@"color"], [f setValue:e forKey:@"effect"];
            for (int k = 0; k <= i / 3; k++) {
                CALayer *s = [NSClassFromString(@"CASDFElementLayer") layer];
                s.frame = i < 3 ? CGRectMake(10, 10, 280, 180) : CGRectMake(10 + k * 130, 20 + k * 40, 140, 110);
                s.cornerRadius = 40, s.cornerCurve = i % 3 ? SMOOTH : kCACornerCurveCircular;
                if (i % 3 == 2) s.cornerRadius = i < 3 ? 90 : 55;
                [f addSublayer:s];
            }
            [root addSublayer:f];
        }
        break;
    case 20: case 21: { // cards turned about the vertical, in perspective, as iStat Menus shows its themes
        l.hidden = YES;
        CATransform3D far = CATransform3DIdentity;
        far.m34 = -1 / 500.;
        for (int i = 0; i < 9; i++) {
            CALayer *s = [CALayer layer], *t = [CALayer layer];
            uint32_t *px = malloc(200 * 320 * 4);
            for (int k = 0; k < 200 * 320; k++) {
                const int x = k % 200, y = k / 200;
                px[k] = y > 200 && y < 290 && x > 15 && x < 185 && x / 4 % 2 && y > 205 + x * 37 % 50 ? 0xffff5090u : x / 8 + y / 8 & 1 && y < 60 ? 0xff40a0ffu : 0xff000000u | (40 + i * 13) << 16 | (90 - i * 7) << 8 | 72;
            }
            CGContextRef c = CGBitmapContextCreate(px, 200, 320, 8, 800, CGColorSpaceCreateWithName(kCGColorSpaceSRGB), kCGImageAlphaNoneSkipFirst | kCGBitmapByteOrder32Little);
            s.bounds = CGRectMake(0, 0, 200, 320), s.position = CGPointMake(512 + (i - 4) * 105 + at, 250), s.contents = (id)CGBitmapContextCreateImage(c), s.zPosition = -abs(i - 4) * 30;
            if (n == 21) s.cornerRadius = 16, s.masksToBounds = YES, s.borderWidth = 2, s.borderColor = grey(1, .3);
            s.transform = CATransform3DMakeRotation(i == 4 ? 0 : i < 4 ? 1.05 : -1.05, 0, 1, 0);
            t.frame = CGRectMake(20, 20, 60, 30), t.backgroundColor = grey(1, .8), [s addSublayer:t];
            [root addSublayer:s];
        }
        root.sublayerTransform = far;
        break;
    }
    case 22: // shadows of all sizes, of the layer's shape, of a path and of a picture
        l.hidden = YES;
        for (int i = 0; i < 10; i++) {
            static const double radius[] = {1, 2, 3, 5, 8, 12, 18, 26, 40, 9};
            const CGRect b = CGRectMake(0, 0, 110, 120);
            CALayer *s = [CALayer layer];
            s.frame = CGRectMake(50 + i % 5 * 200 + at, 60 + i / 5 * 240 + at, 110, 120), s.shadowOpacity = .8, s.shadowRadius = radius[i], s.shadowOffset = CGSizeMake(i % 3 * 3, -4);
            if (i == 9) s.contents = (id)ring();
            else s.backgroundColor = grey(.9, 1), s.cornerRadius = i * 5;
            if (i % 3 == 1) s.shadowPath = CGPathCreateWithRoundedRect(b, 20, 20, NULL);
            if (i % 3 == 2) s.shadowPath = CGPathCreateWithEllipseInRect(b, NULL), s.shadowColor = CGColorCreateSRGB(.6, 0, 0, 1);
            [root addSublayer:s];
        }
        break;
    case 23: // flat layers, turned: their edges and corners run across the pixels
        l.hidden = YES;
        for (int i = 0; i < 8; i++) {
            CALayer *s = [CALayer layer], *t = [CALayer layer];
            s.bounds = CGRectMake(0, 0, 150, 110), s.position = CGPointMake(130 + i % 4 * 250 + at, 130 + i / 4 * 250), s.backgroundColor = grey(.8, 1);
            if (i & 1) s.cornerRadius = 25;
            if (i & 2) s.cornerCurve = SMOOTH, s.masksToBounds = YES;
            if (i & 4) s.contents = (id)icon(i), s.magnificationFilter = i & 1 ? kCAFilterNearest : kCAFilterLinear;
            t.frame = CGRectMake(90, 60, 60, 50), t.backgroundColor = CGColorCreateSRGB(.8, .2, .1, 1), [s addSublayer:t];
            s.transform = CATransform3DMakeRotation(.3 + i * .7, 0, 0, 1);
            if ((i & 5) == 5) { // "nearest": no pixel closer than .01 texel to where the picture's color changes. There either texel is right, and rounding decides
                s.position = CGPointMake(s.position.x + .3, s.position.y + .1);
                s.transform = CATransform3DMakeRotation(atan2(3, 4), 0, 0, 1);
            }
            [root addSublayer:s];
        }
        break;
    case 24: // corners with a radius of their own each, also oval ones; the last four are masks, as the side panel of Maps probably has one
        l.hidden = YES;
        for (int i = 0; i < 8; i++) {
            typedef struct { CGSize at[4]; } Radii;
            CALayer *s = [CALayer layer], *t = [CALayer layer];
            const double a = i & 1 ? 24 : 40, b = i & 1 ? 12 : 40, c = i & 2 ? 8 : a;
            s.frame = CGRectMake(20 + i % 4 * 250 + at, 20 + i / 4 * 245 + at, 220, 200), s.backgroundColor = CGColorCreateSRGB(.8, .75, .7, i & 1 ? .8 : 1);
            if ([s respondsToSelector:@selector(setCornerRadii:)])
                ((void (*)(id, SEL, Radii))objc_msgSend)(s, @selector(setCornerRadii:), (Radii){{{a, b}, {c, c}, {a, a}, {c, b}}});
            if (i & 1) s.cornerCurve = SMOOTH;
            if (i & 4) s.masksToBounds = YES, t.frame = CGRectMake(110, 0, 110, 200), t.backgroundColor = CGColorCreateSRGB(.1, .4, .6, 1), [s addSublayer:t];
            else s.borderWidth = i > 1 ? 3 : 0, s.borderColor = CGColorCreateSRGB(.1, .1, .5, .7), s.shadowOpacity = i < 2 ? .6 : 0, s.shadowRadius = 6;
            [root addSublayer:s];
        }
        break;
    case 25: // distance fields whose corners have a radius of their own each: Maps' side panel is glass of this shape (#242)
        l.hidden = YES;
        for (int i = 0; i < 6; i++) {
            typedef struct { CGSize at[4]; } Radii;
            const double a = 26, b = i % 3 == 1 ? 60 : 8;
            CALayer *f = [NSClassFromString(@"CASDFLayer") layer], *s = [NSClassFromString(@"CASDFElementLayer") layer];
            f.frame = CGRectMake(20 + i % 3 * 330 + at, 20 + i / 3 * 240, 300, 200);
            id e = [NSClassFromString(i < 3 ? @"CASDFFillEffect" : @"CASDFKeyFillHighlightEffect") new];
            if (i < 3) [e setValue:(id)CGColorCreateSRGB(1, .4, .1, .6) forKey:@"color"];
            else for (NSString *k in @[ @"key", @"fill" ]) {
                [e setValue:@6 forKey:[k stringByAppendingString:@"Height"]], [e setValue:@.8 forKey:[k stringByAppendingString:@"Amount"]];
                [e setValue:@(M_PI / 4 * ([k isEqual:@"key"] ? 1 : 5)) forKey:[k stringByAppendingString:@"Angle"]], [e setValue:@(M_PI / 2) forKey:[k stringByAppendingString:@"Spread"]];
                [e setValue:(id)grey(1, 1) forKey:[k stringByAppendingString:@"Color"]];
            }
            [f setValue:e forKey:@"effect"];
            s.frame = CGRectMake(10, 10, 280, 180), s.cornerCurve = i % 3 == 2 ? kCACornerCurveCircular : kCACornerCurveContinuous;
            if ([s respondsToSelector:@selector(setCornerRadii:)])
                ((void (*)(id, SEL, Radii))objc_msgSend)(s, @selector(setCornerRadii:), (Radii){{{a, a}, {a, a}, {b, b}, {a, a}}});
            [f addSublayer:s], [root addSublayer:f];
        }
        break;
    case 15: case 16: // blend functions beyond Porter-Duff, first drawn with QuartzCore's general shader
        l.hidden = YES;
        for (int i = 0; i < 6; i++) {
            CALayer *s = [CALayer layer];
            s.frame = CGRectMake(20 + i * 160 + at, 100, 140, 60), s.contents = (id)ring(), s.backgroundColor = CGColorCreateSRGB(.3, .5, .2, .6);
            if (i) s.contentsCenter = CGRectMake(20 / 41., 20 / 41., 1 / 41., 1 / 41.);
            s.compositingFilter = n == 15 ? @"plusL" : @"plusD";
            [root addSublayer:s];
        }
        break;
    case 27: // the lighter of two colors, as 15 and 16, and as small round fills; the last ones see-through
        l.hidden = YES;
        for (int i = 0; i < 4; i++) {
            CALayer *s = [CALayer layer];
            s.frame = CGRectMake(i * 256, 0, 256, H), s.backgroundColor = CGColorCreateSRGB(i & 1 ? .7 : .1, i & 2 ? .6 : .2, i ? .3 : .9, 1), [root addSublayer:s];
        }
        for (int i = 0; i < 18; i++) {
            CALayer *s = [CALayer layer];
            s.frame = i < 6 ? CGRectMake(20 + i * 160 + at, 60, 140, 60) : CGRectMake(20 + (i - 6) * 84 + at, 200 + i % 3 * 60 + at, 8 + i * 3, 8 + i * 3);
            s.backgroundColor = CGColorCreateSRGB(i % 3 / 2., i % 4 / 3., i % 5 / 4., i < 12 ? 1 : .5), s.cornerRadius = i < 6 ? 0 : 4 + i * 1.5;
            if (i < 6) s.contents = (id)ring(), s.backgroundColor = CGColorCreateSRGB(.3, .5, .2, .6);
            if (i % 6) s.contentsCenter = CGRectMake(20 / 41., 20 / 41., 1 / 41., 1 / 41.);
            s.compositingFilter = @"lightenBlendMode", [root addSublayer:s];
        }
        break;
    case 28: { // small round materials over a photo with bright and dark parts (#247)
        l.hidden = YES;
        uint32_t *px = malloc(W * H * 4);
        for (int y = 0; y < H; y++) for (int x = 0; x < W; x++) {
            const bool bright = (x / 37 + y / 23 + (x + 2 * y) / 71) % 2;
            const int more = (x * 7 + y * 13) % 23;
            px[y * W + x] = 0xff000000u | (bright ? 205 + more : 30 + more) << 16 | (bright ? 195 + more : 18 + x * 60 / W) << 8 | (bright ? 170 + y * 60 / H : 10 + more);
        }
        CGContextRef c = CGBitmapContextCreate(px, W, H, 8, W * 4, CGColorSpaceCreateWithName(kCGColorSpaceSRGB), kCGImageAlphaNoneSkipFirst | kCGBitmapByteOrder32Little);
        root.contents = (id)CGBitmapContextCreateImage(c);
        static const double kinds[][5] = {{1, 1.8, .1569, .5, .095}, {1, 1.9, .9646, .48, .96}, {0, 2, .1569, .6, .11}, {0, 2, .9646, .6, .945}};
        static const int sizes[] = {22, 14, 30, 48, 90, 22, 22};
        for (int i = 0, x = 20; i < 7; x += sizes[i++] + 45) for (int k = 0; k < 4; k++)
            [root addSublayer:material(CGRectMake(x + (i == 5) * 7 + at, 15 + k * 125 + i * 3, sizes[i] * (i == 6 ? 3 : 1), sizes[i]), kinds[k][0], kinds[k][1], kinds[k][2], kinds[k][3], kinds[k][4])];
        break;
    }
    case 12: case 13: case 26: { // Apple's glass over stripes: one panel, or a panel, a bar and three buttons; 26: as 12, one corner with a radius of its own (#242)
        l.hidden = YES;
        for (int i = 0; i < 24; i++) {
            CALayer *s = [CALayer layer];
            s.frame = CGRectMake(i * 43, i % 5 * 30, 26, 380), s.backgroundColor = CGColorCreateSRGB(i % 3 / 2., i % 5 / 4., i % 7 / 6., 1), s.cornerRadius = 9;
            [root addSublayer:s];
        }
        static NSMutableArray *keep;
        if (!keep) [NSApplication sharedApplication], keep = [NSMutableArray new];
        const NSRect f[] = {{{60 + at, 60 + at}, {320, 300}}, {{420, 40}, {540, 90}}, {{440, 200}, {60, 60}}, {{520, 200}, {60, 60}}, {{620, 200}, {200, 36}}};
        for (int i = 0; i < (n == 13 ? 5 : 1); i++) {
            NSWindow *w = [[NSWindow alloc] initWithContentRect:NSMakeRect(0, 0, W, H) styleMask:0 backing:NSBackingStoreBuffered defer:YES];
            NSView *g = [[NSClassFromString(@"NSGlassEffectView") alloc] initWithFrame:f[i]];
            if (!g) { puts("no glass view"); break; }
            [g setValue:@(i ? f[i].size.height / 2 : 26) forKey:@"cornerRadius"];
            NSView *t = [[NSView alloc] initWithFrame:g.bounds];
            [g setValue:t forKey:@"contentView"];
            w.contentView.wantsLayer = YES, [w.contentView addSubview:g], [w.contentView layoutSubtreeIfNeeded], [w displayIfNeeded];
            [keep addObject:w];
            CALayer *gl = g.layer;
            [gl removeFromSuperlayer], gl.frame = f[i], [root addSublayer:gl];
            if (n == 26) uneven(gl);
        }
        break;
    }
    case 9: l.backgroundColor = grey(1, .05), l.cornerCurve = SMOOTH; break;
    }
    return root;
}
static const char *names[] = {"round", "continuous", "border", "clip", "clip continuous", "one corner", "nine parts", "shadow", "clip in a group", "see-through", "boxes", "boxes and a frame", "glass", "five of glass", "many pictures", "plus lighter", "plus darker", "shapes and gradients", "distance fields", "filled distance fields", "tilted cards", "tilted round cards", "shadows", "turned", "uneven corners", "uneven distance fields", "uneven glass", "lighten", "small materials"};
static void draw_as(id<MTLDevice> d, int n, double at, uint8_t *to, int mirror) { // 1: left to right, 2: top to bottom, 3: both
    id<MTLCommandQueue> q = [d newCommandQueue];
    MTLTextureDescriptor *t = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm width:W height:H mipmapped:NO];
    t.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, t.storageMode = MTLStorageModeShared;
    id<MTLTexture> x = [d newTextureWithDescriptor:t];
    CARenderer *r = [CARenderer rendererWithMTLTexture:x options:@{kCARendererMetalCommandQueue : q}];
    [CATransaction begin], [CATransaction setDisableActions:YES];
    CALayer *all = scene(n, at);
    if (mirror) {
        CALayer *turned = [CALayer layer];
        turned.frame = all.frame, [turned addSublayer:all], all.transform = CATransform3DMakeScale(mirror & 1 ? -1 : 1, mirror & 2 ? -1 : 1, 1), all = turned;
    }
    r.layer = all, r.bounds = CGRectMake(0, 0, W, H);
    [CATransaction commit], [CATransaction flush];
    [r beginFrameAtTime:CACurrentMediaTime() timeStamp:NULL], [r addUpdateRect:r.bounds], [r render], [r endFrame];
    id<MTLCommandBuffer> c = [q commandBuffer]; // after the renderer's
    [c commit], [c waitUntilCompleted];
    [x getBytes:to bytesPerRow:W * 4 fromRegion:MTLRegionMake2D(0, 0, W, H) mipmapLevel:0];
}
static void draw(id<MTLDevice> d, int n, double at, uint8_t *to) { draw_as(d, n, at, to, 0); }
/* This Mac's GPU doesn't always agree with itself: the straight edge of a tilted layer covers 0.89 of its pixels, and an M1
 * Pro gives 1 in some rows, but 0.89 in the same rows of the same scene in a mirror. So where ours differs, it must be what
 * this Mac's GPU gives in one of the mirrors. How many values are not: */
static unsigned in_no_mirror(id<MTLDevice> mac, int n, double at, const uint8_t *x, const uint8_t *y) {
    static uint8_t again[W * H * 4], found[W * H * 4];
    unsigned left = 0;
    memset(found, 0, sizeof(found));
    for (int m = 1; m < 4; m++) {
        draw_as(mac, n, at, again, m);
        for (int i = 0; i < W * H * 4; i++) {
            const int px = i / 4 % W, py = i / 4 / W, from = ((m & 2 ? H - 1 - py : py) * W + (m & 1 ? W - 1 - px : px)) * 4 + i % 4;
            found[i] |= abs(again[from] - y[i]) <= 4;
        }
    }
    for (int i = 0; i < W * H * 4; i++) left += i % 4 < 3 && abs(x[i] - y[i]) > 4 && !found[i];
    return left;
}
/* pictures one after the other, each to its own texture; nobody waits before the last */
static CGImageRef icon(int i) {
    CGContextRef c = CGBitmapContextCreate(NULL, 64, 64, 8, 0, CGColorSpaceCreateWithName(kCGColorSpaceSRGB), kCGImageAlphaPremultipliedFirst | kCGBitmapByteOrder32Little);
    CGContextSetRGBFillColor(c, i % 3 / 2., i % 5 / 4., i % 7 / 6., 1), CGContextFillRect(c, CGRectMake(4, 4, 56, 56));
    CGContextSetRGBFillColor(c, 1, 1, 1, 1), CGContextFillRect(c, CGRectMake(10 + i, 20, 12, 30));
    return CGBitmapContextCreateImage(c);
}
enum { FW = 1344, FH = 752 }; // what WindowServer takes for the display's picture: half floats, 1280 x 720 and more
static void frames(id<MTLDevice> d, int count, uint8_t *to) {
    id<MTLCommandQueue> q = [d newCommandQueue];
    MTLTextureDescriptor *t = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA16Float width:FW height:FH mipmapped:NO];
    t.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, t.storageMode = MTLStorageModeShared;
    NSDictionary *mem = @{(id)kIOSurfaceWidth : @(FW), (id)kIOSurfaceHeight : @(FH), (id)kIOSurfaceBytesPerElement : @8, (id)kIOSurfaceBytesPerRow : @(FW * 8), (id)kIOSurfacePixelFormat : @('RGhA')};
    NSMutableArray<id<MTLTexture>> *x = [NSMutableArray new];
    for (int i = 0; i < count; i++) [x addObject:[d newTextureWithDescriptor:t iosurface:IOSurfaceCreate((CFDictionaryRef)mem) plane:0]];
    CARenderer *r = [CARenderer rendererWithMTLTexture:x[0] options:@{kCARendererMetalCommandQueue : q}];
    [CATransaction begin], [CATransaction setDisableActions:YES];
    CALayer *l = scene(getenv("GLASS") ? 13 : 9, 0), *dock = [CALayer layer];
    dock.frame = CGRectMake(1200, 20, 80, 470), dock.backgroundColor = grey(1, .3), dock.cornerRadius = 20, dock.cornerCurve = SMOOTH;
    [l addSublayer:dock];
    for (int i = 0; i < 9; i++) {
        CALayer *s = [CALayer layer];
        s.frame = CGRectMake(14, 10 + i * 51, 48, 48), s.contents = (id)icon(i);
        if (i % 3 == 1) s.shadowOpacity = .7, s.shadowRadius = 5; // with QuartzCore's own shaders, in the compositor's job
        [dock addSublayer:s];
    }
    r.layer = l, r.bounds = CGRectMake(0, 0, FW, FH);
    [CATransaction commit], [CATransaction flush];
    for (int i = 0; i < count; i++) @autoreleasepool {
        [CATransaction begin], [CATransaction setDisableActions:YES];
        for (int k = 0; k < 9; k++) ((CALayer *)dock.sublayers[k]).position = CGPointMake(38, 34 + k * 51 + i % 3), ((CALayer *)dock.sublayers[k]).opacity = 1 - (i + k) % 4 * .1;
        for (int k = 0; k < 200 + i * 77 % 400; k++) { // more or fewer draws in each; they fill QuartzCore's vertex buffers
            CALayer *s = [CALayer layer];
            s.frame = CGRectMake(20 + k % 40 * 20, 100 + k / 40 * 24 + i, 15, 20), s.backgroundColor = CGColorCreateSRGB(k % 4 / 3., i % 5 / 4., .5, .8), s.cornerRadius = k % 3 * 3, s.name = @"x";
            if (k % 50 == 7) s.shadowOpacity = .7, s.shadowRadius = 4;
            [l addSublayer:s];
        }
        [CATransaction commit], [CATransaction flush];
        [r setDestination:x[i]];
        [r beginFrameAtTime:CACurrentMediaTime() timeStamp:NULL], [r addUpdateRect:r.bounds], [r render], [r endFrame];
        [CATransaction begin], [CATransaction setDisableActions:YES];
        for (CALayer *s in [l.sublayers copy]) if ([s.name isEqual:@"x"]) [s removeFromSuperlayer];
        [CATransaction commit];
    }
    id<MTLCommandBuffer> c = [q commandBuffer];
    [c commit], [c waitUntilCompleted];
    __fp16 *h = malloc(FW * FH * 8);
    for (int i = 0; i < count; i++) {
        [x[i] getBytes:h bytesPerRow:FW * 8 fromRegion:MTLRegionMake2D(0, 0, FW, FH) mipmapLevel:0];
        for (size_t k = 0; k < FW * FH * 4; k++) to[i * (size_t)FW * FH * 4 + (k & ~3ul) + (k % 4 < 3 ? 2 - k % 4 : 3)] = MAX(0, MIN(1, h[k])) * 255 + .5;
    }
    free(h);
}
static double cpu_(int k) { struct timespec t; clock_gettime(k, &t); return t.tv_sec * 1e3 + t.tv_nsec / 1e6; }
#define cpu() cpu_(CLOCK_THREAD_CPUTIME_ID)
#define all() cpu_(CLOCK_PROCESS_CPUTIME_ID)
/* one scene in motion: CPU time of this thread for each picture, without the simulated GPU, which has its own threads */
static void run(id<MTLDevice> d, int n, int rounds) {
    id<MTLCommandQueue> q = [d newCommandQueue];
    MTLTextureDescriptor *t = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm width:W height:H mipmapped:NO];
    t.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, t.storageMode = MTLStorageModeShared;
    CARenderer *r = [CARenderer rendererWithMTLTexture:[d newTextureWithDescriptor:t] options:@{kCARendererMetalCommandQueue : q}];
    [CATransaction begin], [CATransaction setDisableActions:YES];
    CALayer *l = scene(n, 0);
    r.layer = l, r.bounds = CGRectMake(0, 0, W, H);
    [CATransaction commit], [CATransaction flush];
    for (int part = 0; part < 4; part++) {
        const double c0 = cpu(), a0 = all(), w0 = CACurrentMediaTime(); const unsigned long j0 = host_jobs();
        for (int i = 0; i < rounds; i++) @autoreleasepool {
            [CATransaction begin], [CATransaction setDisableActions:YES];
            for (int k = 1; k < 12; k++) ((CALayer *)l.sublayers[k]).position = CGPointMake(k * 43 + 20, 180 + (i * 7 + k * 5) % 60);
            [CATransaction commit], [CATransaction flush];
            [r beginFrameAtTime:CACurrentMediaTime() timeStamp:NULL], [r addUpdateRect:r.bounds], [r render], [r endFrame];
        }
        id<MTLCommandBuffer> c = [q commandBuffer];
        const double c1 = cpu(), a1 = all(), w1 = CACurrentMediaTime();
        [c commit], [c waitUntilCompleted];
        printf("%s, part %d: %.2f ms of CPU (all threads %.2f, clock %.2f) and %.1f jobs per picture\n", names[n], part, (c1 - c0) / rounds, (a1 - a0) / rounds, (w1 - w0) * 1e3 / rounds, (double)(host_jobs() - j0) / rounds);
        sleep(1);
    }
}
/* PANE=x: a pane of glass like the Dock's, 70x480 (or WIDE) at that x, in half floats, on a Mac with "Reduce motion" off and a display of scale 1, as the
 * handheld: only then the glass bends the light at its edge. NSGlassTintAmount comes from the command line. A whole run starts this for itself. */
static double one(id s, SEL c) { return 1; }
static BOOL no(id s, SEL c) { return NO; }
static void dock_pane(id<MTLDevice> d, double x, uint8_t *to) {
    id<MTLCommandQueue> q = [d newCommandQueue];
    MTLTextureDescriptor *t = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA16Float width:FW height:FH mipmapped:NO];
    t.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, t.storageMode = MTLStorageModeShared;
    id<MTLTexture> out = [d newTextureWithDescriptor:t];
    CARenderer *r = [CARenderer rendererWithMTLTexture:out options:@{kCARendererMetalCommandQueue : q}];
    static NSMutableArray *keep;
    if (!keep) [NSApplication sharedApplication], keep = [NSMutableArray new];
    [CATransaction begin], [CATransaction setDisableActions:YES];
    CALayer *root = [CALayer layer];
    root.frame = CGRectMake(0, 0, FW, FH), root.backgroundColor = CGColorCreateSRGB(.2, .35, .5, 1);
    for (int i = 0; i < 21; i++) { // the desktop's picture; the same around the pane, wherever that is
        CALayer *s = [CALayer layer];
        s.frame = CGRectMake(x - 1100 + (i - 10 - (int)(x - 1100) / 64) * 64 + 640, (i + 50 - (int)(x - 1100) / 64) % 5 * 30, 40, 600), s.backgroundColor = CGColorCreateSRGB(.5 + i % 3 / 8., .4 + i % 5 / 12., .3, 1), [root addSublayer:s];
    }
    const NSRect f = NSMakeRect(x, 100, getenv("WIDE") ? atof(getenv("WIDE")) : 70, 480);
    NSWindow *w = [[NSWindow alloc] initWithContentRect:NSMakeRect(0, 0, W, H) styleMask:0 backing:NSBackingStoreBuffered defer:YES];
    NSView *g = [[NSClassFromString(@"NSGlassEffectView") alloc] initWithFrame:f];
    [g setValue:@18 forKey:@"cornerRadius"], [g setValue:[[NSView alloc] initWithFrame:g.bounds] forKey:@"contentView"];
    w.contentView.wantsLayer = YES, [w.contentView addSubview:g], [w.contentView layoutSubtreeIfNeeded], [w displayIfNeeded], [keep addObject:w];
    CALayer *l = g.layer;
    [l removeFromSuperlayer], l.frame = f, [root addSublayer:l];
    r.layer = root, r.bounds = CGRectMake(0, 0, FW, FH);
    [CATransaction commit], [CATransaction flush];
    for (int i = 0; i < 40; i++) [r beginFrameAtTime:CACurrentMediaTime() timeStamp:NULL], [r addUpdateRect:r.bounds], [r render], [r endFrame], usleep(50000); // until the made-to-measure shaders are there
    id<MTLCommandBuffer> c = [q commandBuffer];
    [c commit], [c waitUntilCompleted];
    __fp16 *h = malloc(FW * FH * 8);
    [out getBytes:h bytesPerRow:FW * 8 fromRegion:MTLRegionMake2D(0, 0, FW, FH) mipmapLevel:0];
    for (size_t k = 0; k < FW * FH * 4; k++) to[(k & ~3ul) + (k % 4 < 3 ? 2 - k % 4 : 3)] = MAX(0, MIN(1, h[k])) * 255 + .5;
    free(h);
}
static void save_(const char *folder, NSString *name, uint8_t *p, int w, int h) {
    CGContextRef c = CGBitmapContextCreate(p, w, h, 8, w * 4, CGColorSpaceCreateWithName(kCGColorSpaceSRGB), kCGImageAlphaNoneSkipFirst | kCGBitmapByteOrder32Little);
    NSBitmapImageRep *r = [[NSBitmapImageRep alloc] initWithCGImage:CGBitmapContextCreateImage(c)];
    [[r representationUsingType:NSBitmapImageFileTypePNG properties:@{}] writeToFile:[NSString stringWithFormat:@"%s/%@.png", folder, name] atomically:NO];
}
static void save(const char *folder, NSString *name, uint8_t *p) { save_(folder, name, p, W, H); }
static bool other(int argc, char **argv, NSDictionary *with) {
    NSTask *t = [NSTask new];
    NSMutableDictionary *e = [NSProcessInfo.processInfo.environment mutableCopy];
    [e addEntriesFromDictionary:with], t.environment = e, t.launchPath = @(argv[0]);
    t.arguments = argc > 2 ? @[ @(argv[1]), @(argv[2]), @"-NSGlassTintAmount", @"0.5" ] : @[ @(argv[1]), @"-NSGlassTintAmount", @"0.5" ];
    [t launch], [t waitUntilExit];
    return t.terminationStatus != 0;
}
int main(int argc, char **argv) {
    setvbuf(stdout, NULL, _IOLBF, 0), setenv("MALUM_G77_APP", "1", 1);
    if (getenv("PROG")) setprogname(getenv("PROG")); /* PROG=WindowServer: its way through the plug-in; a few corner pixels are up to 19 off there */
    @autoreleasepool {
        static uint8_t x[W * H * 4], y[W * H * 4];
        if (argc > 2 && !strcmp(argv[1], "-")) {
            id<MTLDevice> d = MTLCreateSystemDefaultDevice();
            printf("%s\n", d ? d.name.UTF8String : "no device");
            for (int n = 0; d && n < 2 * SCENES; n++) draw(d, n / 2, n % 2 * .5, x), save(argv[2], [NSString stringWithFormat:@"%d-%g", n / 2, n % 2 * .5], x);
            return !d;
        }
        NSBundle *b = argc > 1 ? [NSBundle bundleWithPath:@(argv[1])] : nil;
        id ours = [b load] ? [[b.principalClass alloc] initWithAcceleratorPort:host_service()] : nil;
        if (!ours) return printf("no plug-in\n"), 2;
        int bad = 0;
        if (getenv("FRAMES")) {
            const int count = atoi(getenv("FRAMES"));
            if (!getenv("APPLES")) same_answers(MTLCreateSystemDefaultDevice(), ours);
            uint8_t *a = malloc((size_t)count * FW * FH * 4), *b = malloc((size_t)count * FW * FH * 4);
            frames(MTLCreateSystemDefaultDevice(), count, a);
            const int threads = getenv("THREADS") ? atoi(getenv("THREADS")) : 1; // the others draw the same, as a screenshot does beside the display
            uint8_t *more[8] = {b};
            for (int i = 1; i < threads && i < 8; i++) more[i] = malloc((size_t)count * FW * FH * 4);
            uint8_t **all_ = more;
            dispatch_apply(threads, dispatch_get_global_queue(QOS_CLASS_USER_INTERACTIVE, 0), ^(size_t i) { frames(ours, count, all_[i]); });
            for (int i = 1; i < threads; i++) if (memcmp(more[i], b, (size_t)count * FW * FH * 4)) {
                unsigned long n = 0, first = 0;
                for (size_t k = 0; k < (size_t)count * FW * FH * 4; k++) if (abs(more[i][k] - b[k]) > 30 && !n++) first = k;
                if (n) bad++, printf("thread %d: %lu values unlike thread 0's, first in picture %lu WRONG\n", i, n, first / (FW * FH * 4));
            }
            for (int i = 0; i < count; i++) {
                unsigned off = 0, y0 = FH, y1 = 0;
                for (int k = 0; k < FW * FH * 4; k++)
                    if (k % 4 < 3 && abs(a[(size_t)i * FW * FH * 4 + k] - b[(size_t)i * FW * FH * 4 + k]) > 30) off++, y0 = MIN(y0, k / 4 / FW), y1 = MAX(y1, k / 4 / FW);
                if (off && ++bad) printf("picture %d: %u values off by more than 30, rows %u to %u\n", i, off, y0, y1);
                if (argc > 2) save_(argv[2], [NSString stringWithFormat:@"f%d-mac", i], a + (size_t)i * FW * FH * 4, FW, FH), save_(argv[2], [NSString stringWithFormat:@"f%d-ours", i], b + (size_t)i * FW * FH * 4, FW, FH);
            }
            printf("%d of %d pictures wrong, %lu jobs\n", bad, count, host_jobs());
            return bad != 0;
        }
        if (getenv("PANE")) {
            for (Class c in @[ NSWindow.class, NSScreen.class ]) method_setImplementation(class_getInstanceMethod(c, @selector(backingScaleFactor)), (IMP)one);
            method_setImplementation(class_getInstanceMethod(object_getClass(NSWorkspace.sharedWorkspace), @selector(accessibilityDisplayShouldReduceMotion)), (IMP)no);
            same_answers(MTLCreateSystemDefaultDevice(), ours);
            uint8_t *m = malloc(FW * FH * 4), *o = malloc(FW * FH * 4);
            const double at = atof(getenv("PANE"));
            dock_pane(MTLCreateSystemDefaultDevice(), at, m), dock_pane(ours, at, o);
            unsigned n = 0, most = 0, x0 = FW, x1 = 0;
            for (int i = 0; i < FW * FH * 4; i++) {
                const unsigned v = abs(m[i] - o[i]), px = i / 4 % FW;
                if (i % 4 == 3) continue;
                most = MAX(most, v);
                if (v > 4) n++, x0 = MIN(x0, px), x1 = MAX(x1, px);
            }
            printf("the Dock's pane at %g: %lu jobs, %u values off by more than 4, at most %u, in columns %u to %u%s\n", at, host_jobs(), n, most, n ? x0 : 0, x1, n ? "  WRONG" : "");
            if (n && argc > 2 && *argv[2] != '-') save_(argv[2], @"pane-mac", m, FW, FH), save_(argv[2], @"pane-ours", o, FW, FH);
            return n != 0;
        }
        if (getenv("RUN")) { for (int n = 12; n < 14; n++) run(getenv("MAC") ? MTLCreateSystemDefaultDevice() : ours, n, atoi(getenv("RUN"))); return 0; }
        if (!getenv("APPLES")) same_answers(MTLCreateSystemDefaultDevice(), ours);
        for (int n = getenv("FROM") ? atoi(getenv("FROM")) : 0; n < (getenv("TO") ? atoi(getenv("TO")) + 1 : SCENES); n++)
            for (double at = 0; at < 1; at += .5) {
                const unsigned long before = host_jobs();
                draw(MTLCreateSystemDefaultDevice(), n, at, x), draw(ours, n, at, y);
                unsigned most = 0, off = 0, x0 = W, y0 = H, x1 = 0, y1 = 0;
                for (int i = 0; i < W * H; i++)
                    for (int c = 0; c < 3; c++) {
                        const unsigned v = abs(x[i * 4 + c] - y[i * 4 + c]), px = i % W, py = i / W;
                        most = MAX(most, v);
                        if (v > 4) off++, x0 = MIN(x0, px), x1 = MAX(x1, px), y0 = MIN(y0, py), y1 = MAX(y1, py);
                    }
                const unsigned wrong = off ? in_no_mirror(MTLCreateSystemDefaultDevice(), n, at, x, y) : 0;
                /* 26: at 0.5 the middles of its two shapes are middles of pixels. All sides are equally near there, and rounding
                 * decides which way the glass bends: two pixels. */
                /* 28: the blurred pictures have an alpha of a few 255ths, and it is divided out: each GPU's rounding shows, on this Mac's and the
                 * Mali's up to 12. Without the division it is 107. */
                const bool good = (n == 28 ? most <= 15 : wrong <= (n == 26 ? 6 : 0)) && host_jobs() > before;
                bad += !good;
                printf("%s at %.1f: %lu jobs, %u values off by more than 4, at most %u", names[n], at, host_jobs() - before, off, most);
                if (off) printf(", in %u,%u to %u,%u, %u of them also from every mirror", x0, y0, x1, y1, wrong);
                puts(good ? "" : "  WRONG");
                if (argc > 2 && *argv[2] != '-') save(argv[2], [NSString stringWithFormat:@"%d-%g-mac", n, at], x), save(argv[2], [NSString stringWithFormat:@"%d-%g-ours", n, at], y);
            }
        if (!getenv("FROM") && !getenv("TO") && !getenv("APPLES")) { // in programs of their own, which have other settings
            bad += other(argc, argv, @{@"PANE" : @"1100"});
            /* The compositor's own way to draw a border: WindowServer takes it only until Core Animation's shader is ready, so now and then */
            const char *as = getenv("PROG");
            if (as && !strcmp(as, "WindowServer")) bad += other(argc, argv, @{@"FROM" : @"2", @"TO" : @"2", @"MALUM_WS_AIR" : @"0"});
        }
        printf("Core Animation: %s\n", bad ? "FAILED" : "PASSED");
        return bad != 0;
    }
}

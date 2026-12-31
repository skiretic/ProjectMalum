/* SPDX-License-Identifier: MIT */
/* What Core Animation passes with its draws, and what this Mac's GPU makes of them: ca_draws PLUGIN.bundle GROUP [CASE] > text.
 * GROUP: corners, blends, shadows, materials, glass or edges. A case differs from the group's first one in the properties it names. For each draw
 * of the last picture: the names of the two functions, the vertices as they are fetched, and the bytes of each buffer, also
 * read as float and as half. "diff" of two cases shows what a property changes. Without CASE it lists the cases.
 * HALF=1: drawn into half floats, as for a display; SAVE then stores the whole picture as raw half floats.
 * SAVE=FOLDER: the picture as raw BGRA8, 512 x 384, and as PNG; and for each pass the pictures that it reads and draws, with
 * all their levels, as raw rows (the text says size and format).
 * The plug-in only answers Core Animation's questions about the GPU, as in cpu_layers.m; it draws nothing here.
 * Built like cpu_layers.m. */
#define ALONE
#define main layers_main
#include "layers.m"
#undef main
#include <objc/runtime.h>
unsigned cpu_service(void);
enum { RW = 512, RH = 384 };

/* ---- the cases ---- */
typedef void (^Change)(CALayer *root, id thing);
static NSMutableArray *names_, *changes;
static void add(NSString *name, Change c) { [names_ addObject:name], [changes addObject:[c copy]]; }
#define SET(NAME, ...) add(NAME, ^(CALayer *root, id thing) { CALayer *l = thing; (void)l; __VA_ARGS__; })
static CGImageRef noise(void) {
    enum { N = 40 };
    uint32_t *px = malloc(N * N * 4), at = 1;
    for (int k = 0; k < N * N; k++) {
        at = at * 1103515245u + 12345u;
        const uint32_t a = at >> 16 & 255;
        px[k] = a << 24 | (at >> 8 & 255) * a / 255 << 16 | (at >> 20 & 255) * a / 255 << 8 | (at >> 12 & 255) * a / 255;
    }
    return CGBitmapContextCreateImage(CGBitmapContextCreate(px, N, N, 8, N * 4, CGColorSpaceCreateWithName(kCGColorSpaceSRGB), kCGImageAlphaPremultipliedFirst | kCGBitmapByteOrder32Little));
}
static CALayer *group(const char *g, int which) {
    names_ = [NSMutableArray new], changes = [NSMutableArray new];
    CALayer *root = [CALayer layer];
    root.frame = CGRectMake(0, 0, RW, RH), root.backgroundColor = CGColorCreateSRGB(0, 0, 0, 1);
    id thing = nil;
    SET(@"first");
    if (!strcmp(g, "corners")) {
        CALayer *l = thing = [CALayer layer];
        l.frame = CGRectMake(40, 40, 200, 160), l.backgroundColor = grey(1, 1), l.cornerRadius = 40, l.cornerCurve = kCACornerCurveContinuous;
        [root addSublayer:l];
        SET(@"round", l.cornerCurve = kCACornerCurveCircular);
        for (NSNumber *r in @[ @5, @10, @20, @30, @50, @55, @60, @65, @70, @75, @80 ]) SET(([NSString stringWithFormat:@"cornerRadius=%@", r]), l.cornerRadius = r.doubleValue);
        SET(@"width=100", l.frame = CGRectMake(40, 40, 100, 160));
        SET(@"width=130", l.frame = CGRectMake(40, 40, 130, 160));
        SET(@"height=90", l.frame = CGRectMake(40, 40, 200, 90));
        SET(@"x=40.5", l.frame = CGRectMake(40.5, 40, 200, 160));
        SET(@"borderWidth=6", l.borderWidth = 6, l.borderColor = CGColorCreateSRGB(1, 0, 0, 1));
        SET(@"maskedCorners=1", l.maskedCorners = kCALayerMinXMinYCorner);
        SET(@"turned=0.3", l.transform = CATransform3DMakeRotation(.3, 0, 0, 1));
        SET(@"masksToBounds", l.masksToBounds = YES; CALayer *s = [CALayer layer]; s.frame = CGRectMake(100, 0, 100, 160), s.backgroundColor = CGColorCreateSRGB(1, 0, 0, 1); [l addSublayer:s]);
        typedef struct { CGSize at[4]; } Radii;
        SET(@"cornerRadii=40,20,30,10", ((void (*)(id, SEL, Radii))objc_msgSend)(l, @selector(setCornerRadii:), (Radii){{{40, 40}, {20, 20}, {30, 30}, {10, 10}}}));
        SET(@"cornerRadii=100x60,20,30,10", ((void (*)(id, SEL, Radii))objc_msgSend)(l, @selector(setCornerRadii:), (Radii){{{100, 60}, {20, 20}, {30, 30}, {10, 10}}}));
        /* the same as a distance field, filled */
        for (NSNumber *r in @[ @20, @40, @60, @80 ])
            SET(([NSString stringWithFormat:@"field,cornerRadius=%@", r]), [l removeFromSuperlayer];
                CALayer *f = [NSClassFromString(@"CASDFLayer") layer], *s = [NSClassFromString(@"CASDFElementLayer") layer];
                f.frame = CGRectMake(40, 40, 200, 160), s.frame = f.bounds, s.cornerRadius = r.doubleValue, s.cornerCurve = kCACornerCurveContinuous;
                id e = [NSClassFromString(@"CASDFFillEffect") new]; [e setValue:(id)CGColorCreateSRGB(1, 1, 1, 1) forKey:@"color"], [f setValue:e forKey:@"effect"];
                [f addSublayer:s], [root addSublayer:f]);
        for (NSString *c in @[ kCACornerCurveContinuous, kCACornerCurveCircular ])
            for (NSString *r in @[ @"10,20,30,40", @"80,50,70,40" ])
                SET(([NSString stringWithFormat:@"field,%@,cornerRadii=%@", c, r]), [l removeFromSuperlayer];
                    CALayer *f = [NSClassFromString(@"CASDFLayer") layer], *s = [NSClassFromString(@"CASDFElementLayer") layer];
                    f.frame = CGRectMake(40, 40, 200, 160), s.frame = f.bounds, s.cornerCurve = c;
                    NSArray *n = [r componentsSeparatedByString:@","]; Radii at; for (int k = 0; k < 4; k++) at.at[k].width = at.at[k].height = [n[k] doubleValue];
                    ((void (*)(id, SEL, Radii))objc_msgSend)(s, @selector(setCornerRadii:), at);
                    id e = [NSClassFromString(@"CASDFFillEffect") new]; [e setValue:(id)CGColorCreateSRGB(1, 1, 1, 1) forKey:@"color"], [f setValue:e forKey:@"effect"];
                    [f addSublayer:s], [root addSublayer:f]);
    } else if (!strcmp(g, "blends")) {
        /* a small round fill over two colors, with the names that compositingFilter knows */
        CALayer *half = [CALayer layer], *l = thing = [CALayer layer];
        half.frame = CGRectMake(0, 0, 60, RH), half.backgroundColor = CGColorCreateSRGB(.2, .5, .8, 1), root.backgroundColor = CGColorCreateSRGB(.6, .3, .1, 1), [root addSublayer:half];
        l.frame = CGRectMake(40, 40, 40, 40), l.cornerRadius = 20, l.backgroundColor = CGColorCreateSRGB(.5, .4, .3, .5), [root addSublayer:l];
for (NSString *n in [@"multiplyBlendMode screenBlendMode overlayBlendMode darkenBlendMode lightenBlendMode colorDodgeBlendMode colorBurnBlendMode softLightBlendMode hardLightBlendMode differenceBlendMode exclusionBlendMode subtractBlendMode divideBlendMode linearBurnBlendMode linearDodgeBlendMode linearLightBlendMode pinLightBlendMode vividLightBlendMode hueBlendMode saturationBlendMode colorBlendMode luminosityBlendMode normalBlendMode darkerColorBlendMode lighterColorBlendMode lightenSourceOver darkenSourceOver dodgeSourceOver maximum minimum multiply plusL plusD sourceAtop xor" componentsSeparatedByString:@" "]) SET(n, l.compositingFilter = n);
    } else if (!strcmp(g, "shadows")) {
        CALayer *l = thing = [CALayer layer];
        l.frame = CGRectMake(150, 120, 160, 120), l.backgroundColor = grey(1, 1), root.backgroundColor = grey(1, 1);
        l.shadowOpacity = 1, l.shadowRadius = 6, l.shadowOffset = CGSizeZero, l.backgroundColor = NULL, l.contents = (id)ring();
        [root addSublayer:l];
        for (NSNumber *r in @[ @0.5, @1, @1.5, @2, @2.5, @3, @4, @5, @7, @8, @9, @10, @12, @14, @16, @18, @20, @23, @26, @30, @35, @40, @60 ]) SET(([NSString stringWithFormat:@"shadowRadius=%@", r]), l.shadowRadius = r.doubleValue);
        SET(@"shadowOpacity=0.5", l.shadowOpacity = .5);
        SET(@"shadowColor=red", l.shadowColor = CGColorCreateSRGB(1, 0, 0, 1));
        SET(@"shadowOffset=10,4", l.shadowOffset = CGSizeMake(10, 4));
        SET(@"width=80", l.bounds = CGRectMake(0, 0, 80, 120));
        /* from here on Core Animation may draw the shadow itself and hand over the picture */
        SET(@"path=ellipse", l.shadowPath = CGPathCreateWithEllipseInRect(l.bounds, NULL));
        SET(@"path=rectangle", l.shadowPath = CGPathCreateWithRect(CGRectMake(0, 0, 160, 120), NULL));
        SET(@"rounded", l.contents = nil, l.backgroundColor = grey(1, 1), l.cornerRadius = 24);
        /* a picture whose colors and alpha are by chance, for what the passes do with each of them */
        for (NSNumber *r in @[ @1, @3, @6, @10, @14, @20, @40 ]) SET(([NSString stringWithFormat:@"noise,shadowRadius=%@", r]), l.contents = (id)noise(), l.magnificationFilter = kCAFilterNearest, l.shadowRadius = r.doubleValue);
    } else if (!strcmp(g, "materials")) {
        /* a small round material of UIKit's, over a white and a colorful half with noise at the border */
        CALayer *half = [CALayer layer], *some = [CALayer layer];
        half.frame = CGRectMake(RW / 2, 0, RW / 2, RH), half.backgroundColor = grey(1, 1), root.backgroundColor = CGColorCreateSRGB(.2, .35, .1, 1), [root addSublayer:half];
        some.frame = CGRectMake(RW / 2 - 60, 60, 120, 120), some.contents = (id)noise(), some.magnificationFilter = kCAFilterNearest, [root addSublayer:some];
        CALayer *l = thing = material(CGRectMake(RW / 2 - 9, 100, 22, 22), true, 1.8, .1569, .5, .095), *back = l.sublayers[0], *last = l.sublayers[1];
        [root addSublayer:l];
        SET(@"blur alone", [last removeFromSuperlayer], back.backgroundColor = NULL, back.filters = @[ back.filters[1] ]);
        for (NSNumber *r in @[ @2, @5, @10, @20, @40, @100 ])
            SET(([NSString stringWithFormat:@"blur alone, inputRadius=%@", r]), [last removeFromSuperlayer], back.backgroundColor = NULL, [back.filters[1] setValue:r forKey:@"inputRadius"], back.filters = @[ back.filters[1] ]);
        SET(@"not normalized", [last removeFromSuperlayer], back.backgroundColor = NULL, [back.filters[1] setValue:@NO forKey:@"inputNormalizeEdges"], back.filters = @[ back.filters[1] ]);
        SET(@"light", [l removeFromSuperlayer], [root addSublayer:material(l.frame, true, 1.9, .9646, .48, .96)]);
        SET(@"UIKit", [l removeFromSuperlayer], [root addSublayer:material(l.frame, false, 2, .1569, .6, .11)]);
        SET(@"UIKit, light", [l removeFromSuperlayer], [root addSublayer:material(l.frame, false, 2, .9646, .6, .945)]);
        for (NSNumber *z in @[ @8, @14, @30, @48, @90, @200 ])
            SET(([NSString stringWithFormat:@"size=%@", z]), const double d = z.doubleValue; [l removeFromSuperlayer], [root addSublayer:material(CGRectMake(RW / 2 - d / 2 + 2, 100, d, d), true, 1.8, .1569, .5, .095)]);
        SET(@"x=60", l.position = CGPointMake(60, 111));
    } else if (!strcmp(g, "edges")) {
        CALayer *f = [NSClassFromString(@"CASDFLayer") layer], *s = [NSClassFromString(@"CASDFElementLayer") layer];
        f.frame = CGRectMake(40, 40, 300, 200), s.frame = CGRectMake(20, 20, 260, 160), s.cornerRadius = 50, s.cornerCurve = kCACornerCurveCircular;
        id e = thing = [NSClassFromString(@"CASDFKeyFillHighlightEffect") new];
        for (NSString *k in @[ @"key", @"fill" ]) {
            const BOOL key = [k isEqual:@"key"];
            void (^put)(NSString *, id) = ^(NSString *what, id v) { [e setValue:v forKey:[k stringByAppendingString:what]]; };
            put(@"Height", @(key ? 8 : 5)), put(@"Amount", @(key ? .5 : .3)), put(@"Angle", @(key ? M_PI / 4 : 5 * M_PI / 4)), put(@"Spread", @(M_PI / 2));
            put(@"Color", (id)CGColorCreateSRGB(key, 0, !key, 1));
        }
        [f setValue:e forKey:@"effect"], [f addSublayer:s], [root addSublayer:f];
#define VALUE(KEY, V) SET(([NSString stringWithFormat:@"%s=%g", #KEY, (double)(V)]), [thing setValue:@(V) forKey:@#KEY])
        VALUE(keyHeight, 2); VALUE(keyHeight, 4); VALUE(keyHeight, 16); VALUE(keyHeight, 0);
        VALUE(keyAmount, 0); VALUE(keyAmount, .25); VALUE(keyAmount, .75); VALUE(keyAmount, .95);
        VALUE(keyAngle, 0); VALUE(keyAngle, 1.5707963); VALUE(keyAngle, 3);
        VALUE(keySpread, .3); VALUE(keySpread, .8); VALUE(keySpread, 2.5); VALUE(keySpread, 3.1415927);
        VALUE(fillHeight, 0); VALUE(fillHeight, 12); VALUE(fillAmount, 0); VALUE(fillAmount, .8); VALUE(fillAngle, 1); VALUE(fillSpread, .5);
        VALUE(curvature, 0); VALUE(curvature, .5); VALUE(curvature, 1); VALUE(global, 0); VALUE(global, 1);
        VALUE(keyHeightScale, .5); VALUE(keyHeightOffset, 3); VALUE(keySpreadScale, .5); VALUE(keySpreadOffset, .4);
        VALUE(fillHeightScale, .5); VALUE(fillHeightOffset, 3); VALUE(fillSpreadScale, .5); VALUE(fillSpreadOffset, .4);
        VALUE(diffuseHeightScale, 0); VALUE(diffuseHeightScale, 3); VALUE(diffuseAmountScale, 0); VALUE(diffuseAmountScale, .5); VALUE(diffuseSpreadScale, 0); VALUE(diffuseSpreadScale, 2);
        SET(@"keyColor=green", [thing setValue:(id)CGColorCreateSRGB(0, 1, 0, 1) forKey:@"keyColor"]);
        SET(@"keyColor alpha 0.5", [thing setValue:(id)CGColorCreateSRGB(1, 0, 0, .5) forKey:@"keyColor"]);
        SET(@"cornerRadius=0", s.cornerRadius = 0);
        SET(@"cornerRadius=80", s.cornerRadius = 80);
        SET(@"two shapes", s.frame = CGRectMake(20, 20, 140, 110); CALayer *t = [NSClassFromString(@"CASDFElementLayer") layer]; t.frame = CGRectMake(130, 70, 140, 110), t.cornerRadius = 50, [f addSublayer:t]);
        /* any numbers together: CHANGE="keySpread=3 fillSpread=3", COLORS="1,0,0,1 1,1,1,.5" (key, fill), AT="x,y,width,height,radius" of the shape, SCALE=.5, TWO=1 */
        SET(@"changed", for (NSString *c in [@(getenv("CHANGE") ?: "") componentsSeparatedByString:@" "]) {
                NSArray *kv = [c componentsSeparatedByString:@"="];
                if (kv.count == 2) [thing setValue:@([kv[1] doubleValue]) forKey:kv[0]];
            }
            double q[8]; if (getenv("COLORS") && sscanf(getenv("COLORS"), "%lf,%lf,%lf,%lf %lf,%lf,%lf,%lf", q, q + 1, q + 2, q + 3, q + 4, q + 5, q + 6, q + 7) == 8)
                [thing setValue:(id)CGColorCreateSRGB(q[0], q[1], q[2], q[3]) forKey:@"keyColor"], [thing setValue:(id)CGColorCreateSRGB(q[4], q[5], q[6], q[7]) forKey:@"fillColor"];
            if (getenv("AT") && sscanf(getenv("AT"), "%lf,%lf,%lf,%lf,%lf", q, q + 1, q + 2, q + 3, q + 4) == 5) s.frame = CGRectMake(q[0], q[1], q[2], q[3]), s.cornerRadius = q[4];
            if (getenv("TWO")) { s.frame = CGRectMake(20, 20, 140, 110); CALayer *t = [NSClassFromString(@"CASDFElementLayer") layer]; t.frame = CGRectMake(130, 70, 140, 110), t.cornerRadius = 50, [f addSublayer:t]; }
            if (getenv("SCALE")) f.anchorPoint = CGPointZero, f.position = CGPointMake(40, 40), f.transform = CATransform3DMakeScale(atof(getenv("SCALE")), atof(getenv("SCALE")), 1));
        /* every property that the class has, for more cases */
        if (getenv("PROPERTIES")) {
            unsigned n = 0;
            objc_property_t *p = class_copyPropertyList([e class], &n);
            for (unsigned i = 0; i < n; i++) printf("property %s\n", property_getName(p[i]));
        }
    } else if (!strcmp(g, "glass")) {
        /* behind it: a black and a white half, a red line and a green dot */
        CALayer *half = [CALayer layer], *line = [CALayer layer], *dot = [CALayer layer];
        half.frame = CGRectMake(RW / 2, 0, RW / 2, RH), half.backgroundColor = grey(1, 1), [root addSublayer:half];
        line.frame = CGRectMake(0, 190, RW, 4), line.backgroundColor = CGColorCreateSRGB(1, 0, 0, 1), [root addSublayer:line];
        dot.frame = CGRectMake(160, 120, 6, 6), dot.backgroundColor = CGColorCreateSRGB(0, 1, 0, 1), [root addSublayer:dot];
        [NSApplication sharedApplication];
        NSWindow *w = [[NSWindow alloc] initWithContentRect:NSMakeRect(0, 0, RW, RH) styleMask:0 backing:NSBackingStoreBuffered defer:YES];
        NSView *v = thing = [[NSClassFromString(@"NSGlassEffectView") alloc] initWithFrame:NSMakeRect(90, 80, 320, 220)];
        if (!v) return puts("no glass view"), NULL;
        [v setValue:@40 forKey:@"cornerRadius"], [v setValue:[[NSView alloc] initWithFrame:v.bounds] forKey:@"contentView"];
        w.appearance = [NSAppearance appearanceNamed:NSAppearanceNameAqua];
        for (NSNumber *r in @[ @0, @20, @80, @110 ]) SET(([NSString stringWithFormat:@"cornerRadius=%@", r]), [thing setValue:r forKey:@"cornerRadius"]);
        SET(@"width=200", [thing setFrame:NSMakeRect(90, 80, 200, 220)]);
        SET(@"over the corner", [thing setFrame:NSMakeRect(-100, -90, 320, 220)]);
        SET(@"at the edge", [thing setFrame:NSMakeRect(0, 0, 320, 220)]);
        SET(@"height=40", [thing setFrame:NSMakeRect(90, 80, 320, 40)]);
        SET(@"uneven corners"); /* below */
        SET(@"dark", ((NSView *)thing).window.appearance = [NSAppearance appearanceNamed:NSAppearanceNameDarkAqua]);
        SET(@"tintColor=blue", [thing setValue:[NSColor colorWithSRGBRed:0 green:.3 blue:1 alpha:.6] forKey:@"tintColor"]);
        /* the kinds of glass that the system uses itself; 2 looks like the Dock's */
        for (int k = 0; k < 24; k++) SET(([NSString stringWithFormat:@"variant=%d", k]), if ([thing respondsToSelector:@selector(set_variant:)]) ((void (*)(id, SEL, NSInteger))objc_msgSend)(thing, @selector(set_variant:), k));
        SET(@"style=1", [thing setValue:@1 forKey:@"style"]);
        SET(@"behind=grey", half.backgroundColor = grey(.5, 1), root.backgroundColor = grey(.5, 1), line.hidden = dot.hidden = YES);
        SET(@"behind=dot", half.hidden = line.hidden = YES);
        SET(@"behind=line", half.hidden = dot.hidden = YES);
        w.contentView.wantsLayer = YES, [w.contentView addSubview:v];
        if (which >= 0 && which < (int)changes.count) ((Change)changes[which])(root, thing);
        [w.contentView layoutSubtreeIfNeeded], [w displayIfNeeded];
        const CGRect at = NSRectToCGRect(v.frame);
        CALayer *gl = v.layer;
        [gl removeFromSuperlayer], gl.frame = at, [root addSublayer:gl];
        double by[2] = {0, 1}; /* TURNED=.3 or .3,2: the pane isn't parallel to the pixels, and larger */
        if (getenv("TURNED") && sscanf(getenv("TURNED"), "%lf,%lf", by, by + 1)) gl.transform = CATransform3DScale(CATransform3DMakeRotation(by[0], 0, 0, 1), by[1], by[1], 1);
        if (which >= 0 && [names_[which] isEqual:@"uneven corners"]) uneven(gl);
        return root;
    } else
        return NULL;
    if (which >= 0 && which < (int)changes.count) ((Change)changes[which])(root, thing);
    return root;
}

/* ROUND=1: circular corners in every layer, also in those that a glass view makes itself */
static void circular(CALayer *l) {
    l.cornerCurve = kCACornerCurveCircular;
    for (CALayer *k in l.sublayers) circular(k);
}
/* The glass view now and then sets its own radius for all corners again: the four of "uneven corners" once more */
static BOOL uneven_again(CALayer *l) {
    typedef struct { CGSize at[4]; } Radii;
    if ([l isKindOfClass:NSClassFromString(@"CASDFElementLayer")] && [l respondsToSelector:@selector(setCornerRadii:)])
        return ((void (*)(id, SEL, Radii))objc_msgSend)(l, @selector(setCornerRadii:), (Radii){{{26, 26}, {26, 26}, {8, 8}, {26, 26}}}), YES;
    for (CALayer *k in l.sublayers) if (uneven_again(k)) return YES;
    return NO;
}

/* ---- what is recorded: the encoder's calls of the last picture ---- */
static BOOL on;
static const char *folder;
static int pass_number, draw_number;
typedef struct { const void *bytes; id buffer; NSUInteger offset, length; } Bound;
static Bound fragment_[31], vertex_[31];
static uint8_t inline_[62][4096];
static id<MTLTexture> textures_[16];
static id samplers_[16];
static id<MTLRenderPipelineState> state_;
static id<MTLCommandBuffer> now_;
static MTLRenderPassDescriptor *pass_;
static NSMutableArray *copies;
static char name_key, layout_key;
static NSMutableOrderedSet *numbers; /* the pictures in the order in which they are met */
static NSMutableOrderedSet *read_;
static int number(id<MTLTexture> t) { if (![numbers containsObject:t]) [numbers addObject:t]; return (int)[numbers indexOfObject:t]; }
static float half_(const uint8_t *p) { __fp16 v; memcpy(&v, p, 2); return v; }
static void bytes_(const char *what, int i, const uint8_t *p, NSUInteger n) {
    printf("  %s %d, %lu bytes\n", what, i, (unsigned long)n);
    for (NSUInteger k = 0; k < n; k += 8) {
        printf("    %3lu:", (unsigned long)k);
        for (NSUInteger j = 0; j < 8; j++) k + j < n ? printf(" %02x", p[k + j]) : printf("   ");
        printf("  float");
        for (NSUInteger j = 0; j + 4 <= 8 && k + j + 4 <= n; j += 4) { float f; memcpy(&f, p + k + j, 4); printf(" %.7g", f); }
        printf("  half");
        for (NSUInteger j = 0; j + 2 <= 8 && k + j + 2 <= n; j += 2) printf(" %.5g", half_(p + k + j));
        puts("");
    }
}
static const uint8_t *at_(const Bound *b, NSUInteger *n) {
    if (b->bytes) return *n = b->length, b->bytes;
    if (!b->buffer || [b->buffer storageMode] == MTLStorageModePrivate || b->offset >= [b->buffer length]) return NULL;
    return *n = MIN([b->buffer length] - b->offset, 512), (const uint8_t *)[b->buffer contents] + b->offset;
}
/* TABLE=1: at pixels on the edge of white continuous corners, u, v, their steps, the first four floats of fragment buffer 1,
 * and how much of the pixel this Mac's GPU covers: the values of tests/graphics/test_supercircle.c. */
static struct { float at[3][2], uv[3][2], arg[4]; } corners_[256];
static int corner_count;
static void corner_(const uint8_t *uniform, NSUInteger first, NSUInteger count, id<MTLBuffer> indices, NSUInteger offset, BOOL wide, MTLVertexDescriptor *d) {
    for (NSUInteger v = 0; v + 2 < count && corner_count < 256; v += 3, corner_count++) {
        memcpy(corners_[corner_count].arg, uniform, 16);
        for (int c = 0; c < 3; c++) {
            NSUInteger k = first + v + c;
            if (indices) k = wide ? ((uint32_t *)((char *)indices.contents + offset))[k - first] : ((uint16_t *)((char *)indices.contents + offset))[k - first];
            for (int a = 0; a < 2; a++) {
                const Bound *from = &vertex_[d.attributes[a].bufferIndex];
                const uint8_t *p = from->bytes ? from->bytes : (const uint8_t *)[from->buffer contents] + from->offset;
                memcpy(a ? corners_[corner_count].uv[c] : corners_[corner_count].at[c], p + k * d.layouts[d.attributes[a].bufferIndex].stride + d.attributes[a].offset, 8);
            }
        }
    }
}
static void table(const uint8_t *picture) {
    for (int y = 0; y < RH; y++) for (int x = 0; x < RW; x++) {
        const int seen = picture[(y * RW + x) * 4 + 1];
        if (seen < 8 || seen > 247) continue;
        for (int n = 0; n < corner_count; n++) {
            const float (*p)[2] = corners_[n].at, (*q)[2] = corners_[n].uv, px = x + .5f, py = y + .5f;
            const float area = (p[1][0] - p[0][0]) * (p[2][1] - p[0][1]) - (p[2][0] - p[0][0]) * (p[1][1] - p[0][1]);
            if (!area) continue;
            const float b = ((px - p[0][0]) * (p[2][1] - p[0][1]) - (p[2][0] - p[0][0]) * (py - p[0][1])) / area, c = ((p[1][0] - p[0][0]) * (py - p[0][1]) - (px - p[0][0]) * (p[1][1] - p[0][1])) / area;
            if (b < 0 || c < 0 || b + c > 1) continue;
            float at[2], step[2];
            for (int k = 0; k < 2; k++) at[k] = q[0][k] + b * (q[1][k] - q[0][k]) + c * (q[2][k] - q[0][k]);
            step[0] = ((q[1][0] - q[0][0]) * (p[2][1] - p[0][1]) - (q[2][0] - q[0][0]) * (p[1][1] - p[0][1])) / area;
            step[1] = ((p[1][0] - p[0][0]) * (q[2][1] - q[0][1]) - (p[2][0] - p[0][0]) * (q[1][1] - q[0][1])) / area;
            printf("table {%.7gf, %.7gf, %.7gf, %.7gf, {%.7gf, %.7gf, %.7gf, %.7gf}, %.3ff}\n", at[0], at[1], fabsf(step[0]), fabsf(step[1]), corners_[n].arg[0], corners_[n].arg[1], corners_[n].arg[2], corners_[n].arg[3], seen / 255.f);
            break;
        }
    }
}
/* Other bytes for the passes that blur a shadow. EDR=2: that half float in fragment buffer 6. MORE=1: weights of 1/4 after the last one
 * of fragment buffer 1, and places 3 texels of 64 away. ONLY=2: weights of 0 but for the one with that number. */
static void other_bytes(id<MTLRenderCommandEncoder> e) {
    if (!on || !strstr([objc_getAssociatedObject(state_, &name_key) UTF8String] ?: "", "narrow_blur_")) return;
    const char *edr = getenv("EDR"), *more = getenv("MORE"), *only = getenv("ONLY");
    if (edr) {
        const __fp16 v[8] = {atof(edr)};
        [e setFragmentBytes:v length:sizeof(v) atIndex:6];
    }
    NSUInteger n = 0;
    const uint8_t *was = at_(&fragment_[1], &n);
    if ((!more && !only) || !was || n < 80) return;
    struct { float at[8][2]; __fp16 weight[8]; uint8_t rest[192]; } b = {0};
    memcpy(&b, was, MIN(n, sizeof(b)));
    int used = 0;
    while (used < 8 && b.weight[used]) used++;
    for (int i = used; more && i < 8; i++) b.at[i][0] = b.at[i][1] = 3 / 64.f, b.weight[i] = .25;
    for (int i = 0; only && i < 8; i++) if (i != atoi(only)) b.weight[i] = 0;
    [e setFragmentBytes:&b length:sizeof(b) atIndex:1];
}
/* Other numbers or another picture for a pass, before this Mac's GPU draws it: what does each of them do?
 * POKE="glass_background 1/88:f:3 1/208:h:.5 9/0:f:1": for draws whose name has that word, buffer 1, byte 88, a float; a half.
 * READS=FILE: picture 0 comes from FILE: rows of 4 floats, level after level, WIDTHxHEIGHTxLEVELS in SIZE. */
static id<MTLRenderCommandEncoder> enc_;
/* SKIP=WORD: the last picture without the draws whose name has that word */
static BOOL skip_(void) { return on && getenv("SKIP") && [objc_getAssociatedObject(state_, &name_key) containsString:@(getenv("SKIP"))]; }
static void poke_(void) {
    NSArray *w = [@(getenv("POKE") ?: "") componentsSeparatedByString:@" "];
    if (!on || !w.count || ![w[0] length] || ![objc_getAssociatedObject(state_, &name_key) containsString:w[0]]) return;
    for (NSUInteger k = 1; k < w.count; k++) {
        int i, at;
        char kind;
        double v;
        if (sscanf([w[k] UTF8String], "%d/%d:%c:%lf", &i, &at, &kind, &v) != 4) continue;
        Bound *b = &fragment_[i];
        const float f = v;
        const __fp16 h = v;
        const uint8_t c = v;
        uint8_t *to = b->bytes ? (uint8_t *)b->bytes : b->buffer ? (uint8_t *)[b->buffer contents] + b->offset : NULL;
        if (!to) { printf("nothing to change in %d\n", i); continue; }
        kind == 'f' ? memcpy(to + at, &f, 4) : kind == 'h' ? memcpy(to + at, &h, 2) : memcpy(to + at, &c, 1);
        if (b->bytes) { NSData *d = [NSData dataWithBytes:b->bytes length:b->length]; [enc_ setFragmentBytes:d.bytes length:d.length atIndex:i]; }
    }
    if (getenv("READS")) {
        static NSMutableDictionary *known;
        if (!known) known = [NSMutableDictionary new];
        NSString *file = @(getenv("READS"));
        id<MTLTexture> t = known[file];
        int tw = 64, th = 64, levels = 2;
        sscanf(getenv("SIZE") ?: "", "%dx%dx%d", &tw, &th, &levels);
        if (!t) {
            MTLTextureDescriptor *d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA32Float width:tw height:th mipmapped:levels > 1];
            d.mipmapLevelCount = levels, d.storageMode = MTLStorageModeShared, d.pixelFormat = MTLPixelFormatRGBA16Float;
            t = [[enc_ device] newTextureWithDescriptor:d];
            const float *f = [NSData dataWithContentsOfFile:@(getenv("READS"))].bytes;
            for (int l = 0; l < levels; l++) {
                const int w_ = MAX(1, tw >> l), h_ = MAX(1, th >> l);
                __fp16 *h = malloc(w_ * h_ * 8);
                for (int n = 0; n < w_ * h_ * 4; n++) h[n] = *f++;
                [t replaceRegion:MTLRegionMake2D(0, 0, w_, h_) mipmapLevel:l withBytes:h bytesPerRow:w_ * 8], free(h);
            }
            known[file] = t;
        }
        [enc_ setFragmentTexture:t atIndex:3];
    }
}
static void drawn(NSUInteger type, NSUInteger first, NSUInteger count, id<MTLBuffer> indices, NSUInteger offset, BOOL wide) {
    if (!on) return;
    printf("pass %d draw %d: %s, primitive %lu, %lu vertices\n", pass_number, draw_number++, [objc_getAssociatedObject(state_, &name_key) UTF8String] ?: "?", (unsigned long)type, (unsigned long)count);
    MTLVertexDescriptor *d = objc_getAssociatedObject(state_, &layout_key);
    for (NSUInteger v = 0; v < MIN(count, 12); v++) {
        NSUInteger k = first + v;
        if (indices) k = wide ? ((uint32_t *)((char *)indices.contents + offset))[v] : ((uint16_t *)((char *)indices.contents + offset))[v];
        printf("  vertex %lu:", (unsigned long)k);
        for (int a = 0; a < 8; a++) {
            const NSUInteger f = d.attributes[a].format, b = d.attributes[a].bufferIndex;
            if (!f || b >= 31) continue;
            NSUInteger n = 0;
            const Bound *from = &vertex_[b];
            const uint8_t *p = from->bytes ? from->bytes : from->buffer ? (const uint8_t *)[from->buffer contents] + from->offset : NULL;
            if (!p) continue;
            p += k * d.layouts[b].stride + d.attributes[a].offset, (void)n;
            printf(" [%d]", a);
            if (f >= 28 && f <= 31) for (NSUInteger c = 0; c < f - 27; c++) { float x; memcpy(&x, p + 4 * c, 4); printf(" %.7g", x); }
            else if (f >= 25 && f <= 27) for (NSUInteger c = 0; c < f - 23; c++) printf(" %.5g", half_(p + 2 * c));
            else printf(" format %lu: %02x %02x %02x %02x", (unsigned long)f, p[0], p[1], p[2], p[3]);
        }
        puts("");
    }
    for (int i = 0; i < 16; i++) if (textures_[i]) printf("  fragment texture %d: picture %d, %lu x %lu, %lu levels, format %lu%s\n", i, number(textures_[i]), (unsigned long)textures_[i].width, (unsigned long)textures_[i].height, (unsigned long)textures_[i].mipmapLevelCount, (unsigned long)textures_[i].pixelFormat, textures_[i].parentTexture ? ", a view" : "");
    if (getenv("SAMPLERS")) for (int i = 0; i < 16; i++) if (samplers_[i]) printf("  sampler %d: %s\n", i, [objc_getAssociatedObject(samplers_[i], &name_key) UTF8String] ?: "?");
    for (int i = 0; i < 31; i++) {
        NSUInteger n = 0;
        const uint8_t *p = at_(&vertex_[i], &n);
        BOOL holds_vertices = NO;
        for (int a = 0; a < 8; a++) holds_vertices |= d.attributes[a].format && d.attributes[a].bufferIndex == i;
        if (p && !holds_vertices) bytes_("vertex buffer", i, p, MIN(n, 128));
    }
    for (int i = 0; i < 31; i++) {
        NSUInteger n = 0;
        const uint8_t *p = at_(&fragment_[i], &n);
        if (p) bytes_("fragment buffer", i, p, i == 1 ? MIN(n, getenv("MORE") ? 512 : 272) : MIN(n, 128)); /* the next draw's come after that */
        if (p && i == 1 && getenv("TABLE") && [objc_getAssociatedObject(state_, &name_key) hasSuffix:@"_Isup"]) corner_(p, first, count, indices, offset, wide, d);
    }
}
/* the original of a method, and ours in its place */
#define TAKE(CLASS, SELECTOR, RETURNS, ARGUMENTS, ...)                                                                    \
    {                                                                                                                          \
        const SEL s = sel_registerName(SELECTOR);                                                                              \
        Method m = class_getInstanceMethod(CLASS, s);                                                                          \
        if (m) {                                                                                                               \
            RETURNS (*own) ARGUMENTS = (void *)method_getImplementation(m);                                                    \
            __VA_ARGS__                                                                                                        \
        }                                                                                                                      \
    }
#define WITH(...) class_replaceMethod(c, s, imp_implementationWithBlock(__VA_ARGS__), method_getTypeEncoding(m));
static void keep_(Bound *b, uint8_t *room, const void *p, NSUInteger n) { memcpy(room, p, MIN(n, 4096)), *b = (Bound){room, nil, 0, MIN(n, 4096)}; }
static void copy_(id<MTLBlitCommandEncoder> e, id<MTLTexture> t, NSString *what) {
    if (!t || t.storageMode == MTLStorageModeMemoryless || t.textureType != MTLTextureType2D || t.framebufferOnly) return;
    const NSUInteger f = t.pixelFormat, bytes = f == 115 ? 8 : f == 80 || f == 81 || f == 70 || f == 71 || f == 90 || f == 94 || f == 65 ? 4 : f == 30 || f == 25 ? 2 : f == 10 || f == 1 ? 1 : 0;
    if (!bytes) return;
    for (NSUInteger l = 0; l < t.mipmapLevelCount; l++) {
        const NSUInteger w = MAX(1, t.width >> l), h = MAX(1, t.height >> l);
        id<MTLBuffer> b = [t.device newBufferWithLength:w * h * bytes options:MTLResourceStorageModeShared];
        [e copyFromTexture:t sourceSlice:0 sourceLevel:l sourceOrigin:MTLOriginMake(0, 0, 0) sourceSize:MTLSizeMake(w, h, 1) toBuffer:b destinationOffset:0 destinationBytesPerRow:w * bytes destinationBytesPerImage:w * h * bytes];
        [copies addObject:@[ b, [NSString stringWithFormat:@"%@-level%lu-%lux%lu-format%lu.raw", what, (unsigned long)l, (unsigned long)w, (unsigned long)h, (unsigned long)f] ]];
    }
}
static void take(id<MTLDevice> d) {
    MTLTextureDescriptor *t = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:80 width:16 height:16 mipmapped:NO];
    t.usage = MTLTextureUsageRenderTarget;
    MTLRenderPassDescriptor *p = [MTLRenderPassDescriptor renderPassDescriptor];
    p.colorAttachments[0].texture = [d newTextureWithDescriptor:t];
    id<MTLCommandBuffer> b = [[d newCommandQueue] commandBuffer];
    Class buffer = object_getClass(b);
    id<MTLRenderCommandEncoder> e = [b renderCommandEncoderWithDescriptor:p];
    Class c = object_getClass(e);
    [e endEncoding];
    TAKE(c, "setRenderPipelineState:", void, (id, SEL, id), WITH(^(id o, id x) { state_ = x, own(o, s, x); }))
    TAKE(c, "setFragmentBytes:length:atIndex:", void, (id, SEL, const void *, NSUInteger, NSUInteger), WITH(^(id o, const void *x, NSUInteger n, NSUInteger i) { keep_(&fragment_[i], inline_[i], x, n), own(o, s, x, n, i); }))
    TAKE(c, "setVertexBytes:length:atIndex:", void, (id, SEL, const void *, NSUInteger, NSUInteger), WITH(^(id o, const void *x, NSUInteger n, NSUInteger i) { keep_(&vertex_[i], inline_[31 + i], x, n), own(o, s, x, n, i); }))
    TAKE(c, "setFragmentBuffer:offset:atIndex:", void, (id, SEL, id, NSUInteger, NSUInteger), WITH(^(id o, id x, NSUInteger n, NSUInteger i) { fragment_[i] = (Bound){NULL, x, n, 0}, own(o, s, x, n, i); }))
    TAKE(c, "setVertexBuffer:offset:atIndex:", void, (id, SEL, id, NSUInteger, NSUInteger), WITH(^(id o, id x, NSUInteger n, NSUInteger i) { vertex_[i] = (Bound){NULL, x, n, 0}, own(o, s, x, n, i); }))
    TAKE(c, "setFragmentBufferOffset:atIndex:", void, (id, SEL, NSUInteger, NSUInteger), WITH(^(id o, NSUInteger n, NSUInteger i) { fragment_[i].offset = n, own(o, s, n, i); }))
    TAKE(c, "setVertexBufferOffset:atIndex:", void, (id, SEL, NSUInteger, NSUInteger), WITH(^(id o, NSUInteger n, NSUInteger i) { vertex_[i].offset = n, own(o, s, n, i); }))
    TAKE(c, "setFragmentBuffers:offsets:withRange:", void, (id, SEL, const id *, const NSUInteger *, NSRange), WITH(^(id o, const id *x, const NSUInteger *n, NSRange r) { for (NSUInteger k = 0; k < r.length; k++) fragment_[r.location + k] = (Bound){NULL, x[k], n[k], 0}; own(o, s, x, n, r); }))
    TAKE(c, "setVertexBuffers:offsets:withRange:", void, (id, SEL, const id *, const NSUInteger *, NSRange), WITH(^(id o, const id *x, const NSUInteger *n, NSRange r) { for (NSUInteger k = 0; k < r.length; k++) vertex_[r.location + k] = (Bound){NULL, x[k], n[k], 0}; own(o, s, x, n, r); }))
    TAKE(c, "setFragmentSamplerState:atIndex:", void, (id, SEL, id, NSUInteger), WITH(^(id o, id x, NSUInteger i) { if (i < 16) samplers_[i] = x; own(o, s, x, i); }))
    TAKE(c, "setFragmentSamplerState:lodMinClamp:lodMaxClamp:atIndex:", void, (id, SEL, id, float, float, NSUInteger), WITH(^(id o, id x, float low, float high, NSUInteger i) { if (i < 16) samplers_[i] = x; if (on) printf("sampler %d with levels %g to %g\n", (int)i, low, high); own(o, s, x, low, high, i); }))
    TAKE(c, "setFragmentSamplerStates:withRange:", void, (id, SEL, const id *, NSRange), WITH(^(id o, const id *x, NSRange r) { for (NSUInteger k = 0; k < r.length; k++) if (r.location + k < 16) samplers_[r.location + k] = x[k]; own(o, s, x, r); }))
    TAKE(c, "setFragmentTexture:atIndex:", void, (id, SEL, id, NSUInteger), WITH(^(id o, id x, NSUInteger i) { if (i < 16) textures_[i] = x; if (on && x) [read_ addObject:x]; own(o, s, x, i); }))
    TAKE(c, "setFragmentTextures:withRange:", void, (id, SEL, const id *, NSRange), WITH(^(id o, const id *x, NSRange r) { for (NSUInteger k = 0; k < r.length; k++) { if (r.location + k < 16) textures_[r.location + k] = x[k]; if (on && x[k]) [read_ addObject:x[k]]; } own(o, s, x, r); }))
    TAKE(c, "drawPrimitives:vertexStart:vertexCount:", void, (id, SEL, NSUInteger, NSUInteger, NSUInteger), WITH(^(id o, NSUInteger y, NSUInteger f, NSUInteger n) { if (skip_()) return; other_bytes(o), enc_ = o, poke_(), drawn(y, f, n, nil, 0, NO), own(o, s, y, f, n); }))
    TAKE(c, "drawPrimitives:vertexStart:vertexCount:instanceCount:", void, (id, SEL, NSUInteger, NSUInteger, NSUInteger, NSUInteger), WITH(^(id o, NSUInteger y, NSUInteger f, NSUInteger n, NSUInteger k) { if (skip_()) return; other_bytes(o), enc_ = o, poke_(), drawn(y, f, n, nil, 0, NO), own(o, s, y, f, n, k); }))
    TAKE(c, "drawIndexedPrimitives:indexCount:indexType:indexBuffer:indexBufferOffset:", void, (id, SEL, NSUInteger, NSUInteger, NSUInteger, id, NSUInteger), WITH(^(id o, NSUInteger y, NSUInteger n, NSUInteger w, id x, NSUInteger f) { if (skip_()) return; other_bytes(o), enc_ = o, poke_(), drawn(y, 0, n, x, f, w == 1), own(o, s, y, n, w, x, f); }))
    TAKE(c, "drawIndexedPrimitives:indexCount:indexType:indexBuffer:indexBufferOffset:instanceCount:", void, (id, SEL, NSUInteger, NSUInteger, NSUInteger, id, NSUInteger, NSUInteger), WITH(^(id o, NSUInteger y, NSUInteger n, NSUInteger w, id x, NSUInteger f, NSUInteger k) { if (skip_()) return; other_bytes(o), enc_ = o, poke_(), drawn(y, 0, n, x, f, w == 1), own(o, s, y, n, w, x, f, k); }))
    TAKE(c, "endEncoding", void, (id, SEL), WITH(^(id o) {
        own(o, s);
        if (!on || !folder || !now_) return;
        id<MTLBlitCommandEncoder> q = [now_ blitCommandEncoder];
        for (id<MTLTexture> x in read_) copy_(q, x, [NSString stringWithFormat:@"pass%d-read-picture%d", pass_number, number(x)]);
        for (int i = 0; i < 8; i++) if (pass_.colorAttachments[i].texture) copy_(q, pass_.colorAttachments[i].texture, [NSString stringWithFormat:@"pass%d-drawn-picture%d", pass_number, number(pass_.colorAttachments[i].texture)]);
        [q endEncoding];
    }))
    c = buffer;
    TAKE(c, "renderCommandEncoderWithDescriptor:", id, (id, SEL, id), WITH(^id(id o, MTLRenderPassDescriptor *x) {
        now_ = o, pass_ = [x copy], memset(fragment_, 0, sizeof(fragment_)), memset(vertex_, 0, sizeof(vertex_)), memset(textures_, 0, sizeof(textures_)), [read_ removeAllObjects];
        if (on) {
            pass_number++, draw_number = 0;
            for (int i = 0; i < 8; i++) if (x.colorAttachments[i].texture) printf("pass %d draws into picture %d, %lu x %lu, level %lu, format %lu\n", pass_number, number(x.colorAttachments[i].texture), (unsigned long)x.colorAttachments[i].texture.width, (unsigned long)x.colorAttachments[i].texture.height, (unsigned long)x.colorAttachments[i].level, (unsigned long)x.colorAttachments[i].texture.pixelFormat);
        }
        return own(o, s, x);
    }))
    c = object_getClass(d);
    void (^note)(id, MTLRenderPipelineDescriptor *) = ^(id p_, MTLRenderPipelineDescriptor *x) {
        if (!p_) return;
        objc_setAssociatedObject(p_, &name_key, [NSString stringWithFormat:@"%@ and %@", x.vertexFunction.name, x.fragmentFunction.name], OBJC_ASSOCIATION_RETAIN);
        objc_setAssociatedObject(p_, &layout_key, [x.vertexDescriptor copy], OBJC_ASSOCIATION_RETAIN);
    };
    note = [note copy];
    TAKE(c, "newSamplerStateWithDescriptor:", id, (id, SEL, id), WITH(^id(id o, MTLSamplerDescriptor *x) {
        id m = own(o, s, x);
        if (m) objc_setAssociatedObject(m, &name_key, [NSString stringWithFormat:@"filters %d %d, levels %d from %g to %g, address %d %d, normalized %d", (int)x.minFilter, (int)x.magFilter, (int)x.mipFilter, x.lodMinClamp, x.lodMaxClamp, (int)x.sAddressMode, (int)x.tAddressMode, x.normalizedCoordinates], OBJC_ASSOCIATION_RETAIN);
        return m;
    }))
    TAKE(c, "newRenderPipelineStateWithDescriptor:error:", id, (id, SEL, id, NSError **), WITH(^id(id o, id x, NSError **r) { id p_ = own(o, s, x, r); note(p_, x); return p_; }))
    TAKE(c, "newRenderPipelineStateWithDescriptor:options:reflection:error:", id, (id, SEL, id, NSUInteger, id *, NSError **), WITH(^id(id o, id x, NSUInteger n, id *f, NSError **r) { id p_ = own(o, s, x, n, f, r); note(p_, x); return p_; }))
    TAKE(c, "newRenderPipelineStateWithDescriptor:completionHandler:", void, (id, SEL, id, id), WITH(^(id o, id x, void (^done)(id, NSError *)) { MTLRenderPipelineDescriptor *y = [x copy]; own(o, s, x, [^(id p_, NSError *r) { note(p_, y), done(p_, r); } copy]); }))
    TAKE(c, "newRenderPipelineStateWithDescriptor:options:completionHandler:", void, (id, SEL, id, NSUInteger, id), WITH(^(id o, id x, NSUInteger n, void (^done)(id, id, NSError *)) { MTLRenderPipelineDescriptor *y = [x copy]; own(o, s, x, n, [^(id p_, id f, NSError *r) { note(p_, y), done(p_, f, r); } copy]); }))
}

/* MASK=7: the draws of a pane write only these channels (MTLColorWriteMask). BLEND="1 1": with these factors for source and target
 * (MTLBlendFactor) instead of "over". For both GPUs, as no layer is known to ask for it. */
static id other_blend_(MTLRenderPipelineDescriptor *x) {
    if (![x.fragmentFunction.name hasPrefix:@"glass_background"]) return x;
    x = [x copy];
    int s = 0, d = 0;
    if (getenv("MASK")) x.colorAttachments[0].writeMask = atoi(getenv("MASK"));
    if (getenv("BLEND") && sscanf(getenv("BLEND"), "%d %d", &s, &d) == 2) {
        MTLRenderPipelineColorAttachmentDescriptor *c = x.colorAttachments[0];
        c.blendingEnabled = YES, c.sourceRGBBlendFactor = c.sourceAlphaBlendFactor = s, c.destinationRGBBlendFactor = c.destinationAlphaBlendFactor = d;
    }
    return x;
}
static void other_blends(id<MTLDevice> device) {
    if (!getenv("MASK") && !getenv("BLEND")) return;
    Class c = object_getClass(device);
    TAKE(c, "newRenderPipelineStateWithDescriptor:error:", id, (id, SEL, id, NSError **), WITH(^id(id o, id x, NSError **r) { return own(o, s, other_blend_(x), r); }))
    TAKE(c, "newRenderPipelineStateWithDescriptor:options:reflection:error:", id, (id, SEL, id, NSUInteger, id *, NSError **), WITH(^id(id o, id x, NSUInteger n, id *f, NSError **r) { return own(o, s, other_blend_(x), n, f, r); }))
    TAKE(c, "newRenderPipelineStateWithDescriptor:completionHandler:", void, (id, SEL, id, id), WITH(^(id o, id x, id done) { own(o, s, other_blend_(x), done); }))
    TAKE(c, "newRenderPipelineStateWithDescriptor:options:completionHandler:", void, (id, SEL, id, NSUInteger, id), WITH(^(id o, id x, NSUInteger n, id done) { own(o, s, other_blend_(x), n, done); }))
}

#ifndef PARTS_ONLY /* corner_shape.m */
int main(int argc, char **argv) {
    @autoreleasepool {
        if (argc < 3) return puts("ca_draws PLUGIN.bundle corners|blends|shadows|materials|edges|glass [CASE]"), 2;
        setprogname("WindowServer");
        if (getenv("BENDS")) { /* BENDS=1: a display of scale 1 and "Reduce motion" off, as in dock_pane: only then glass bends the light at its edge */
            for (Class c in @[ NSWindow.class, NSScreen.class ]) method_setImplementation(class_getInstanceMethod(c, @selector(backingScaleFactor)), (IMP)one);
            [NSApplication sharedApplication];
            method_setImplementation(class_getInstanceMethod(object_getClass(NSWorkspace.sharedWorkspace), @selector(accessibilityDisplayShouldReduceMotion)), (IMP)no);
        }
        /* TINT=.5: the setting for tinted glass. With it glass is blurred twice, and both are seen */
        if (getenv("TINT")) [NSUserDefaults.standardUserDefaults setVolatileDomain:@{@"NSGlassTintAmount" : @(atof(getenv("TINT")))} forName:NSArgumentDomain];
        NSBundle *b = [NSBundle bundleWithPath:@(argv[1])];
        id<MTLDevice> mac = MTLCreateSystemDefaultDevice(), ours = [b load] ? [[b.principalClass alloc] initWithAcceleratorPort:cpu_service()] : nil;
        if (!ours || !mac) return puts("no plug-in"), 2;
        same_answers(mac, ours), copies = [NSMutableArray new], read_ = [NSMutableOrderedSet new], numbers = [NSMutableOrderedSet new], folder = getenv("SAVE"), other_blends(mac), other_blends(ours), take(mac);
        [CATransaction begin], [CATransaction setDisableActions:YES];
        int which = -1;
        if (!group(argv[2], -1)) return 2;
        for (NSUInteger i = 0; i < names_.count; i++) {
            if (argc < 4) puts([names_[i] UTF8String]);
            else if ([names_[i] isEqual:@(argv[3])]) which = (int)i;
        }
        [CATransaction commit];
        if (argc < 4) return 0;
        if (which < 0) return puts("no such case"), 2;
        if (getenv("OURS")) mac = ours; /* OURS=1: the plug-in draws, nothing is recorded; for a comparison */
        id<MTLCommandQueue> q = [mac newCommandQueue];
        MTLTextureDescriptor *t = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:getenv("HALF") ? MTLPixelFormatRGBA16Float : MTLPixelFormatBGRA8Unorm width:RW height:RH mipmapped:NO]; /* HALF=1: exact colors */
        t.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, t.storageMode = MTLStorageModeShared;
        id<MTLTexture> x = [mac newTextureWithDescriptor:t];
        CARenderer *r = [CARenderer rendererWithMTLTexture:x options:@{kCARendererMetalCommandQueue : q}];
        [CATransaction begin], [CATransaction setDisableActions:YES];
        CALayer *root = group(argv[2], which);
        r.layer = root, r.bounds = CGRectMake(0, 0, RW, RH);
        [CATransaction commit], [CATransaction flush];
        CGColorRef behind = CGColorRetain(root.backgroundColor);
        const int last = getenv("STILL") ? 11 : 5; /* STILL=1: later, when the shape comes from a picture of its own */
        for (int i = 0; i <= last; i++) @autoreleasepool {
            on = i == last; /* by then the specialized shaders are there */
            [r beginFrameAtTime:CACurrentMediaTime() timeStamp:NULL], [r addUpdateRect:r.bounds], [r render], [r endFrame];
            id<MTLCommandBuffer> c = [q commandBuffer];
            [c commit], [c waitUntilCompleted];
            on = NO;
            usleep(100000);
            [CATransaction begin], [CATransaction setDisableActions:YES]; /* otherwise shadows and glass keep what they drew before */
            root.backgroundColor = i % 2 ? behind : CGColorCreateSRGB(.2, .35, .6, 1);
            if (i % 2) for (CALayer *l in root.sublayers) l.shadowRadius += .001;
            else if (i) for (CALayer *l in root.sublayers) l.shadowRadius -= .001;
            if (i == last - 1) root.backgroundColor = behind;
            if (getenv("ROUND")) circular(root);
            if (!strcmp(argv[2], "glass") && [names_[which] isEqual:@"uneven corners"]) uneven_again(root);
            [CATransaction commit], [CATransaction flush];
        }
        /* SWEEP=FILE: many of these in one go, a line "FILE for READS|POKE" each; the pictures follow each other in FILE.out, half floats */
        if (getenv("SWEEP")) {
            NSArray *lines = [[NSString stringWithContentsOfFile:@(getenv("SWEEP")) encoding:4 error:nil] componentsSeparatedByString:@"\n"];
            FILE *f = fopen([[@(getenv("SWEEP")) stringByAppendingString:@".out"] UTF8String], "wb");
            static uint8_t p[RW * RH * 8];
            int k = 0;
            for (NSString *l in lines) @autoreleasepool {
                NSArray *w = [l componentsSeparatedByString:@"|"];
                if (w.count != 2) continue;
                [w[0] length] ? setenv("READS", [w[0] UTF8String], 1) : unsetenv("READS"), setenv("POKE", [w[1] UTF8String], 1);
                [CATransaction begin], [CATransaction setDisableActions:YES];
                /* after six pictures the shape comes from a picture of its own, and another function draws the pane: STILL=1 */
                if (!getenv("STILL") && k % 4 == 0) root = group(argv[2], which), r.layer = root;
                for (CALayer *s_ in root.sublayers) s_.shadowRadius += k % 2 ? .001 : -.001;
                static CALayer *all; /* a hardly visible change everywhere, so that everything is drawn again */
                if (all.superlayer != root) all = [CALayer layer], all.frame = root.bounds, [root insertSublayer:all atIndex:0];
                all.backgroundColor = CGColorCreateSRGB(k % 2 ? 1 : 0, 0, 0, 1e-6);
                k++;
                [CATransaction commit], [CATransaction flush];
                on = YES;
                [r beginFrameAtTime:CACurrentMediaTime() timeStamp:NULL], [r addUpdateRect:r.bounds], [r render], [r endFrame];
                on = NO;
                id<MTLCommandBuffer> c = [q commandBuffer];
                [c commit], [c waitUntilCompleted];
                [x getBytes:p bytesPerRow:RW * 8 fromRegion:MTLRegionMake2D(0, 0, RW, RH) mipmapLevel:0], fwrite(p, sizeof(p), 1, f);
            }
            fclose(f);
            return 0;
        }
        if (getenv("TABLE")) {
            static uint8_t p[RW * RH * 4];
            [x getBytes:p bytesPerRow:RW * 4 fromRegion:MTLRegionMake2D(0, 0, RW, RH) mipmapLevel:0], table(p);
        }
        if (folder && getenv("HALF")) {
            static uint8_t p[RW * RH * 8];
            [x getBytes:p bytesPerRow:RW * 8 fromRegion:MTLRegionMake2D(0, 0, RW, RH) mipmapLevel:0];
            NSString *at = [NSString stringWithFormat:@"%s/%s-%@", folder, argv[2], [@(argv[3]) stringByReplacingOccurrencesOfString:@" " withString:@"_"]];
            [[NSFileManager defaultManager] createDirectoryAtPath:at withIntermediateDirectories:YES attributes:nil error:nil];
            [[NSData dataWithBytes:p length:sizeof(p)] writeToFile:[at stringByAppendingString:@"/picture-512x384-format115.raw"] atomically:NO];
            for (NSArray *c in copies) [[NSData dataWithBytes:[c[0] contents] length:[c[0] length]] writeToFile:[at stringByAppendingFormat:@"/%@", c[1]] atomically:NO];
        } else if (folder) {
            static uint8_t p[RW * RH * 4];
            if (!getenv("HALF")) [x getBytes:p bytesPerRow:RW * 4 fromRegion:MTLRegionMake2D(0, 0, RW, RH) mipmapLevel:0];
            NSString *at = [NSString stringWithFormat:@"%s/%s-%@", folder, argv[2], [@(argv[3]) stringByReplacingOccurrencesOfString:@" " withString:@"_"]];
            [[NSFileManager defaultManager] createDirectoryAtPath:at withIntermediateDirectories:YES attributes:nil error:nil];
            [[NSData dataWithBytes:p length:sizeof(p)] writeToFile:[at stringByAppendingString:@"/picture-512x384-format80.raw"] atomically:NO];
            save_(at.UTF8String, @"picture", p, RW, RH);
            for (NSArray *c in copies) [[NSData dataWithBytes:[c[0] contents] length:[c[0] length]] writeToFile:[at stringByAppendingFormat:@"/%@", c[1]] atomically:NO];
        }
        return pass_number == 0;
    }
}
#endif

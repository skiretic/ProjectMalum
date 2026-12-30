// SPDX-License-Identifier: MIT
// presented-device [PICTURES [REFRESHES]]: does a program learn when its pictures were on the screen? A small window with a CAMetalLayer
// shows PICTURES (default 180) pictures, each for at least REFRESHES (default 1) refreshes, and compares the presentedTime of its
// drawables with the display's own refresh. Time 0: never shown, as the first ones are while the window comes up. Exit code 0: after
// those at most one in 20 has none; the times grow and lie between call and notice; the distances are whole refreshes, REFRESHES or more.
#import <AppKit/AppKit.h>
#import <Metal/Metal.h>
#import <QuartzCore/QuartzCore.h>
#include <math.h>

enum { Most = 6000 };
static struct { double called, shown, told; bool notice; } pictures[Most];

static int by_size(const void *a, const void *b) {
    const double x = *(const double *)a, y = *(const double *)b;
    return x < y ? -1 : x > y;
}

int main(int argc, char **argv) {
    @autoreleasepool {
        const int count = argc > 1 ? atoi(argv[1]) : 180, hold = argc > 2 ? atoi(argv[2]) : 1;
        if (count < 10 || count > Most || hold < 1 || hold > 10) return 2;
        [NSApplication sharedApplication];
        [NSApp setActivationPolicy:NSApplicationActivationPolicyAccessory];
        NSWindow *window = [[NSWindow alloc] initWithContentRect:NSMakeRect(80, 80, 240, 160) styleMask:NSWindowStyleMaskBorderless
                                                         backing:NSBackingStoreBuffered defer:NO];
        window.level = NSFloatingWindowLevel;
        id<MTLDevice> device = MTLCreateSystemDefaultDevice();
        CAMetalLayer *layer = [CAMetalLayer layer];
        if (!device || !window.screen) { puts("presented: no GPU or no screen"); return 2; }
        layer.device = device, layer.drawableSize = CGSizeMake(240, 160);
        window.contentView.wantsLayer = YES;
        window.contentView.layer = layer;
        [window orderFrontRegardless];
        const double refresh = window.screen.minimumRefreshInterval;
        id<MTLCommandQueue> queue = [device newCommandQueue];
        printf("%s, %.0fx%.0f, a refresh is %.3f ms\n", device.name.UTF8String, window.screen.frame.size.width, window.screen.frame.size.height, refresh * 1e3);
        [NSRunLoop.mainRunLoop runUntilDate:[NSDate dateWithTimeIntervalSinceNow:0.5]];
        for (int i = 0; i < count; i++) {
            @autoreleasepool {
                id<CAMetalDrawable> drawable = [layer nextDrawable];
                if (!drawable) { printf("presented: no drawable for picture %d\n", i); return 1; }
                [drawable addPresentedHandler:^(id<MTLDrawable> d) {
                    @synchronized (layer) { pictures[i].told = CACurrentMediaTime(), pictures[i].shown = d.presentedTime, pictures[i].notice = true; }
                }];
                MTLRenderPassDescriptor *pass = [MTLRenderPassDescriptor renderPassDescriptor];
                pass.colorAttachments[0].texture = drawable.texture;
                pass.colorAttachments[0].loadAction = MTLLoadActionClear, pass.colorAttachments[0].storeAction = MTLStoreActionStore;
                pass.colorAttachments[0].clearColor = MTLClearColorMake(0.2, 0.3 + 0.3 * sin(i * 0.1), 0.4, 1);
                id<MTLCommandBuffer> commands = [queue commandBuffer];
                [[commands renderCommandEncoderWithDescriptor:pass] endEncoding];
                @synchronized (layer) { pictures[i].called = CACurrentMediaTime(); }
                if (hold > 1) [commands presentDrawable:drawable afterMinimumDuration:hold * refresh];
                else [commands presentDrawable:drawable];
                [commands commit];
            }
            [NSRunLoop.mainRunLoop runUntilDate:NSDate.date];
        }
        [NSRunLoop.mainRunLoop runUntilDate:[NSDate dateWithTimeIntervalSinceNow:1]];

        int no_notice = 0, starting = 0, zero = 0, early = 0, order = 0, outside = 0, steps[4] = {0}, uneven = 0, shown = 0;
        static double wait[Most], late[Most];
        double before = 0;
        @synchronized (layer) {
            for (int i = 0; i < count; i++) {
                if (!pictures[i].notice) { no_notice++; continue; }
                const double t = pictures[i].shown;
                if (t == 0) { *(shown ? &zero : &starting) += 1; continue; }
                outside += t < pictures[i].called || t > pictures[i].told + refresh;
                wait[shown] = t - pictures[i].called, late[shown++] = pictures[i].told - t;
                if (before) {
                    const double n = (t - before) / refresh;
                    const int whole = (int)lround(n);
                    order += t <= before;
                    uneven += fabs(n - whole) > 0.1;
                    early += whole < hold;
                    steps[whole < 1 ? 0 : whole > 3 ? 3 : whole]++;
                }
                before = t;
            }
        }
        if (shown) {
            qsort(wait, shown, sizeof(*wait), by_size), qsort(late, shown, sizeof(*late), by_size);
            printf("from the call to the screen: median %.1f ms, longest %.1f ms; the notice came after that: median %.1f ms, longest %.1f ms\n",
                   wait[shown / 2] * 1e3, wait[shown - 1] * 1e3, late[shown / 2] * 1e3, late[shown - 1] * 1e3);
        }
        printf("%d pictures: %d with a time, %d with time 0 before the first of them and %d after it, %d without a notice; distances in refreshes: 0: %d, 1: %d, 2: %d, more: %d; "
               "%d not whole, %d not growing, %d outside call and notice\n",
               count, shown, starting, zero, no_notice, steps[0], steps[1], steps[2], steps[3], uneven, order, outside);
        // the last picture's notice comes when it leaves the screen, which it does not
        const bool good = shown * 2 > count && zero * 20 <= shown && no_notice <= 1 && !order && !outside && uneven * 20 <= shown && early * 20 <= shown;
        puts(good ? "presented: as expected" : "presented: FAILED");
        return !good;
    }
}

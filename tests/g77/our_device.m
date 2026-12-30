/* SPDX-License-Identifier: MIT */
/* Gives the plug-in's device to libraries that ask Metal for one themselves. A library, as only those take calls over. */
#import <Metal/Metal.h>
id<MTLDevice> our_device;
static id<MTLDevice> first(void) { return our_device ? [our_device retain] : MTLCreateSystemDefaultDevice(); }
static NSArray *all(void) { return our_device ? [[NSArray alloc] initWithObjects:our_device, nil] : MTLCopyAllDevices(); }
#define TAKE(mine, theirs) __attribute__((used, section("__DATA,__interpose"))) static const struct { const void *a, *b; } take_##mine = {(const void *)mine, (const void *)theirs}
TAKE(first, MTLCreateSystemDefaultDevice);
TAKE(all, MTLCopyAllDevices);

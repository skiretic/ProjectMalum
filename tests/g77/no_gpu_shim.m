// SPDX-License-Identifier: MIT
/* A Mac without a GPU: whoever asks Metal for its device gets what the plug-in in PLUGIN gives a program, as on a machine
 * whose GPU did not start. Linked in as a library, it takes the place of Metal's calls. */
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#define TAKE(name)                                                                                           \
    __attribute__((used, section("__DATA,__interpose"))) static const struct {                               \
        const void *mine, *theirs;                                                                           \
    } take_##name = {(const void *)my_##name, (const void *)name}
@interface NSObject (Device)
- (id)initWithAcceleratorPort:(mach_port_t)port;
@end
int no_gpu_asked;
static id my_MTLCreateSystemDefaultDevice(void) {
    no_gpu_asked++;
    const char *plugin = getenv("PLUGIN");
    NSBundle *b = plugin ? [NSBundle bundleWithPath:@(plugin)] : nil;
    return [b load] ? [[b.principalClass alloc] initWithAcceleratorPort:0] : nil;
}
static NSArray *my_MTLCopyAllDevices(void) {
    id d = my_MTLCreateSystemDefaultDevice();
    return d ? [[NSArray alloc] initWithObjects:d, nil] : [[NSArray alloc] init];
}
TAKE(MTLCreateSystemDefaultDevice);
TAKE(MTLCopyAllDevices);

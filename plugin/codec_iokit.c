// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "codec.h"
#include <IOKit/IOKitLib.h>
IOReturn codec_open(void **c, unsigned width, unsigned height, struct codec_info *info) {
    io_service_t s = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("AppleAVD"));
    io_connect_t k = 0;
    if (!s) return kIOReturnNoDevice;
    IOReturn r = IOServiceOpen(s, mach_task_self(), 0, &k);
    IOObjectRelease(s);
    if (r) return r;
    const uint64_t in[4] = {2, width, height, 1};
    uint64_t out[3]; uint32_t n = 3;
    if ((r = IOConnectCallScalarMethod(k, 0, in, 4, out, &n))) {IOServiceClose(k); return r;}
    *info = (struct codec_info){out[0], out[1], out[2]};
    *c = (void *)(uintptr_t)k;
    return 0;
}
IOReturn codec_feed(void *c, uint64_t stamp, const void *unit, size_t bytes) {
    return IOConnectCallMethod((io_connect_t)(uintptr_t)c, 1, &stamp, 1, unit, bytes, NULL, NULL, NULL, NULL);
}
IOReturn codec_next(void *c, struct codec_frame *f, void *nv12, size_t bytes) {
    uint32_t n = 6;
    return IOConnectCallMethod((io_connect_t)(uintptr_t)c, 2, NULL, 0, NULL, 0, &f->x, &n, nv12, &bytes);
}
void codec_close(void *c) {IOServiceClose((io_connect_t)(uintptr_t)c);}

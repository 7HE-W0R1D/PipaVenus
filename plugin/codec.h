// SPDX-License-Identifier: BSD-2-Clause-Patent
// The plug-in's way to the video chip: AppleAVDUserClient of PipaVenusService (kernel/PipaVenus.h). The Mac test has its own.
#ifndef PIPA_CODEC_H
#define PIPA_CODEC_H
#include <IOKit/IOReturn.h>
#include <stddef.h>
#include <stdint.h>
struct codec_info {uint64_t bytes, stride, colours;};
struct codec_frame {uint64_t x, y, w, h, stamp, flags;};
IOReturn codec_open(void **c, unsigned width, unsigned height, struct codec_info *info);          // frames in the order fed
IOReturn codec_feed(void *c, uint64_t stamp, const void *unit, size_t bytes);                    // kIOReturnBusy: later again
IOReturn codec_next(void *c, struct codec_frame *f, void *nv12, size_t bytes);                   // kIOReturnNotReady: none yet
void codec_close(void *c);
#endif

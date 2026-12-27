// SPDX-License-Identifier: BSD-2-Clause-Patent
// H.264 decoding on the tablet's video chip for every program: a VideoToolbox decoder that hands samples to our driver (codec.h) and gives the
// frames back as pixel buffers. Goes to /Library/Video/Plug-Ins; macOS loads it in its own decoding service. A stream the chip or the driver
// does not take is refused in startSession.
#include "codec.h"
#include "h264.h"
#include "vtspi.h"
#include <os/log.h>
#include <pthread.h>
#include <stdlib.h>
#include <time.h>
#include <unistd.h>

#define PENDING 16
#define LATE_NS 500000000ull                     // a frame that has not come back by then is lost
enum {FREE, FEEDING, FED};
struct pending {VTVideoDecoderFrame frame; uint64_t stamp, since; VTDecodeFrameFlags flags; int state;};
struct decoder {
    VTVideoDecoderSession session;
    CMVideoFormatDescriptionRef format;
    CMVideoDimensions size;
    void *codec;
    struct codec_info info;
    uint8_t *nv12, *unit, *sets;
    size_t unit_room, sets_n;
    unsigned length_bytes;
    pthread_t worker;
    int running, orphan;
    // under lock
    pthread_mutex_t lock;
    pthread_cond_t moved;
    struct pending q[PENDING];                   // in the order fed, from head
    unsigned head, count, lost;
    int stop, dead;
    uint64_t stamp;
};

static uint64_t now(void) {return clock_gettime_nsec_np(CLOCK_UPTIME_RAW);}
static struct decoder *of(CMBaseObjectRef o) {return *(struct decoder **)CMBaseObjectGetDerivedStorage(o);}
static struct decoder *self(VTVideoDecoderRef v) {return of(VTVideoDecoderGetCMBaseObject(v));}

static CVPixelBufferRef picture(struct decoder *d, const struct codec_frame *f) {
    CVPixelBufferPoolRef pool = VTDecoderSessionGetPixelBufferPool(d->session);
    CVPixelBufferRef b = NULL;
    const uint64_t rows = f->y + f->h, cols = f->x + f->w;
    if (!pool || cols > d->info.stride || rows * d->info.stride > d->info.colours || d->info.colours + (rows + 1) / 2 * d->info.stride > d->info.bytes) return NULL;
    if (CVPixelBufferPoolCreatePixelBuffer(NULL, pool, &b)) return NULL;
    if (CVPixelBufferGetPlaneCount(b) != 2 || CVPixelBufferLockBaseAddress(b, 0)) {CFRelease(b); return NULL;}
    for (unsigned plane = 0; plane < 2; ++plane) {
        const uint8_t *from = d->nv12 + (plane ? d->info.colours : 0) + (plane ? f->y / 2 : f->y) * d->info.stride + (plane ? f->x & ~1ull : f->x);
        uint8_t *to = CVPixelBufferGetBaseAddressOfPlane(b, plane);
        const size_t step = CVPixelBufferGetBytesPerRowOfPlane(b, plane), high = plane ? (f->h + 1) / 2 : f->h, wide = plane ? (f->w + 1) & ~1ull : f->w;
        const size_t h = CVPixelBufferGetHeightOfPlane(b, plane), w = CVPixelBufferGetWidthOfPlane(b, plane) << plane;
        for (size_t y = 0; y < h && y < high; ++y) memcpy(to + y * step, from + y * d->info.stride, w < wide ? w : wide);
    }
    CVPixelBufferUnlockBaseAddress(b, 0);
    const CFStringRef keys[] = {kCVImageBufferColorPrimariesKey, kCVImageBufferTransferFunctionKey, kCVImageBufferYCbCrMatrixKey, kCVImageBufferChromaLocationTopFieldKey,
                                kCVImageBufferCleanApertureKey, kCVImageBufferPixelAspectRatioKey};
    for (unsigned i = 0; i < sizeof keys / sizeof *keys; ++i) {
        CFTypeRef v = CMFormatDescriptionGetExtension(d->format, keys[i]);
        if (v) CVBufferSetAttachment(b, keys[i], v, kCVAttachmentMode_ShouldPropagate);
    }
    return b;
}

// Gives the oldest frame back. With the lock, which is let go meanwhile; the frame counts as pending until it has been delivered.
static void deliver(struct decoder *d, OSStatus status, CVPixelBufferRef b) {
    const struct pending p = d->q[d->head];
    pthread_mutex_unlock(&d->lock);
    const int hidden = !status && (p.flags & kVTDecodeFrame_DoNotOutputFrame);
    VTDecoderSessionEmitDecodedFrame(d->session, p.frame, status, hidden ? kVTDecodeInfo_FrameDropped : 0, hidden ? NULL : b);
    pthread_mutex_lock(&d->lock);
    d->q[d->head].state = FREE;
    d->head = (d->head + 1) % PENDING;
    --d->count;
    pthread_cond_broadcast(&d->moved);
}

static void destroy(struct decoder *d) {
    if (d->codec) codec_close(d->codec);
    if (d->format) CFRelease(d->format);
    free(d->nv12); free(d->unit); free(d->sets);
    pthread_mutex_destroy(&d->lock); pthread_cond_destroy(&d->moved);
    free(d);
}

static void *work(void *arg) {
    struct decoder *d = arg;
    pthread_setname_np("PipaVideo");
    pthread_set_qos_class_self_np(QOS_CLASS_USER_INTERACTIVE, 0);
    pthread_mutex_lock(&d->lock);
    while (!d->stop) {
        if (!d->count || d->q[d->head].state != FED) {pthread_cond_wait(&d->moved, &d->lock); continue;}
        pthread_mutex_unlock(&d->lock);
        struct codec_frame f = {0};
        const IOReturn r = codec_next(d->codec, &f, d->nv12, d->info.bytes);
        CVPixelBufferRef b = r ? NULL : picture(d, &f);
        if (r == kIOReturnNotReady) usleep(400);
        pthread_mutex_lock(&d->lock);
        if (!r) {
            while (!d->stop && d->count && d->q[d->head].state == FED && d->q[d->head].stamp < f.stamp) deliver(d, kVTVideoDecoderBadDataErr, NULL);   // skipped by the codec
            if (!d->stop && d->count && d->q[d->head].state == FED && d->q[d->head].stamp == f.stamp) {
                d->lost = 0;
                for (unsigned i = 1; i < d->count; ++i) d->q[(d->head + i) % PENDING].since = now();
                deliver(d, b ? 0 : kVTAllocationFailedErr, b);
            }
        } else if (r != kIOReturnNotReady || now() - d->q[d->head].since > LATE_NS) {
            if (r != kIOReturnNotReady || ++d->lost >= 4) {
                if (!d->dead) os_log_error(OS_LOG_DEFAULT, "PipaVideo: stopped, %x after %llu units", r, d->stamp);
                d->dead = 1;
            }
            do deliver(d, d->dead ? kVTVideoDecoderMalfunctionErr : kVTVideoDecoderBadDataErr, NULL);
            while (d->dead && !d->stop && d->count && d->q[d->head].state == FED);
        }
        if (b) {pthread_mutex_unlock(&d->lock); CFRelease(b); pthread_mutex_lock(&d->lock);}
    }
    const int orphan = d->orphan;
    pthread_mutex_unlock(&d->lock);
    if (orphan) destroy(d);
    return NULL;
}

// Ends the worker. 1: this is the worker's own thread, it cleans up when it returns.
static int halt(struct decoder *d, int last) {
    if (!d->running) return 0;
    pthread_mutex_lock(&d->lock);
    const int own = pthread_equal(pthread_self(), d->worker);
    d->stop = 1;
    if (own && last) d->orphan = 1;
    pthread_cond_broadcast(&d->moved);
    pthread_mutex_unlock(&d->lock);
    if (own) {if (last) pthread_detach(d->worker); return last;}
    pthread_join(d->worker, NULL);
    d->running = 0;
    return 0;
}

static CFDataRef description(CMVideoFormatDescriptionRef format) {
    CFDictionaryRef atoms = CMFormatDescriptionGetExtension(format, kCMFormatDescriptionExtension_SampleDescriptionExtensionAtoms);
    CFDataRef avcc = atoms && CFGetTypeID(atoms) == CFDictionaryGetTypeID() ? CFDictionaryGetValue(atoms, CFSTR("avcC")) : NULL;
    return avcc && CFGetTypeID(avcc) == CFDataGetTypeID() ? avcc : NULL;
}

static OSStatus start_session(VTVideoDecoderRef v, VTVideoDecoderSession session, CMVideoFormatDescriptionRef format) {
    struct decoder *d = self(v);
    struct h264_sps sps;
    size_t n = 0, sets = 0;
    const uint8_t *set = NULL;
    int prefix = 0;
    if (d->running || CMFormatDescriptionGetMediaSubType(format) != kCMVideoCodecType_H264 || !description(format)) return kVTVideoDecoderUnsupportedDataFormatErr;
    if (CMVideoFormatDescriptionGetH264ParameterSetAtIndex(format, 0, NULL, NULL, &sets, &prefix) || !sets) return kVTVideoDecoderUnsupportedDataFormatErr;
    size_t total = 0;
    for (size_t i = 0; i < sets; ++i) {
        if (CMVideoFormatDescriptionGetH264ParameterSetAtIndex(format, i, &set, &n, NULL, NULL) || !n) return kVTVideoDecoderUnsupportedDataFormatErr;
        if ((set[0] & 31) == 7 && (h264_read_sps(set, n, &sps) || !h264_supported(&sps))) return kVTVideoDecoderUnsupportedDataFormatErr;
        total += n + 4;
    }
    CMVideoFormatDescriptionGetH264ParameterSetAtIndex(format, 0, &set, &n, NULL, NULL);
    if (h264_read_sps(set, n, &sps)) return kVTVideoDecoderUnsupportedDataFormatErr;
    if (!(d->sets = malloc(total))) return kVTAllocationFailedErr;
    d->sets_n = 0;
    for (size_t i = 0; i < sets; ++i) {
        CMVideoFormatDescriptionGetH264ParameterSetAtIndex(format, i, &set, &n, NULL, NULL);
        memcpy(d->sets + d->sets_n, "\0\0\0\1", 4); memcpy(d->sets + d->sets_n + 4, set, n);
        d->sets_n += n + 4;
    }
    d->length_bytes = (unsigned)prefix;
    d->session = session;
    d->format = (CMVideoFormatDescriptionRef)CFRetain(format);
    d->size = CMVideoFormatDescriptionGetDimensions(format);
    if (d->size.width < 1 || d->size.height < 1 || (unsigned)d->size.width > sps.mb_w * 16 || (unsigned)d->size.height > sps.mb_h * 16) return kVTVideoDecoderUnsupportedDataFormatErr;
    CFBooleanRef full = CMFormatDescriptionGetExtension(format, kCMFormatDescriptionExtension_FullRangeVideo);
    const int32_t kind = full && CFEqual(full, kCFBooleanTrue) ? kCVPixelFormatType_420YpCbCr8BiPlanarFullRange : kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange, align = 128;
    const void *k[] = {kCVPixelBufferPixelFormatTypeKey, kCVPixelBufferWidthKey, kCVPixelBufferHeightKey, kCVPixelBufferBytesPerRowAlignmentKey, kCVPixelBufferIOSurfacePropertiesKey,
                       kCVPixelBufferMetalCompatibilityKey};
    CFNumberRef a = CFNumberCreate(NULL, kCFNumberSInt32Type, &kind), w = CFNumberCreate(NULL, kCFNumberSInt32Type, &d->size.width), h = CFNumberCreate(NULL, kCFNumberSInt32Type, &d->size.height),
                c = CFNumberCreate(NULL, kCFNumberSInt32Type, &align);
    CFDictionaryRef none = CFDictionaryCreate(NULL, NULL, NULL, 0, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    const void *x[] = {a, w, h, c, none, kCFBooleanTrue};
    CFDictionaryRef want = CFDictionaryCreate(NULL, k, x, sizeof k / sizeof *k, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    const OSStatus told = VTDecoderSessionSetPixelBufferAttributes(session, want);
    CFRelease(want); CFRelease(none); CFRelease(a); CFRelease(w); CFRelease(h); CFRelease(c);
    if (told) return told;
    const IOReturn r = codec_open(&d->codec, sps.mb_w * 16, sps.mb_h * 16, &d->info);
    os_log(OS_LOG_DEFAULT, "PipaVideo: H.264 %dx%d profile %u level %u: %x", d->size.width, d->size.height, sps.profile, sps.level, r);
    if (r) {d->codec = NULL; return kVTVideoDecoderNotAvailableNowErr;}
    if (posix_memalign((void **)&d->nv12, 16384, d->info.bytes)) {d->nv12 = NULL; return kVTAllocationFailedErr;}
    memset(d->nv12, 0, d->info.bytes);
    if (pthread_create(&d->worker, NULL, work, d)) return kVTAllocationFailedErr;
    d->running = 1;
    return 0;
}

// Not 0: the frame was not taken and is still the caller's to give back.
static OSStatus take(struct decoder *d, VTVideoDecoderFrame frame, CMSampleBufferRef sample, VTDecodeFrameFlags flags, VTDecodeInfoFlags *info) {
    CMBlockBufferRef data = CMSampleBufferGetDataBuffer(sample);
    const size_t n = data ? CMBlockBufferGetDataLength(data) : 0;
    if (!n || n > 64u << 20) return kVTVideoDecoderBadDataErr;
    // the sample goes to the end of the buffer, the unit is written from its start: length prefixes grow by 3 bytes at most
    const size_t room = n * 4 + d->sets_n + 16;
    if (room + n > d->unit_room) {
        uint8_t *more = realloc(d->unit, room + n);
        if (!more) return kVTAllocationFailedErr;
        d->unit = more; d->unit_room = room + n;
    }
    if (CMBlockBufferCopyDataBytes(data, 0, n, d->unit + room)) return kVTVideoDecoderBadDataErr;
    const size_t bytes = h264_annexb(d->unit + room, n, d->length_bytes, d->sets, d->sets_n, d->stamp == 0, d->unit, room);
    if (!bytes) return kVTVideoDecoderBadDataErr;

    pthread_mutex_lock(&d->lock);
    while (d->count == PENDING && !d->dead && !d->stop) pthread_cond_wait(&d->moved, &d->lock);
    if (d->dead || d->stop) {pthread_mutex_unlock(&d->lock); return kVTVideoDecoderMalfunctionErr;}
    const unsigned at = (d->head + d->count++) % PENDING;
    const uint64_t stamp = d->stamp++;
    d->q[at] = (struct pending){frame, stamp, now(), flags, FEEDING};
    IOReturn r;
    for (;;) {
        pthread_mutex_unlock(&d->lock);
        r = codec_feed(d->codec, stamp, d->unit, bytes);
        if (r == kIOReturnBusy) usleep(400);
        pthread_mutex_lock(&d->lock);
        if (r != kIOReturnBusy || d->dead || d->stop) break;
    }
    if (r) {
        os_log_error(OS_LOG_DEFAULT, "PipaVideo: unit %llu (%zu bytes) refused: %x", stamp, bytes, r);
        d->q[at].state = FREE; --d->count;               // the caller gives it back
        if (r != kIOReturnMessageTooLarge) d->dead = 1;
        pthread_cond_broadcast(&d->moved);
        pthread_mutex_unlock(&d->lock);
        return r == kIOReturnMessageTooLarge ? kVTVideoDecoderBadDataErr : kVTVideoDecoderMalfunctionErr;
    }
    d->q[at].since = now(); d->q[at].state = FED;
    pthread_cond_broadcast(&d->moved);
    if (flags & kVTDecodeFrame_EnableAsynchronousDecompression) {if (info) *info |= kVTDecodeInfo_Asynchronous;}
    else while (d->q[at].state == FED && d->q[at].stamp == stamp && !d->stop) pthread_cond_wait(&d->moved, &d->lock);
    pthread_mutex_unlock(&d->lock);
    return 0;
}

// VideoToolbox waits for every frame it handed over, also when this returns an error: a refused frame goes back with its status.
static OSStatus decode(VTVideoDecoderRef v, VTVideoDecoderFrame frame, CMSampleBufferRef sample, VTDecodeFrameFlags flags, VTDecodeInfoFlags *info) {
    struct decoder *d = self(v);
    if (!d->running) return kVTInvalidSessionErr;
    const OSStatus e = take(d, frame, sample, flags, info);
    if (e) VTDecoderSessionEmitDecodedFrame(d->session, frame, e, 0, NULL);
    return 0;
}

static OSStatus finish(VTVideoDecoderRef v) {
    struct decoder *d = self(v);
    pthread_mutex_lock(&d->lock);
    while (d->running && d->count && !d->stop) pthread_cond_wait(&d->moved, &d->lock);
    pthread_mutex_unlock(&d->lock);
    return 0;
}

static Boolean can_accept(VTVideoDecoderRef v, CMVideoFormatDescriptionRef format) {
    struct decoder *d = self(v);
    if (!d->format || CMFormatDescriptionGetMediaSubType(format) != CMFormatDescriptionGetMediaSubType(d->format)) return false;
    const CMVideoDimensions a = CMVideoFormatDescriptionGetDimensions(format);
    CFDataRef mine = description(d->format), other = description(format);
    return a.width == d->size.width && a.height == d->size.height && mine && other && CFEqual(mine, other);
}

static OSStatus supported(VTVideoDecoderRef v, CFDictionaryRef *out) {
    (void)v;
    *out = CFDictionaryCreate(NULL, NULL, NULL, 0, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    return *out ? 0 : kVTAllocationFailedErr;
}
static OSStatus copy_property(CMBaseObjectRef o, CFStringRef key, CFAllocatorRef allocator, void *out) {
    (void)o; (void)allocator;
    if (!CFEqual(key, kVTVideoDecoder_IsHardwareAccelerated)) return kVTPropertyNotSupportedErr;
    *(CFTypeRef *)out = CFRetain(kCFBooleanTrue);
    return 0;
}
static OSStatus set_property(CMBaseObjectRef o, CFStringRef key, CFTypeRef value) {(void)o; (void)value; return CFEqual(key, kVTDecompressionPropertyKey_RealTime) ? 0 : kVTPropertyNotSupportedErr;}
static OSStatus invalidate(CMBaseObjectRef o) {halt(of(o), 0); return 0;}
static void finalize(CMBaseObjectRef o) {struct decoder *d = of(o); if (d && !halt(d, 1)) destroy(d);}
static CFStringRef describe(CMBaseObjectRef o) {return CFStringCreateWithFormat(NULL, NULL, CFSTR("<PipaVideo %p>"), (void *)o);}

static const BaseClass base_class = {.version = 1, .storage = sizeof(struct decoder *), .invalidate = invalidate, .finalize = finalize, .describe = describe,
                                     .copyProperty = copy_property, .setProperty = set_property};
static const DecoderClass decoder_class = {.version = 1, .startSession = start_session, .decodeFrame = decode, .copySupportedProperties = supported, .canAccept = can_accept,
                                           .finishDelayedFrames = finish};
static const DecoderTable table = {0, &base_class, &decoder_class};

__attribute__((visibility("default")))
OSStatus PipaVideo_CreateInstance(CMVideoCodecType codec, CFAllocatorRef allocator, VTVideoDecoderRef *out) {
    CMBaseObjectRef o = NULL;
    if (codec != kCMVideoCodecType_H264) return kVTCouldNotFindVideoDecoderErr;
    struct decoder *d = calloc(1, sizeof *d);
    if (!d) return kVTAllocationFailedErr;
    pthread_mutex_init(&d->lock, NULL); pthread_cond_init(&d->moved, NULL);
    const OSStatus e = CMDerivedObjectCreate(allocator, &table, VTVideoDecoderGetClassID(), &o);
    if (e) {destroy(d); return e;}
    *(struct decoder **)CMBaseObjectGetDerivedStorage(o) = d;
    *out = (VTVideoDecoderRef)o;
    return 0;
}

// SPDX-License-Identifier: BSD-2-Clause-Patent
// vttest FILE.mp4 [sync]: Mac test of PipaVideo.c inside VideoToolbox, with codec_fake.c instead of the chip.
#import <AVFoundation/AVFoundation.h>
#import <VideoToolbox/VideoToolbox.h>
typedef struct OpaqueVTVideoDecoder *DecRef;
extern OSStatus PipaVideo_CreateInstance(CMVideoCodecType, CFAllocatorRef, DecRef *);
extern OSStatus VTRegisterVideoDecoderWithInfo(CMVideoCodecType, CFDictionaryRef, OSStatus (*)(CMVideoCodecType, CFAllocatorRef, DecRef *));
extern int fake_open_count;
static int bad;
#define CHECK(c) do {if (!(c)) {fprintf(stderr, "FAIL %d: %s\n", __LINE__, #c); ++bad;}} while (0)
int main(int argc, char **argv) {@autoreleasepool {
    const BOOL sync = argc > 2 && !strcmp(argv[2], "sync"), hurt = getenv("FAKE_LOSE") || getenv("FAKE_DIE"), refuse = getenv("FAKE_REFUSE") != NULL;
    printf("register: %d\n", (int)VTRegisterVideoDecoderWithInfo('avc1', (__bridge CFDictionaryRef)@{@"VTRating": @5000, @"VTIsHardwareAccelerated": @YES}, PipaVideo_CreateInstance));
    AVURLAsset *a = [AVURLAsset assetWithURL:[NSURL fileURLWithPath:@(argv[1])]];
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
    AVAssetTrack *t = [a tracksWithMediaType:AVMediaTypeVideo].firstObject;
    AVAssetReader *r = [AVAssetReader assetReaderWithAsset:a error:nil];
    AVAssetReaderTrackOutput *o = [AVAssetReaderTrackOutput assetReaderTrackOutputWithTrack:t outputSettings:nil];
    [r addOutput:o]; CHECK([r startReading]);
    CMFormatDescriptionRef fd = (__bridge CMFormatDescriptionRef)t.formatDescriptions[0];
    VTDecompressionSessionRef s = NULL;
    OSStatus e = VTDecompressionSessionCreate(NULL, fd, NULL, NULL, NULL, &s);
    printf("session: %d, ours open: %d\n", (int)e, fake_open_count);
    if (e) return 1;
    CFTypeRef hw = NULL; const OSStatus he = VTSessionCopyProperty(s, kVTDecompressionPropertyKey_UsingHardwareAcceleratedVideoDecoder, NULL, &hw); printf("hardware: %s (%d)\n", !hw ? "?" : hw == kCFBooleanTrue ? "yes" : "no", (int)he);
    __block int got = 0, wrong = 0, failed = 0, order = -1; int sent = 0, refused = 0;
    NSLock *l = [NSLock new];
    const CMVideoDimensions dim = CMVideoFormatDescriptionGetDimensions(fd);
    CMSampleBufferRef b;
    const double t0 = CACurrentMediaTime();
    while ((b = [o copyNextSampleBuffer])) {
        if (!CMSampleBufferGetNumSamples(b)) {CFRelease(b); continue;}
        const int n = sent++; const CMTime pts = CMSampleBufferGetOutputPresentationTimeStamp(b);
        const int before = got + failed;
        e = VTDecompressionSessionDecodeFrameWithOutputHandler(s, b, sync ? 0 : kVTDecodeFrame_EnableAsynchronousDecompression, NULL, ^(OSStatus st, VTDecodeInfoFlags fl, CVImageBufferRef im, CMTime p, CMTime d) {
            [l lock];
            if (st || !im) {++failed; if (failed < 4) printf("frame %d: status %d flags %x\n", n, (int)st, fl);}
            else {
                ++got; if (n <= order) {if (++wrong < 4) printf("frame %d after %d\n", n, order);} order = n;
                if (CMTimeCompare(p, pts) || CVPixelBufferGetWidth(im) != (size_t)dim.width || CVPixelBufferGetHeight(im) != (size_t)dim.height) {if (++wrong < 4) printf("frame %d: time %f for %f\n", n, CMTimeGetSeconds(p), CMTimeGetSeconds(pts));}
                CVPixelBufferLockBaseAddress(im, kCVPixelBufferLock_ReadOnly);
                const uint8_t *y = CVPixelBufferGetBaseAddressOfPlane(im, 0), *c = CVPixelBufferGetBaseAddressOfPlane(im, 1);
                const size_t ys = CVPixelBufferGetBytesPerRowOfPlane(im, 0), cs = CVPixelBufferGetBytesPerRowOfPlane(im, 1);
                if (!refuse) for (int32_t j = 0; j < dim.height; ++j) if (y[j * (int32_t)ys] != (n & 255) || y[j * (int32_t)ys + dim.width - 1] != (n & 255) || c[(j / 2) * (int32_t)cs + dim.width - 1] != (n >> 8) + 100) {if (++wrong < 4) printf("frame %d row %d: %d..%d colours %d\n", n, j, y[j * (int32_t)ys], y[j * (int32_t)ys + dim.width - 1], c[(j / 2) * (int32_t)cs + dim.width - 1]); break;}
                if (n == 0) {
                    const OSType f = CVPixelBufferGetPixelFormatType(im);
                    printf("frame 0: %c%c%c%c %zux%zu stride %zu, IOSurface %s\n", f >> 24, f >> 16 & 255, f >> 8 & 255, f & 255, CVPixelBufferGetWidth(im), CVPixelBufferGetHeight(im), ys, CVPixelBufferGetIOSurface(im) ? "yes" : "no");
                    NSDictionary *at = CFBridgingRelease(CVBufferCopyAttachments(im, kCVAttachmentMode_ShouldPropagate)); printf("attached: %s\n", [at.allKeys componentsJoinedByString:@" "].UTF8String);
                }
                CVPixelBufferUnlockBaseAddress(im, kCVPixelBufferLock_ReadOnly);
            }
            [l unlock];
        });
        if (e) {++refused; if (refused < 4) printf("unit %d: %d\n", n, (int)e);}
        else if (sync) CHECK(got + failed == before + 1);
        CFRelease(b);
    }
    CHECK(!VTDecompressionSessionFinishDelayedFrames(s) || hurt); CHECK(!VTDecompressionSessionWaitForAsynchronousFrames(s) || hurt);
    printf("%d in, %d out, %d failed, %d refused, %d wrong, %.2f s\n", sent, got, failed, refused, wrong, CACurrentMediaTime() - t0);
    CHECK(VTDecompressionSessionCanAcceptFormatDescription(s, fd));
    if (!hurt) CHECK(got == sent); CHECK(!wrong && got > 0);
    VTDecompressionSessionInvalidate(s); CFRelease(s); usleep(200000);
    CHECK(fake_open_count == 0);
    printf(bad ? "%d failure(s)\n" : "vttest: passed\n", bad); return bad != 0;
}}

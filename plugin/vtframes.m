// SPDX-License-Identifier: BSD-2-Clause-Patent
// vtframes FILE.mp4 [md5] [hw|sw]: decodes through macOS's normal video path (VideoToolbox) and says which decoder did it. md5: one sum per frame, NV12, in
// display order, as `ffmpeg -i FILE -pix_fmt nv12 -f framemd5 -` gives them. hw: only a hardware decoder; sw: none.
#import <AVFoundation/AVFoundation.h>
#import <CommonCrypto/CommonDigest.h>
#import <VideoToolbox/VideoToolbox.h>
#include <sys/resource.h>
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
int main(int argc, char **argv) {@autoreleasepool {
    BOOL md5 = NO, hw = NO, sw = NO;
    for (int i = 2; i < argc; ++i) {md5 |= !strcmp(argv[i], "md5"); hw |= !strcmp(argv[i], "hw"); sw |= !strcmp(argv[i], "sw");}
    if (argc < 2) return 2;
    AVURLAsset *a = [AVURLAsset assetWithURL:[NSURL fileURLWithPath:@(argv[1])]];
    AVAssetTrack *t = [a tracksWithMediaType:AVMediaTypeVideo].firstObject;
    if (!t) {printf("no video track\n"); return 1;}
    CMFormatDescriptionRef fd = (__bridge CMFormatDescriptionRef)t.formatDescriptions[0];
    const FourCharCode codec = CMFormatDescriptionGetMediaSubType(fd);
    printf("hardware decoding of %c%c%c%c: %s\n", codec >> 24, codec >> 16 & 255, codec >> 8 & 255, codec & 255, VTIsHardwareDecodeSupported(codec) ? "yes" : "no");
    NSMutableDictionary *spec = [NSMutableDictionary dictionary];
    if (hw) spec[(__bridge id)kVTVideoDecoderSpecification_RequireHardwareAcceleratedVideoDecoder] = @YES;
    if (sw) spec[(__bridge id)kVTVideoDecoderSpecification_EnableHardwareAcceleratedVideoDecoder] = @NO;
    VTDecompressionSessionRef s = NULL;
    double t0 = CACurrentMediaTime();
    OSStatus e = VTDecompressionSessionCreate(NULL, fd, (__bridge CFDictionaryRef)spec, NULL, NULL, &s);
    if (e) {printf("session: %d\n", (int)e); return 1;}
    CFTypeRef used = NULL;
    e = VTSessionCopyProperty(s, kVTDecompressionPropertyKey_UsingHardwareAcceleratedVideoDecoder, NULL, &used);
    printf("session in %.0f ms, decoder in use: %s\n", (CACurrentMediaTime() - t0) * 1e3, e ? "unknown" : used == kCFBooleanTrue ? "hardware" : "software");
    AVAssetReader *r = [AVAssetReader assetReaderWithAsset:a error:nil];
    AVAssetReaderTrackOutput *o = [AVAssetReaderTrackOutput assetReaderTrackOutputWithTrack:t outputSettings:nil];
    [r addOutput:o]; [r startReading];
    NSMutableDictionary *sums = [NSMutableDictionary dictionary]; NSLock *l = [NSLock new];
    __block unsigned got = 0, failed = 0; unsigned sent = 0; __block double first = 0;
    dispatch_semaphore_t room = dispatch_semaphore_create(12);
    t0 = CACurrentMediaTime();
    for (CMSampleBufferRef b; (b = [o copyNextSampleBuffer]); CFRelease(b)) {
        if (!CMSampleBufferGetNumSamples(b)) continue;
        ++sent; dispatch_semaphore_wait(room, dispatch_time(DISPATCH_TIME_NOW, 5 * NSEC_PER_SEC));
        e = VTDecompressionSessionDecodeFrameWithOutputHandler(s, b, kVTDecodeFrame_EnableAsynchronousDecompression, NULL, ^(OSStatus st, VTDecodeInfoFlags fl, CVImageBufferRef im, CMTime p, CMTime d) {
            NSString *sum = nil; OSType f = im ? CVPixelBufferGetPixelFormatType(im) : 0;
            if (md5 && im && CVPixelBufferGetPlaneCount(im) == 2) {
                CC_MD5_CTX m; uint8_t x[16]; CC_MD5_Init(&m); CVPixelBufferLockBaseAddress(im, kCVPixelBufferLock_ReadOnly);
                for (size_t k = 0; k < 2; ++k) for (size_t y = 0; y < CVPixelBufferGetHeightOfPlane(im, k); ++y)
                    CC_MD5_Update(&m, (uint8_t *)CVPixelBufferGetBaseAddressOfPlane(im, k) + y * CVPixelBufferGetBytesPerRowOfPlane(im, k), (CC_LONG)(CVPixelBufferGetWidth(im) * (f == 'x420' ? 2 : 1)));
                CVPixelBufferUnlockBaseAddress(im, kCVPixelBufferLock_ReadOnly); CC_MD5_Final(x, &m);
                NSMutableString *q = [NSMutableString string]; for (int i = 0; i < 16; ++i) [q appendFormat:@"%02x", x[i]]; sum = q;
            }
            [l lock];
            if (st || !im) {if (failed++ < 3) printf("frame at %.3f s: %d\n", CMTimeGetSeconds(p), (int)st);}
            else {if (!got++) {first = CACurrentMediaTime(); printf("frames: %c%c%c%c %zux%zu\n", f >> 24, f >> 16 & 255, f >> 8 & 255, f & 255, CVPixelBufferGetWidth(im), CVPixelBufferGetHeight(im));} if (sum) sums[@(CMTimeGetSeconds(p))] = sum;}
            [l unlock]; dispatch_semaphore_signal(room);
        });
        if (e) {if (failed++ < 3) printf("unit %u: %d\n", sent, (int)e); dispatch_semaphore_signal(room);}
    }
    VTDecompressionSessionFinishDelayedFrames(s); VTDecompressionSessionWaitForAsynchronousFrames(s);
    const double dt = CACurrentMediaTime() - t0;
    if (md5) for (NSNumber *k in [sums.allKeys sortedArrayUsingSelector:@selector(compare:)]) printf("F %s\n", [sums[k] UTF8String]);
    struct rusage u; getrusage(RUSAGE_SELF, &u);
    printf("%u in, %u out, %u failed, %.2f s = %.0f frames/s, first after %.0f ms, CPU here %.2f s\n", sent, got, failed, dt, got / dt, (first - t0) * 1e3, u.ru_utime.tv_sec + u.ru_stime.tv_sec + (u.ru_utime.tv_usec + u.ru_stime.tv_usec) / 1e6);
    VTDecompressionSessionInvalidate(s); CFRelease(s);
    return got == sent ? 0 : 1;
}}

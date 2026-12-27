// SPDX-License-Identifier: BSD-2-Clause-Patent
// The part of VideoToolbox's private plug-in interface that a decoder needs. Layout and pointer signatures read from the tables of macOS 27.3's
// own AV1DecoderSW.bundle (dyld_info -fixups).
#ifndef PIPA_VTSPI_H
#define PIPA_VTSPI_H
#include <CoreMedia/CoreMedia.h>
#include <VideoToolbox/VideoToolbox.h>
#if __has_feature(ptrauth_calls)
#include <ptrauth.h>
#define FN(d) __ptrauth(ptrauth_key_asia, 1, d)
#define TB(d) __ptrauth(ptrauth_key_asda, 1, d)
#else
#define FN(d)
#define TB(d)
#endif
typedef struct OpaqueCMBaseObject *CMBaseObjectRef;
typedef struct OpaqueCMBaseClass *CMBaseClassID;
typedef struct OpaqueVTVideoDecoder *VTVideoDecoderRef;
typedef struct OpaqueVTVideoDecoderSession *VTVideoDecoderSession;
typedef struct OpaqueVTVideoDecoderFrame *VTVideoDecoderFrame;

typedef struct {
    uintptr_t version;                                                                     // 1
    size_t storage;
    Boolean (*equal)(CMBaseObjectRef, CMBaseObjectRef);
    OSStatus (*FN(0x3AF8) invalidate)(CMBaseObjectRef);
    void (*FN(0x5680) finalize)(CMBaseObjectRef);
    CFStringRef (*FN(0xF18E) describe)(CMBaseObjectRef);
    OSStatus (*FN(0x9725) copyProperty)(CMBaseObjectRef, CFStringRef, CFAllocatorRef, void *);
    OSStatus (*FN(0x2724) setProperty)(CMBaseObjectRef, CFStringRef, CFTypeRef);
    void *rest[4];
} BaseClass;
typedef struct {
    uintptr_t version;                                                                     // Apple's: 3; ours has no tile functions
    OSStatus (*FN(0x7BE9) startSession)(VTVideoDecoderRef, VTVideoDecoderSession, CMVideoFormatDescriptionRef);
    OSStatus (*FN(0xAF83) decodeFrame)(VTVideoDecoderRef, VTVideoDecoderFrame, CMSampleBufferRef, VTDecodeFrameFlags, VTDecodeInfoFlags *);
    OSStatus (*FN(0x50EB) copySupportedProperties)(VTVideoDecoderRef, CFDictionaryRef *);
    void *setProperties, *copySerializableProperties;
    Boolean (*FN(0x3F3C) canAccept)(VTVideoDecoderRef, CMVideoFormatDescriptionRef);
    OSStatus (*FN(0xBFC3) finishDelayedFrames)(VTVideoDecoderRef);
    void *rest[6];
} DecoderClass;
typedef struct {uintptr_t reserved; const BaseClass *TB(0xB911) base; const DecoderClass *TB(0x2356) decoder;} DecoderTable;
_Static_assert(offsetof(BaseClass, copyProperty) == 0x30 && offsetof(DecoderClass, finishDelayedFrames) == 0x38, "layout");

extern const CFStringRef kVTVideoDecoder_IsHardwareAccelerated;
extern OSStatus CMDerivedObjectCreate(CFAllocatorRef, const void *table, CMBaseClassID, CMBaseObjectRef *);
extern void *CMBaseObjectGetDerivedStorage(CMBaseObjectRef);
extern CMBaseClassID VTVideoDecoderGetClassID(void);
extern CMBaseObjectRef VTVideoDecoderGetCMBaseObject(VTVideoDecoderRef);
extern OSStatus VTDecoderSessionSetPixelBufferAttributes(VTVideoDecoderSession, CFDictionaryRef);
extern CVPixelBufferPoolRef VTDecoderSessionGetPixelBufferPool(VTVideoDecoderSession);
extern OSStatus VTDecoderSessionEmitDecodedFrame(VTVideoDecoderSession, VTVideoDecoderFrame, OSStatus, VTDecodeInfoFlags, CVImageBufferRef);
#endif

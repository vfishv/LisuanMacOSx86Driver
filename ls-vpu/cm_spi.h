/*
 * ls-vpu/cm_spi.h — Minimal CoreMedia / VideoToolbox SPI declarations
 * Derived from WebKit CMBaseObjectSPI.h (BSD-2-Clause, Apple Inc.)
 * and VTVideoDecoderSPI.h / nvencvt_dec.c for macOS 15 x86_64.
 */
#pragma once

#include <CoreFoundation/CoreFoundation.h>
#include <CoreMedia/CoreMedia.h>
#include <CoreVideo/CoreVideo.h>
#include <VideoToolbox/VideoToolbox.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef uint32_t CMBaseClassVersion;

enum {
    kCMBaseObject_ClassVersion_1 = 1,
    kCMBaseObjectError_ValueNotAvailable = -12783,
};

typedef struct OpaqueCMBaseObject *CMBaseObjectRef;
typedef struct OpaqueCMBaseClass *CMBaseClassID;
typedef struct OpaqueCMBaseProtocol *CMBaseProtocolID;
typedef struct CMBaseProtocolVTable CMBaseProtocolVTable;
typedef struct CMBaseProtocolTable CMBaseProtocolTable;

typedef OSStatus (*CMBaseObjectCopyPropertyFunction)(
    CMBaseObjectRef object, CFStringRef propertyKey,
    CFAllocatorRef allocator, void *propertyValueOut);
typedef OSStatus (*CMBaseObjectSetPropertyFunction)(
    CMBaseObjectRef object, CFStringRef propertyKey, CFTypeRef propertyValue);

#pragma pack(push, 4)
typedef struct {
    CMBaseClassVersion version;
    size_t derivedStorageSize;

    Boolean (*equal)(CMBaseObjectRef, CMBaseObjectRef);
    OSStatus (*invalidate)(CMBaseObjectRef);
    void (*finalize)(CMBaseObjectRef);
    CFStringRef (*copyDebugDescription)(CMBaseObjectRef);

    CMBaseObjectCopyPropertyFunction copyProperty;
    CMBaseObjectSetPropertyFunction setProperty;
    OSStatus (*notificationBarrier)(CMBaseObjectRef);
    const CMBaseProtocolTable *protocolTable;
} CMBaseClass;
#pragma pack(pop)

typedef struct {
    const struct OpaqueCMBaseVTableReserved *reserved;
    const CMBaseClass *baseClass;
} CMBaseVTable;

extern OSStatus CMDerivedObjectCreate(
    CFAllocatorRef allocator, const CMBaseVTable *vtable,
    CMBaseClassID classID, CMBaseObjectRef *objectOut);
extern void *CMBaseObjectGetDerivedStorage(CMBaseObjectRef object);

typedef CMBaseObjectRef VTVideoDecoderRef;
typedef void *VTVideoDecoderSession;
typedef void *VTVideoDecoderFrame;

extern CMBaseClassID VTVideoDecoderGetClassID(void);
extern CVPixelBufferPoolRef VTDecoderSessionGetPixelBufferPool(VTVideoDecoderSession session);
extern OSStatus VTDecoderSessionSetPixelBufferAttributes(VTVideoDecoderSession session, CFDictionaryRef attrs);
extern CFDictionaryRef VTDecoderSessionGetDestinationPixelBufferAttributes(VTVideoDecoderSession session);
extern OSStatus VTDecoderSessionEmitDecodedFrame(
    VTVideoDecoderSession session, VTVideoDecoderFrame frame,
    OSStatus status, VTDecodeInfoFlags infoFlags, CVImageBufferRef imageBuffer);

#pragma pack(push, 4)
typedef struct {
    uint32_t version;
    OSStatus (*startSession)(VTVideoDecoderRef, VTVideoDecoderSession, CMVideoFormatDescriptionRef);
    OSStatus (*decodeFrame)(VTVideoDecoderRef, VTVideoDecoderFrame, CMSampleBufferRef, VTDecodeFrameFlags, VTDecodeInfoFlags *);
    OSStatus (*copySupportedPropertyDictionary)(VTVideoDecoderRef, CFDictionaryRef *);
    OSStatus (*setProperties)(VTVideoDecoderRef, CFDictionaryRef);
    OSStatus (*copySerializableProperties)(VTVideoDecoderRef, CFAllocatorRef, CFDictionaryRef *);
    Boolean  (*canAcceptFormatDescription)(VTVideoDecoderRef, CMFormatDescriptionRef);
    OSStatus (*finishDelayedFrames)(VTVideoDecoderRef);
    void *reserved[3];
} LsVTDecoderClass;
#pragma pack(pop)

typedef struct {
    CMBaseVTable base;
    const LsVTDecoderClass *decoderClass;
} LsVTDecoderVTable;

/* ---- VideoToolbox Encoder SPI (aligned with nvencvt.c / macOS 15 x86_64) ---- */
typedef CMBaseObjectRef VTVideoEncoderRef;
typedef void *VTEncoderSessionRef;
typedef void *VTEncoderFrameRef;

extern CMBaseClassID VTVideoEncoderGetClassID(void);
extern OSStatus VTRegisterVideoEncoderWithInfo(FourCharCode codecType, CFDictionaryRef info, void *createInstance);
extern OSStatus VTEncoderSessionEmitEncodedFrame(
    VTEncoderSessionRef session, VTEncoderFrameRef frame,
    OSStatus status, VTEncodeInfoFlags infoFlags, CMSampleBufferRef sampleBuffer);
extern OSStatus VTEncoderSessionSetPixelBufferAttributes(
    VTEncoderSessionRef session, CFDictionaryRef attrs);

#pragma pack(push, 4)
typedef struct {
    uint32_t version;
    OSStatus (*startSession)(VTVideoEncoderRef, VTEncoderSessionRef, CMVideoDimensions);
    OSStatus (*encodeFrame)(VTVideoEncoderRef, VTEncoderFrameRef, CVImageBufferRef,
                            CMTime, CMTime, CFDictionaryRef, VTEncodeInfoFlags *);
    OSStatus (*completeFrames)(VTVideoEncoderRef, CMTime);
    OSStatus (*copySupportedPropertyDictionary)(VTVideoEncoderRef, CFDictionaryRef *);
    void *reserved[8];
} LsVTEncoderClass;
#pragma pack(pop)

typedef struct {
    CMBaseVTable base;
    const LsVTEncoderClass *encoderClass;
} LsVTEncoderVTable;

#ifdef __cplusplus
}
#endif

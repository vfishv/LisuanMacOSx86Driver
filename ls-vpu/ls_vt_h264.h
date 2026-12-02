/*
 * ls-vpu/ls_vt_h264.h — Lisuan 7G100 VC9000D VideoToolbox H.264 hardware decoder plugin
 */
#pragma once

#include <CoreFoundation/CoreFoundation.h>
#include <CoreMedia/CoreMedia.h>
#include <VideoToolbox/VideoToolbox.h>
#include "cm_spi.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Register Lisuan 7G100 VC9000D H.264 hardware decoder with VideoToolbox (rating 1000). */
OSStatus LsVTH264_Register(void);

/* VideoToolbox VTVideoDecoder factory entry point (also exported for dlopen/dlsym). */
OSStatus LsVTH264_CreateInstance(
    CMVideoCodecType codecType,
    CFDictionaryRef decoderSpec,
    VTVideoDecoderRef *decoderOut);

#ifdef __cplusplus
}
#endif

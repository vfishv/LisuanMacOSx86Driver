/*
 * ls-vpu/ls_vt_av1.h — Lisuan 7G100 VC9000D VideoToolbox AV1 8/10-bit HW decoder plugin
 */
#pragma once

#include <CoreFoundation/CoreFoundation.h>
#include <CoreMedia/CoreMedia.h>
#include <VideoToolbox/VideoToolbox.h>
#include "cm_spi.h"

#ifdef __cplusplus
extern "C" {
#endif

OSStatus LsVTAV1_Register(void);

OSStatus LsVTAV1_CreateInstance(
    CMVideoCodecType codecType,
    CFDictionaryRef decoderSpec,
    VTVideoDecoderRef *decoderOut);

#ifdef __cplusplus
}
#endif

/*
 * ls-vpu/ls_vt_hevc.h — Lisuan 7G100 VC9000D VideoToolbox HEVC (H.265) 8/10-bit HW decoder plugin
 */
#pragma once

#include <CoreFoundation/CoreFoundation.h>
#include <CoreMedia/CoreMedia.h>
#include <VideoToolbox/VideoToolbox.h>
#include "cm_spi.h"

#ifdef __cplusplus
extern "C" {
#endif

OSStatus LsVTHEVC_Register(void);

OSStatus LsVTHEVC_CreateInstance(
    CMVideoCodecType codecType,
    CFDictionaryRef decoderSpec,
    VTVideoDecoderRef *decoderOut);

#ifdef __cplusplus
}
#endif

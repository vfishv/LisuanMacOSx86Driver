/*
 * ls-vpu/ls_vt_enc.h — Lisuan 7G100 VC9000E VideoToolbox hardware video encoder plugin
 */
#pragma once

#include "cm_spi.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Create a VTVideoEncoder instance for H.264 (Phase 2), HEVC / AV1 (Phase 3). */
OSStatus LsVTEnc_CreateInstance(FourCharCode codecType, CFAllocatorRef allocator, VTVideoEncoderRef *out);

/* Register H.264 / HEVC / AV1 hardware encoders with VideoToolbox via VTRegisterVideoEncoderWithInfo. */
OSStatus LsVTEncH264_Register(void);
OSStatus LsVTEncHEVC_Register(void);
OSStatus LsVTEncAV1_Register(void);

#ifdef __cplusplus
}
#endif

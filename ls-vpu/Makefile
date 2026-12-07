CC      := clang
CFLAGS  := -O2 -Wall -Wextra -Wno-unused-parameter -I../ls-vk-bridge -I.
FRAMEWORKS := -framework CoreFoundation -framework CoreMedia -framework CoreVideo -framework VideoToolbox -framework IOKit -liconv

ELFHOST_SRCS := ../ls-vk-bridge/elfhost.c ../ls-vk-bridge/lnxlibc.c
H264_SRCS    := parse/h264parse.c ls_va_h264.c ls_vt_h264.c ls_vpu_simd.c
HEVC_SRCS    := parse/hevcparse.c ls_va_hevc.c ls_vt_hevc.c
AV1_SRCS     := parse/av1parse.c ls_va_av1.c ls_vt_av1.c
ENC_SRCS     := ls_va_enc.c ls_vt_enc.c
VPU_SRCS     := $(H264_SRCS) $(HEVC_SRCS) $(AV1_SRCS) $(ENC_SRCS)

.PHONY: all clean

all: liblsvt_h264.dylib test_vt_h264 test_vt_hevc test_vt_av1 test_enc_h264 test_vt_enc

liblsvt_h264.dylib: $(VPU_SRCS) $(ELFHOST_SRCS) ls_vpu_simd.h ls_va_h264.h ls_vt_h264.h ls_va_hevc.h ls_vt_hevc.h ls_va_av1.h ls_vt_av1.h ls_va_enc.h ls_vt_enc.h cm_spi.h parse/h264parse.h parse/hevcparse.h parse/av1parse.h
	rm -f $@
	$(CC) $(CFLAGS) -dynamiclib -install_name /Library/GPUBundles/nvmtl/liblsvt_h264.dylib \
		$(VPU_SRCS) $(ELFHOST_SRCS) $(FRAMEWORKS) -o $@
	codesign -f -s - $@

test_vt_h264: test_vt_h264.c $(H264_SRCS) $(ELFHOST_SRCS) ls_vpu_simd.h ls_va_h264.h ls_vt_h264.h cm_spi.h parse/h264parse.h
	rm -f $@
	$(CC) $(CFLAGS) test_vt_h264.c $(H264_SRCS) $(ELFHOST_SRCS) $(FRAMEWORKS) -o $@
	codesign -f -s - $@

test_vt_hevc: test_vt_hevc.c $(VPU_SRCS) $(ELFHOST_SRCS) ls_vpu_simd.h ls_va_h264.h ls_va_hevc.h ls_vt_hevc.h cm_spi.h parse/hevcparse.h
	rm -f $@
	$(CC) $(CFLAGS) test_vt_hevc.c $(VPU_SRCS) $(ELFHOST_SRCS) $(FRAMEWORKS) -o $@
	codesign -f -s - $@

test_vt_av1: test_vt_av1.c $(VPU_SRCS) $(ELFHOST_SRCS) ls_vpu_simd.h ls_va_h264.h ls_va_av1.h ls_vt_av1.h cm_spi.h parse/av1parse.h
	rm -f $@
	$(CC) $(CFLAGS) test_vt_av1.c $(VPU_SRCS) $(ELFHOST_SRCS) $(FRAMEWORKS) -o $@
	codesign -f -s - $@

test_enc_h264: test_enc_h264.c ls_va_enc.c ls_va_enc.h $(H264_SRCS) $(ELFHOST_SRCS) ls_vpu_simd.h ls_va_h264.h parse/h264parse.h
	rm -f $@
	$(CC) $(CFLAGS) test_enc_h264.c ls_va_enc.c $(H264_SRCS) $(ELFHOST_SRCS) $(FRAMEWORKS) -o $@
	codesign -f -s - $@

test_vt_enc: test_vt_enc.c ls_vt_enc.c ls_vt_enc.h ls_va_enc.c ls_va_enc.h $(H264_SRCS) $(HEVC_SRCS) $(ELFHOST_SRCS) ls_vpu_simd.h ls_va_h264.h ls_va_hevc.h cm_spi.h parse/h264parse.h parse/hevcparse.h
	rm -f $@
	$(CC) $(CFLAGS) test_vt_enc.c ls_vt_enc.c ls_va_enc.c $(H264_SRCS) $(HEVC_SRCS) $(ELFHOST_SRCS) $(FRAMEWORKS) -o $@
	codesign -f -s - $@

clean:
	rm -f liblsvt_h264.dylib test_vt_h264 test_vt_hevc test_vt_av1 test_enc_h264 test_vt_enc

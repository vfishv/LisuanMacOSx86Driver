CC := xcrun clang
CFLAGS := -arch x86_64 -O2 -g -Wall -Wextra -Wno-unused-parameter -I/usr/local/include
DYLIB_CFLAGS := $(CFLAGS) -fPIC -fvisibility=hidden
LDFLAGS := -arch x86_64 -liconv -lpthread -lm -framework IOKit -framework CoreFoundation

all: libvulkan_lisuan.dylib stage0_test test_icd_dlopen test_vk_loader test_stage1a_enum test_metal_to_g100 stage1b_triangle

libvulkan_lisuan.dylib: ls_vk_icd.c sc_shader_cache.c sc_shader_cache.h elfhost.c lnxlibc.c drm_backend.c elfhost.h lnxlibc.h drm_backend.h ls_drm_uapi.h
	rm -f $@
	$(CC) $(DYLIB_CFLAGS) -dynamiclib -install_name @rpath/libvulkan_lisuan.dylib \
	    -Wl,-exported_symbol,_vk_icdNegotiateLoaderICDInterfaceVersion \
	    -Wl,-exported_symbol,_vk_icdGetInstanceProcAddr \
	    -Wl,-exported_symbol,_vk_icdGetPhysicalDeviceProcAddr \
	    -Wl,-exported_symbol,_vkGetInstanceProcAddr \
	    -Wl,-exported_symbol,_ls_nvk_stage_import \
	    -Wl,-exported_symbol,_ls_nvk_last_import_flags \
	    -Wl,-exported_symbol,_ls_nvk_surface_dirty \
	    -Wl,-exported_symbol,_ls_nvk_surfshare_caps \
	    -o $@ ls_vk_icd.c sc_shader_cache.c elfhost.c lnxlibc.c drm_backend.c $(LDFLAGS)
	codesign -f -s - $@ 2>/dev/null || true

stage0_test: stage0_test.c elfhost.c lnxlibc.c drm_mock.c elfhost.h lnxlibc.h drm_mock.h
	rm -f $@
	$(CC) $(CFLAGS) -o $@ stage0_test.c elfhost.c lnxlibc.c drm_mock.c $(LDFLAGS)
	codesign -f -s - $@ 2>/dev/null || true

test_icd_dlopen: test_icd_dlopen.c
	rm -f $@
	$(CC) $(CFLAGS) -o $@ test_icd_dlopen.c -arch x86_64
	codesign -f -s - $@ 2>/dev/null || true

test_vk_loader: test_vk_loader.c
	rm -f $@
	$(CC) $(CFLAGS) -o $@ test_vk_loader.c -arch x86_64 -L/usr/local/lib -Wl,-rpath,/usr/local/lib -lvulkan
	codesign -f -s - $@ 2>/dev/null || true

test_stage1a_enum: test_stage1a_enum.c ls_drm_uapi.h
	rm -f $@
	$(CC) $(CFLAGS) -o $@ test_stage1a_enum.c -arch x86_64 -L/usr/local/lib -Wl,-rpath,/usr/local/lib -lvulkan
	codesign -f -s - $@ 2>/dev/null || true

test_metal_to_g100: test_metal_to_g100.c
	rm -f $@
	$(CC) $(CFLAGS) -o $@ test_metal_to_g100.c -arch x86_64 -L/usr/local/lib -Wl,-rpath,/usr/local/lib -lvulkan
	codesign -f -s - $@ 2>/dev/null || true

stage1b_triangle: stage1b_triangle.c
	rm -f $@
	$(CC) $(CFLAGS) -o $@ stage1b_triangle.c -arch x86_64 -L/usr/local/lib -Wl,-rpath,/usr/local/lib -lvulkan
	codesign -f -s - $@ 2>/dev/null || true

clean:
	rm -f libvulkan_lisuan.dylib stage0_test test_icd_dlopen test_vk_loader test_stage1a_enum test_metal_to_g100 stage1b_triangle *.o

.PHONY: all clean

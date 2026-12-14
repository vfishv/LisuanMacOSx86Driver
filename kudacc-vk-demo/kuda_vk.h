/*
 * kuda_vk.h - KUDA-compatible CUDA Driver API runtime over Vulkan 1.1 Compute.
 * Supports .kfatbin (KFATBIN_ARCH_VK = 1000) / raw KVK1 images emitted by
 * kudacc --target vulkan / --target lisuan, with KUstream batched command
 * recording and per-(kernel, blockDim) VkPipeline caching.
 */
#ifndef KUDA_VK_H
#define KUDA_VK_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef int       KUresult;
typedef uint64_t  KUdeviceptr;
typedef struct kuda_vk_module   *KUmodule;
typedef struct kuda_vk_function *KUfunction;
typedef struct kuda_vk_stream   *KUstream;
struct vk_kuda_kernel;

struct kuda_vk_limits {
    uint32_t vendor_id;
    uint32_t device_id;
    uint32_t subgroup_size;
    uint32_t max_threads_per_block;
    uint32_t max_block_dim[3];
    uint32_t max_grid_dim[3];
    uint32_t max_shared_mem_per_block;
    int      is_discrete;
};

#ifndef __kuda_h__
#define KUDA_SUCCESS                0
#define KUDA_ERROR_INVALID_VALUE    1
#define KUDA_ERROR_OUT_OF_MEMORY    2
#define KUDA_ERROR_NOT_INITIALIZED  3
#define KUDA_ERROR_NO_DEVICE        100
#define KUDA_ERROR_INVALID_IMAGE    200
#define KUDA_ERROR_NOT_FOUND        500
#define KUDA_ERROR_NOT_READY        600
#define KUDA_ERROR_LAUNCH_FAILED    719
#endif

#ifdef KUDA_VK_INTERNAL_PREFIX
#undef kuDeviceTotalMem
#undef kuMemAlloc
#undef kuMemFree
#undef kuMemsetD8
#undef kuMemsetD32
#undef kuMemcpyHtoD
#undef kuMemcpyDtoH
#undef kuMemcpyDtoD
#undef kuStreamDestroy
#define kuInit                  vkrt_Init
#define kuShutdown              vkrt_Shutdown
#define kuDeviceGetName         vkrt_DeviceGetName
#define kuDeviceTotalMem        vkrt_DeviceTotalMem
#define kuDeviceGetLimits       vkrt_DeviceGetLimits
#define kuDevicePrintInfo       vkrt_DevicePrintInfo
#define kuMemAlloc              vkrt_MemAlloc
#define kuMemFree               vkrt_MemFree
#define kuMemsetD8              vkrt_MemsetD8
#define kuMemsetD32             vkrt_MemsetD32
#define kuMemcpyHtoD            vkrt_MemcpyHtoD
#define kuMemcpyDtoH            vkrt_MemcpyDtoH
#define kuMemcpyDtoD            vkrt_MemcpyDtoD
#define kuStreamCreate          vkrt_StreamCreate
#define kuStreamDestroy         vkrt_StreamDestroy
#define kuStreamSynchronize     vkrt_StreamSynchronize
#define kuStreamQuery           vkrt_StreamQuery
#define kuModuleLoadData        vkrt_ModuleLoadData
#define kuModuleUnload          vkrt_ModuleUnload
#define kuModuleGetFunction     vkrt_ModuleGetFunction
#define kuModuleGetKernelCount  vkrt_ModuleGetKernelCount
#define kuModuleGetKernelDesc   vkrt_ModuleGetKernelDesc
#define kuLaunchKernel          vkrt_LaunchKernel
#define kuCtxSynchronize        vkrt_CtxSynchronize
#endif

KUresult kuInit(unsigned int flags);
void     kuShutdown(void);
KUresult kuDeviceGetName(char *name, int len);
KUresult kuDeviceTotalMem(size_t *bytes);
KUresult kuDeviceGetLimits(struct kuda_vk_limits *out);
void     kuDevicePrintInfo(void);

KUresult kuMemAlloc(KUdeviceptr *dptr, size_t bytesize);
KUresult kuMemFree(KUdeviceptr dptr);
KUresult kuMemsetD8(KUdeviceptr dst, unsigned char value, size_t bytesize);
KUresult kuMemsetD32(KUdeviceptr dst, unsigned int value, size_t count);
KUresult kuMemcpyHtoD(KUdeviceptr dst, const void *src, size_t bytesize);
KUresult kuMemcpyDtoH(void *dst, KUdeviceptr src, size_t bytesize);
KUresult kuMemcpyDtoD(KUdeviceptr dst, KUdeviceptr src, size_t bytesize);

KUresult kuStreamCreate(KUstream *pStream, unsigned int flags);
KUresult kuStreamDestroy(KUstream stream);
KUresult kuStreamSynchronize(KUstream stream);
KUresult kuStreamQuery(KUstream stream);

KUresult kuModuleLoadData(KUmodule *module, const void *image, size_t size);
KUresult kuModuleUnload(KUmodule module);
KUresult kuModuleGetFunction(KUfunction *hfunc, KUmodule hmod, const char *name);
uint32_t kuModuleGetKernelCount(KUmodule hmod);
const struct vk_kuda_kernel *kuModuleGetKernelDesc(KUmodule hmod, uint32_t idx);

KUresult kuLaunchKernel(KUfunction f,
                        unsigned int gridDimX,  unsigned int gridDimY,  unsigned int gridDimZ,
                        unsigned int blockDimX, unsigned int blockDimY, unsigned int blockDimZ,
                        unsigned int sharedMemBytes, KUstream stream,
                        void **kernelParams, void **extra);

KUresult kuCtxSynchronize(void);

#ifdef __cplusplus
}
#endif
#endif /* KUDA_VK_H */

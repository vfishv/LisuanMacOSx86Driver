/*
 * cuda_runtime.h - Lightweight CUDA Runtime API shim over libkuda-vk (Vulkan 1.1).
 * Enables compiling & running standard single-file CUDA .cu programs on
 * Lisuan 7G100, AMD RX 6600, or any Vulkan 1.1 GPU via kudacc-cc.
 */
#ifndef KUDA_CUDA_RUNTIME_H
#define KUDA_CUDA_RUNTIME_H

#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "kuda_vk.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef KUresult  cudaError_t;
typedef KUstream  cudaStream_t;

#define cudaSuccess                   KUDA_SUCCESS
#define cudaErrorInvalidValue         KUDA_ERROR_INVALID_VALUE
#define cudaErrorMemoryAllocation     KUDA_ERROR_OUT_OF_MEMORY
#define cudaErrorNoDevice             KUDA_ERROR_NO_DEVICE
#define cudaErrorLaunchFailure        KUDA_ERROR_LAUNCH_FAILED

enum cudaMemcpyKind {
    cudaMemcpyHostToHost     = 0,
    cudaMemcpyHostToDevice   = 1,
    cudaMemcpyDeviceToHost   = 2,
    cudaMemcpyDeviceToDevice = 3,
    cudaMemcpyDefault        = 4
};

struct cudaDeviceProp {
    char   name[256];
    int    warpSize;
    int    major;
    int    minor;
};

#ifndef __global__
#define __global__
#endif
#ifndef __device__
#define __device__
#endif
#ifndef __host__
#define __host__
#endif
#ifndef __shared__
#define __shared__
#endif
#ifndef __constant__
#define __constant__
#endif
#ifndef __forceinline__
#define __forceinline__ inline
#endif

#ifdef __cplusplus
}

struct dim3 {
    unsigned int x, y, z;
    dim3(unsigned int vx = 1, unsigned int vy = 1, unsigned int vz = 1)
        : x(vx), y(vy), z(vz) {}
    dim3(int vx, int vy = 1, int vz = 1)
        : x((unsigned int)vx), y((unsigned int)vy), z((unsigned int)vz) {}
    dim3(size_t vx, size_t vy = 1, size_t vz = 1)
        : x((unsigned int)vx), y((unsigned int)vy), z((unsigned int)vz) {}
};
#else
typedef struct dim3 {
    unsigned int x, y, z;
} dim3;
#endif

static KUmodule g_kuda_rt_mod = NULL;
static const unsigned char *g_kuda_rt_img = NULL;
static size_t g_kuda_rt_img_size = 0;
static cudaError_t g_kuda_rt_last_err = cudaSuccess;

static inline void __kuda_rt_register_image(const unsigned char *data, size_t size)
{
    g_kuda_rt_img = data;
    g_kuda_rt_img_size = size;
}

static inline cudaError_t __kuda_rt_ensure_init(void)
{
    cudaError_t r = kuInit(0);
    if (r != cudaSuccess) { g_kuda_rt_last_err = r; return r; }
    if (!g_kuda_rt_mod && g_kuda_rt_img && g_kuda_rt_img_size > 0) {
        r = kuModuleLoadData(&g_kuda_rt_mod, g_kuda_rt_img, g_kuda_rt_img_size);
        if (r != cudaSuccess) { g_kuda_rt_last_err = r; return r; }
    }
    return cudaSuccess;
}

static inline const char *cudaGetErrorString(cudaError_t err)
{
    switch (err) {
        case cudaSuccess:                return "no error";
        case cudaErrorInvalidValue:      return "invalid argument";
        case cudaErrorMemoryAllocation:  return "out of memory";
        case cudaErrorNoDevice:          return "no Vulkan/KUDA device";
        case cudaErrorLaunchFailure:     return "kernel launch failed";
        default:                         return "unknown error";
    }
}

static inline cudaError_t cudaGetLastError(void)
{
    cudaError_t e = g_kuda_rt_last_err;
    g_kuda_rt_last_err = cudaSuccess;
    return e;
}

static inline cudaError_t cudaGetDeviceProperties(struct cudaDeviceProp *prop, int device)
{
    (void)device;
    cudaError_t r = __kuda_rt_ensure_init();
    if (r != cudaSuccess) return r;
    memset(prop, 0, sizeof(*prop));
    kuDeviceGetName(prop->name, (int)sizeof(prop->name));
    prop->warpSize = 32;
    prop->major = 8;
    prop->minor = 0;
    return cudaSuccess;
}

static inline cudaError_t cudaMalloc(void **devPtr, size_t size)
{
    cudaError_t r = __kuda_rt_ensure_init();
    if (r != cudaSuccess) return r;
    KUdeviceptr p = 0;
    r = kuMemAlloc(&p, size);
    if (r == cudaSuccess) *devPtr = (void *)(uintptr_t)p;
    g_kuda_rt_last_err = r;
    return r;
}

#ifdef __cplusplus
template <typename T>
static inline cudaError_t cudaMalloc(T **devPtr, size_t size)
{
    void *raw = NULL;
    cudaError_t r = cudaMalloc(&raw, size);
    if (r == cudaSuccess) *devPtr = (T *)raw;
    return r;
}
#endif

static inline cudaError_t cudaFree(void *devPtr)
{
    cudaError_t r = kuMemFree((KUdeviceptr)(uintptr_t)devPtr);
    g_kuda_rt_last_err = r;
    return r;
}

static inline cudaError_t cudaMemset(void *devPtr, int value, size_t count)
{
    cudaError_t r = __kuda_rt_ensure_init();
    if (r != cudaSuccess) return r;
    r = kuMemsetD8((KUdeviceptr)(uintptr_t)devPtr, (unsigned char)value, count);
    g_kuda_rt_last_err = r;
    return r;
}

static inline cudaError_t cudaMemcpy(void *dst, const void *src, size_t count,
                                     enum cudaMemcpyKind kind)
{
    cudaError_t r = __kuda_rt_ensure_init();
    if (r != cudaSuccess) return r;
    if (kind == cudaMemcpyHostToDevice) {
        r = kuMemcpyHtoD((KUdeviceptr)(uintptr_t)dst, src, count);
    } else if (kind == cudaMemcpyDeviceToHost) {
        r = kuMemcpyDtoH(dst, (KUdeviceptr)(uintptr_t)src, count);
    } else if (kind == cudaMemcpyHostToHost) {
        memcpy(dst, src, count);
        r = cudaSuccess;
    } else if (kind == cudaMemcpyDeviceToDevice) {
        r = kuMemcpyDtoD((KUdeviceptr)(uintptr_t)dst, (KUdeviceptr)(uintptr_t)src, count);
    } else {
        r = cudaErrorInvalidValue;
    }
    g_kuda_rt_last_err = r;
    return r;
}

static inline cudaError_t cudaStreamCreate(cudaStream_t *pStream)
{
    cudaError_t r = __kuda_rt_ensure_init();
    if (r != cudaSuccess) return r;
    r = kuStreamCreate(pStream, 0);
    g_kuda_rt_last_err = r;
    return r;
}

static inline cudaError_t cudaStreamDestroy(cudaStream_t stream)
{
    cudaError_t r = kuStreamDestroy(stream);
    g_kuda_rt_last_err = r;
    return r;
}

static inline cudaError_t cudaStreamSynchronize(cudaStream_t stream)
{
    cudaError_t r = kuStreamSynchronize(stream);
    g_kuda_rt_last_err = r;
    return r;
}

static inline cudaError_t cudaDeviceSynchronize(void)
{
    cudaError_t r = __kuda_rt_ensure_init();
    if (r != cudaSuccess) return r;
    r = kuCtxSynchronize();
    g_kuda_rt_last_err = r;
    return r;
}

static inline void __kuda_rt_launch(const char *name,
                                    struct dim3 grid, struct dim3 block,
                                    size_t smem, cudaStream_t stream,
                                    void **args)
{
    cudaError_t r = __kuda_rt_ensure_init();
    if (r != cudaSuccess) return;
    KUfunction fn = NULL;
    r = kuModuleGetFunction(&fn, g_kuda_rt_mod, name);
    if (r != cudaSuccess) {
        fprintf(stderr, "kuda-rt: kernel '%s' not found in embedded kfatbin\n", name);
        g_kuda_rt_last_err = r;
        return;
    }
    r = kuLaunchKernel(fn, grid.x, grid.y, grid.z,
                       block.x, block.y, block.z,
                       (unsigned int)smem, stream, args, NULL);
    if (r != cudaSuccess) {
        fprintf(stderr, "kuda-rt: launch '%s' failed (%d)\n", name, r);
    }
    g_kuda_rt_last_err = r;
}

#endif /* KUDA_CUDA_RUNTIME_H */

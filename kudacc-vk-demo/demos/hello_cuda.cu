/*
 * hello_cuda.cu - Standard single-file CUDA program compiled directly with
 * kudacc-cc and executed natively on Lisuan 7G100 (and AMD RX 6600) with ZERO
 * NVIDIA toolchain dependency!
 *
 * Exercises:
 *   - cudaMalloc / cudaMemcpy / cudaFree / cudaDeviceSynchronize
 *   - cudaStream_t batched async launches
 *   - <<<grid, block>>> chevron launch syntax
 *   - __global__ kernels with __shared__ memory and hardware __shfl_down_sync
 */
#include <cuda_runtime.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>

__global__ void saxpy(const float *x, const float *y, float *out, float a, int n)
{
    int i = blockIdx.x * blockDim.x + threadIdx.x;
    if (i < n) {
        out[i] = a * x[i] + y[i];
    }
}

__global__ void block_dot(const float *a, const float *b, float *partial, int n)
{
    __shared__ float sdata[32];
    int tid = threadIdx.x;
    int i = blockIdx.x * blockDim.x + tid;
    int stride = gridDim.x * blockDim.x;
    float sum = 0.0f;
    for (int idx = i; idx < n; idx += stride) {
        sum += a[idx] * b[idx];
    }
    for (int off = 16; off > 0; off >>= 1) {
        sum += __shfl_down_sync(0xffffffffu, sum, off);
    }
    int lane = tid & 31;
    int wid  = tid >> 5;
    if (lane == 0) {
        sdata[wid] = sum;
    }
    __syncthreads();
    int nwarps = (blockDim.x + 31) >> 5;
    if (wid == 0) {
        float v = (lane < nwarps) ? sdata[lane] : 0.0f;
        for (int off = 16; off > 0; off >>= 1) {
            v += __shfl_down_sync(0xffffffffu, v, off);
        }
        if (lane == 0) {
            partial[blockIdx.x] = v;
        }
    }
}

int main(void)
{
    cudaDeviceProp prop;
    if (cudaGetDeviceProperties(&prop, 0) != cudaSuccess) {
        fprintf(stderr, "Failed to initialize GPU\n");
        return 1;
    }
    printf("CUDA-on-Vulkan GPU: %s (warpSize=%d)\n", prop.name, prop.warpSize);

    const int N = 65536;
    const float alpha = 2.5f;
    float *hx = (float *)malloc((size_t)N * sizeof(float));
    float *hy = (float *)malloc((size_t)N * sizeof(float));
    float *ho = (float *)malloc((size_t)N * sizeof(float));
    double ref_dot = 0.0;
    for (int i = 0; i < N; i++) {
        hx[i] = sinf(i * 0.011f);
        hy[i] = cosf(i * 0.019f);
        float s = alpha * hx[i] + hy[i];
        ref_dot += (double)s * (double)hx[i];
    }

    float *dx = nullptr, *dy = nullptr, *dout = nullptr, *dpart = nullptr;
    const int nblocks = 64;
    cudaMalloc(&dx, (size_t)N * sizeof(float));
    cudaMalloc(&dy, (size_t)N * sizeof(float));
    cudaMalloc(&dout, (size_t)N * sizeof(float));
    cudaMalloc(&dpart, (size_t)nblocks * sizeof(float));

    cudaMemcpy(dx, hx, (size_t)N * sizeof(float), cudaMemcpyHostToDevice);
    cudaMemcpy(dy, hy, (size_t)N * sizeof(float), cudaMemcpyHostToDevice);

    /* Chain two standard <<<grid, block>>> CUDA kernels in one async stream! */
    cudaStream_t stream = nullptr;
    cudaStreamCreate(&stream);
    saxpy<<<(N + 255) / 256, 256, 0, stream>>>(dx, dy, dout, alpha, N);
    block_dot<<<nblocks, 256, 0, stream>>>(dout, dx, dpart, N);
    cudaStreamSynchronize(stream);

    cudaMemcpy(ho, dout, (size_t)N * sizeof(float), cudaMemcpyDeviceToHost);
    float hpart[64];
    cudaMemcpy(hpart, dpart, (size_t)nblocks * sizeof(float), cudaMemcpyDeviceToHost);

    float saxpy_err = 0.0f;
    for (int i = 0; i < N; i++) {
        float ref = alpha * hx[i] + hy[i];
        float d = fabsf(ho[i] - ref);
        if (d > saxpy_err) saxpy_err = d;
    }
    double gpu_dot = 0.0;
    for (int b = 0; b < nblocks; b++) gpu_dot += (double)hpart[b];
    double dot_rel = fabs(gpu_dot - ref_dot) / fabs(ref_dot);

    printf("[saxpy    N=%d] max_err=%.2e  %s\n", N, saxpy_err, saxpy_err < 1e-5f ? "PASS" : "FAIL");
    printf("[dot_prod N=%d] gpu=%.4f ref=%.4f rel_err=%.2e  %s\n",
           N, gpu_dot, ref_dot, dot_rel, dot_rel < 1e-5 ? "PASS" : "FAIL");

    cudaStreamDestroy(stream);
    cudaFree(dx); cudaFree(dy); cudaFree(dout); cudaFree(dpart);
    free(hx); free(hy); free(ho);
    return (saxpy_err < 1e-5f && dot_rel < 1e-5) ? 0 : 1;
}

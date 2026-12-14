/*
 * m0_vector_add.cu - GPU counterpart of upstream KUDA M0 conformance test's
 * m0_vector_add kernel (kuda/tests/host/test_m0_conformance.c).
 * Compiled by kudacc --target lisuan into Vulkan SPIR-V (KVK1 inside kfatbin)
 * so the unmodified upstream M0 conformance suite runs genuinely on GPU.
 */
__global__ void m0_vector_add(const unsigned int *a,
                              const unsigned int *b,
                              unsigned int *out,
                              unsigned int count)
{
    unsigned int i = blockIdx.x * blockDim.x + threadIdx.x;
    if (i < count) {
        out[i] = a[i] + b[i];
    }
}

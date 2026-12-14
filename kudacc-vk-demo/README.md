# `kudacc-vk` — Portable Vulkan 1.1 Compute Runtime, KUDA M0 BSP & M2 Host Driver

Runs unmodified CUDA `.cu` kernels (and single-file `<<<grid, block>>>` CUDA programs) natively on **Lisuan 7G100** (macOS via `ls-vk-bridge` / Linux via `libvulkan_gf.so`), **AMD Radeon RX 6600** (MoltenVK), or any Vulkan 1.1+ compute GPU — with **zero NVIDIA proprietary toolchain dependency**.

---

## Architecture

```text
Standard .cu (host + __global__ kernels)
  ├── Device split ──► kudacc (kfe → GLSL ES 3.10 + kmeta)
  │                      └── kudacc-vk (GLSL 450 + push_constant + spec_const local_size → glslc → SPIR-V)
  │                            └── KVK1 packed into .kfatbin (arch=1000, kind=KFATBIN_KIND_VK)
  ├── Host M2      ──► kudacc-cc lowers kernel<<<g,b,smem,stream>>>(...) → __kuda_rt_launch
  │                      └── linked with libkuda-vk (kuda_vk.c) + include/cuda_runtime.h + libvulkan
  └── KUDA M0 BSP  ──► kuda_vk_bsp.c overrides kuda_backend_bsp() for unmodified upstream EwokOS libkuda
```

---

## Prerequisites & Setup

1. Install Vulkan headers/loader and `glslc`:
   - **macOS**: `brew install vulkan-headers vulkan-loader shaderc`
   - **Ubuntu 24.04**: `sudo apt install build-essential pkg-config libvulkan-dev glslc` (add `mesa-vulkan-drivers vulkan-tools` for software Lavapipe CI testing)
2. Prepare `ewokos.projects` (with the `kudacc-vk` Vulkan backend):
   ```bash
   git clone https://github.com/MisaZhu/ewokos.projects.git
   git -C ewokos.projects apply ../ewokos-kudacc-vk.patch
   ```
   *(Or point `EWOKOS_DIR=/path/to/ewokos.projects` to an existing checkout on the `lisuan` branch.)*

---

## Quick Start

### 1. Build All Targets & Run 46-API KUDA M0 Conformance + 15-Kernel LLM Suite

```bash
cd kudacc-vk-demo
make EWOKOS_DIR=/path/to/ewokos.projects all

# macOS Lisuan 7G100 (ls-vk-bridge)
make EWOKOS_DIR=/path/to/ewokos.projects test-m0-lisuan test-lisuan demo-lisuan

# macOS AMD Radeon RX 6600 (MoltenVK)
make EWOKOS_DIR=/path/to/ewokos.projects test-m0-rx6600 test-rx6600 demo-rx6600

# Linux (native Lisuan libvulkan_gf.so, AMD/Intel/NVIDIA Vulkan, or Mesa Lavapipe)
EWOKOS_DIR=/path/to/ewokos.projects ./test-linux.sh
```

### 2. Compile & Run a Standard Single-File CUDA Program (`<<<grid, block>>>`)

```bash
EWOKOS_DIR=/path/to/ewokos.projects ./kudacc-cc demos/hello_cuda.cu -o demos/hello_cuda

# macOS Lisuan 7G100
VK_ICD_FILENAMES="/Library/GPUBundles/nvmtl/lisuan_icd.json" ./demos/hello_cuda

# Linux (system Vulkan ICD)
./demos/hello_cuda
```

---

## Verified Results (2026-12-14)

### 1. Upstream PR #21 Full 46-API KUDA M0 Conformance (`kuda/tests/host/test_m0_conformance.c`)

| Backend / GPU | OS / Driver | Result (46 APIs / 135 Assertions) |
|---|---|---|
| Upstream CPU sim (`run_host_tests.sh`) | macOS / Ubuntu | `45 PASS, 0 FAIL, 1 UNSUPPORTED (kuModuleLoad), 0 NOT_RUN` |
| **`kuda_vk_bsp` + `kuda_vk`** | **macOS · Lisuan 7G100 (`4c54:5006`, Vulkan 1.3.246)** | **`46 PASS, 0 FAIL, 0 UNSUPPORTED, 0 NOT_RUN`** (`mhb_pf=0 / reset_count=0`) |
| **`kuda_vk_bsp` + `kuda_vk`** | **macOS · AMD RX 6600 (`1002:73ff`, MoltenVK)** | **`46 PASS, 0 FAIL, 0 UNSUPPORTED, 0 NOT_RUN`** |
| **`kuda_vk_bsp` + `kuda_vk`** | **Ubuntu 24.04.5 LTS · GCC 13.3.0 / Mesa Lavapipe 1.4.318** | **`46 PASS, 0 FAIL, 0 UNSUPPORTED, 0 NOT_RUN`** (0 GCC `-Wall -Wextra` warnings) |

### 2. 15-Kernel LLM Parity & Tuned Performance on Lisuan 7G100 (`LsDRM 1.3.59/1.3.60`, `Auto Boost 1998 MHz`)

- **15/15 CUDA LLM kernels PASS** (`vec_add`, `silu_mul`, `rmsnorm`, `add_rmsnorm_rows`, `softmax`, `gemv`, `rope_neox`, `argmax_f32`, `q8_0_gemv`, `q4k_row`, `q6k_row`, `attention_decode_gqa`, `ssm_conv_silu`, `gdn_step`).
- **Tuned `demos/bench_cuda.cu` highlights**:
  - `FP32 FMA Peak`: `11.22–11.28 TFLOPS`
  - `VRAM float4 Copy` / `gemv FP32 4096²` / `Q8_0×Q8_1 DP4A`: `244.4 / 259.9 / 290.1 GB/s`
  - `SGEMM 2048³` (`db16 swz`): `4.18–4.41 TFLOPS` (beats same-code AMD RX 6600 `3.84–4.22 TFLOPS`)
  - `cudaMemcpy` H2D / D2H (64 MB): `7.13–7.70 / 3.69 GB/s`

---

## Upstream Status (`MisaZhu/ewokos.projects`)

- **PR #22** (`glsl.c` subword sign-extension / shift fixes): **Merged** (`f8bcd8fb`).
- **PR #24** (`q8_0_gemv.cu` & `q5k_gemv.cu` Warp-32 grid-stride reduction): **Merged** (`9aa0c2da`).
- **`ewokos-kudacc-vk.patch`**: Clean 5-file Vulkan 1.1 SPIR-V backend patch rebased cleanly on top of `upstream/main` (`9aa0c2da`).

---

## Directory Layout

| File | Role |
|---|---|
| `kuda_vk.h` / `kuda_vk.c` | `libkuda-vk` Vulkan 1.1+ compute runtime (`DEVICE_LOCAL`, staging pools, `vkCmdCopyBuffer` DtoD, `vkCmdFillBuffer` D32, `KUstream` batching, disk pipeline cache, `u_null_mask`) |
| `kuda_vk_bsp.c` | Upstream `libkuda` BSP backend (`kuda_backend_bsp()`) plugging Vulkan directly into unmodified EwokOS `libkuda` & 46-API M0 conformance suite |
| `include/cuda_runtime.h` | Lightweight CUDA Runtime API shim (`cudaMalloc`, `cudaMemcpy`, `cudaStream_t`, `dim3`) |
| `kudacc-cc` | M2 host + device `.cu` compiler driver (`<<<grid, block, smem, stream>>>` lowering + embedded `.kfatbin`, portable across macOS Clang & Linux GCC) |
| `m0_vector_add.cu` | GPU SPIR-V counterpart for upstream M0 conformance `m0_vector_add` launch checks |
| `test_kuda_vk.c` | 15-kernel LLM numerical parity suite + `KUstream` bandwidth micro-benchmarks |
| `probe_hw_caps.c` | Vulkan 1.3 raw hardware probe (FP16 `f16vec2`, INT8 `DP4A`, subgroup ops, push descriptors) |
| `demos/hello_cuda.cu` | Standalone single-file CUDA demo (`saxpy` + warp-shuffle `block_dot`) |
| `demos/bench_cuda.cu` | Full GPU compute, GDDR6 bandwidth, SGEMM (`4x4`/`8x8`/`db16`), and GGUF quantized GEMV benchmark suite |
| `run-lisuan.sh` / `run-rx6600.sh` / `test-linux.sh` | One-click macOS (Lisuan 7G100 / RX 6600) & Linux build/conformance runners |
| `ewokos-kudacc-vk.patch` | Clean 5-file Vulkan backend patch against `MisaZhu/ewokos.projects:main` |

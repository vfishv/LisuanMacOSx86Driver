# Lisuan 7G100 macOS 原生编译与执行 CUDA 算子验证报告（`kudacc-vk`）

> 验证日期：2026-12-14  
> 环境：macOS x86_64 · `LsDRM 1.3.59` → `1.3.60`（`Auto Boost 1836 ↔ 1998 MHz`）· `ls-vk-bridge` (`libvulkan_lisuan.dylib` → `libvulkan_gf.so` Vulkan 1.3.246)  
> 独立工程目录：`/Users/q/kudacc-vk-demo`（`ewokos.projects` 软链至 `/Users/q/Documents/GitHub/ewokos.projects` `lisuan` 分支 `bdf8e355`；零修改驱动源码与 kext）

---

## 1. 里程碑结论

在 macOS x86_64 上，基于开源 `MisaZhu/ewokos` 的 `kudacc` 前端扩展了一套轻量 **Vulkan 1.1 SPIR-V 后端（`kudacc-vk`）**、**`libkuda-vk` 运行时**与 **M2 主机侧 `<<<grid, block>>>` 编译器（`kudacc-cc`）**，首次在 **国产 Lisuan 7G100** 上实现**无 NVIDIA 工具链依赖的 CUDA `.cu` 直接编译与原生硬件执行**：

1. **46/46 编译通过**：EwokOS 原版 `ops_all.cu` 中全部 46 个可编译 CUDA LLM 算子（未改一行源码）一次性编译为统一 `.kfatbin`（333 KB，含 Vulkan 1.1 SPIR-V）。
2. **15/15 算子精度全通过（含 GGUF 量化、GQA 注意力与 Gated DeltaNet）**：在 Lisuan 7G100 上全部 **15/15 PASS**，其中 `vec_add`、`q8_0_gemv`、`q4k_row`、`q6k_row` 均达到 **`0.00e+00` 比特级一致**，`argmax_f32`（151,936 词表）、`attention_decode_gqa`、`ssm_conv_silu`、`gdn_step` 均达到 `1e-9 ~ 1e-7` 精度。
3. **标准单文件 CUDA 程序一键直编直跑**：含 `#include <cuda_runtime.h>`、`cudaMalloc`、`cudaMemcpy`、`cudaStreamCreate`、`saxpy<<<...>>>` 与 `block_dot<<<...>>>`（`__shared__` + `__shfl_down_sync`）的标准 `.cu` 文件，一条 `./kudacc-cc` 命令编成 macOS 原生可执行文件，直接在 Lisuan 7G100 上通过（`saxpy max_err=0.00e+00`，`dot_prod rel_err=1.04e-09`）。
4. **上游 PR #21 全量 46-API KUDA M0 合规套件真机全通过**：未改一行上游 `libkuda` 核心与 `kuda/tests/host/test_m0_conformance.c` 源码，通过 `kuda_vk_bsp.c` 接入 `kuda_backend_bsp()` 强符号后，在 **Lisuan 7G100** 与 **AMD RX 6600** 上均达成 **`46/46 PASS`（135/135 断言全过，`0 FAIL / 0 UNSUPPORTED / 0 NOT_RUN`）**。
5. **LsDRM 驱动零故障**：全程 `lsdrm_reset_count = 0`、`lsdrm_mhb_pf = 0`、`lsdrm_mhb_cl_ill = 0`、`lsdrm_syncobj_timeouts = 0`、`lsdrm_fault_trips = 0`。

---

## 2. 本次实测确认的 Lisuan 7G100 关键算力特性

| 硬件/驱动属性 | Lisuan 7G100 实测值 | 工程意义 |
|---|---|---|
| Vulkan 版本 | `1.3.246` | 完整支持 Vulkan 1.1+ Subgroup 与 Push Constant |
| `DEVICE_LOCAL` 显存 | `11,707.0 MiB` | — |
| **`subgroupSize`** | **`32`** | **与 NVIDIA CUDA warp=32 同宽！** 现有 CUDA warp-32 归约算法无需改宽即可直跑 |
| **`subgroupShuffle` / `subgroupShuffleRelative`** | **原生支持 (`1` / `1`)** | `__shfl_down_sync` 直接映射为硬件 `subgroupShuffleDown`，无需 shared memory 模拟 |
| `maxPushConstantsSize` | `2048 B` | 远超 CUDA 标量参数窗口需求（46 个算子最大仅 60 B） |

---

## 3. 15 算子精度对拍与 `KUstream` 带宽实测

| # | CUDA 算子 | 覆盖特性 | Lisuan 7G100 误差 | 备注 |
|---:|---|---|---:|---|
| 1 | `vec_add` | `n=16384`, `vec4`, `gridDim/blockDim` | `0.00e+00` | PASS |
| 2 | `silu_mul` | `n=16384`, `expf` | `9.54e-07` | PASS |
| 3 | `rmsnorm` | `16×2048`, `__shared__` + `__shfl_down_sync` | `7.15e-07` | PASS |
| 4 | `add_rmsnorm_rows` | `16×2048`, 残差加融合 RMSNorm | `1.43e-06` | PASS |
| 5 | `softmax` | `16×1024`, block max/sum warp shuffle | `2.33e-09` | PASS |
| 6 | `gemv` (无 bias) | `512×1024`, NULL 指针 `u_null_mask` + warp shuffle | `2.31e-05` | PASS |
| 7 | `gemv` (带 bias) | `512×1024`, `vec4` + warp shuffle | `2.29e-05` | PASS |
| 8 | `rope_neox` | `128×128`, 原位三角函数 RoPE | `2.15e-06` | PASS |
| 9 | `argmax_f32` | `vocab=151936`, 1024 线程共享内存树归约 | 精确命中 `98765` | PASS |
| 10 | `q8_0_gemv` | `512×1024`, GGUF `Q8_0` 34B 量化块 | `0.00e+00` | PASS |
| 11 | `q4k_row` | `K=4096`, GGUF `Q4_K` 144B 超级块反量化 | `0.00e+00` | PASS |
| 12 | `q6k_row` | `K=4096`, GGUF `Q6_K` 210B 超级块反量化 | `0.00e+00` | PASS |
| 13 | `attention_decode_gqa` | `H=16/4, hd=64, plen=256`, 分组查询注意力 | `3.56e-08` | PASS |
| 14 | `ssm_conv_silu` | `T=4, C=2048, K=4`, Qwen3.5/4 深度因果卷积 | `1.19e-07` | PASS |
| 15 | `gdn_step` | `T=4, H=4/8, S=64`, Qwen3.5/4 **Gated DeltaNet** | `2.24e-08` | PASS |

### `KUstream` 批提交与 CUDA 算力/带宽实测对比（`Auto Boost 1998 MHz` vs 同机 RX 6600）

> **纯用户态四步优化（全部在 `/Users/q/kudacc-vk-demo/`，零修改 kext/系统驱动）**：
> 1. `kuda_vk.c` `kuMemAlloc` 优先分配纯 `DEVICE_LOCAL` 独占 GDDR6 显存（避开小容量 BAR1 池）→ 显存带宽 **+16×~27×**；
> 2. `kuda_vk.c` 常驻映射 Staging Buffer 池 + 复用 Transfer `VkCommandBuffer`/`VkFence` → PCIe H2D/D2H **+4.2×~8.5×**；
> 3. `bench_cuda.cu` 新增 Warp-32 + `float4` 合并访存 `q8_0_gemv_warp32` → Q8_0 GEMV **+21.8×**；
> 4. `bench_cuda.cu` 新增 `float4` 向量化 + 转置 Padded SMEM + `8×8` 寄存器分块 `sgemm_8x8_vec4` → SGEMM **+3.24×**；
> 5. 基准前 350 ms 持续预热自然触发 `LsDRM 1.3.59` `debug.lsdrm_auto_boost=1`（`debug.lsdrm_boost_active: 0 → 1`，`1836 → 1998 MHz / GL2 738 → 864 MHz`）。

| 基准项 | Lisuan 7G100 优化前 | **Lisuan 7G100 优化后 (`1998 MHz Auto`)** | **提升** | AMD RX 6600 (MoltenVK) |
|---|---:|---:|---:|---:|
| **`FP32 FMA Peak`（17.18 GF）** | `10.20 TFLOPS` (`1836 MHz`) | **`11.22–11.28 TFLOPS`** | **+10.6%** | `4.46 TFLOPS`\* |
| **`FP16 f16vec2 Peak`（VK 1.3 探针）** | 未测 | **`10.14–10.66 TFLOPS`**（实测 **1× FP32 速率**） | — | — |
| **`INT8 DP4A Peak`（VK 1.3 探针）** | 未测 | **`2.16–3.57 TOPS`**（软件/低速整数路径） | — | — |
| **`VRAM float4 Copy`（128 MB RW）** | `15.0 GB/s` (BAR1) | **`244.4 GB/s`** (`0.549 ms`) | **16.3×** | `195.2 GB/s`（**7G100 +25%**） |
| **`gemv FP32 4096×4096`（LLM Decode）** | `9.7 GB/s` (`6.94 ms`) | **`259.9 GB/s`** (`0.258 ms`) | **26.8×** | `195.5 GB/s`（**7G100 +33%**） |
| **`Q8_0×Q8_1` 纯 CUDA Packed + `subgroupAdd` (`4096²`)** | `5.1 GB/s` (`3.53 ms`, 便携路径) | **`237.0–266.4 GB/s`** (`0.071 ms`, `err=3.1e-5`) | **52.2×** | `321.3 GB/s` (`0.059 ms`) |
| **`Q4_K` 纯 CUDA Packed (`4096²`, 原生 144B GGUF)** | 未测 | **`106.0–107.9 GB/s`** (`0.088 ms`, `err=1.2e-4`) | — | `121.6–125.2 GB/s` (`0.076 ms`) |
| **`Q8_0×Q8_1` VK 1.3 原生 DP4A (`4096²`)** | `5.1 GB/s` (`3.53 ms`) | **`290.1 GB/s`** (`0.065 ms`, `err=3.1e-5`) | **56.9×** | — |
| **`SGEMM 2048³`（`db16 swz` 双缓冲 + L2 Swizzle）** | `1.15 TFLOPS` (`14.96 ms`, base 4×4) | **`4.18–4.41 TFLOPS`** (`3.89 ms`, `err=5.0e-9`) | **3.83×** | `3.84–4.22 TFLOPS`（**反超同代码 RX 6600!**） |
| **`rmsnorm 64×4096`（`×50 KUstream`）** | `79.9–154.3 µs` (`13.7–26.5 GB/s`) | **`30.8–36.6 µs`** (`57.8–68.7 GB/s`) | **2.6×–5.0×** | `12.2–13.6 µs` (`155–174 GB/s`) |
| **`cudaMemcpy` H2D / D2H（64 MB）** | `0.90 / 0.86 GB/s` | **`7.13–7.70 / 3.69 GB/s`** | **8.5× / 4.3×** | `6.21 / 5.91 GB/s`（**RX6600 乒乓流水 +47%/+49%**） |
| **Kernel 批提交 / 同步往返延迟** | `14.7 µs` / `335 µs` | **`5.2 µs` / `76–90 µs`** | **2.8× / 4×** | `1.8 µs` / `118.7 µs` |

\* RX 6600 理论 FP32 为 8.93 TFLOPS，MoltenVK 下普通 `a*b+c` 未自动融合为单周期 FMA 故测得半速 `4.44 TFLOPS`。

### 上游 PR #21：46-API KUDA M0 合规套件真机实测

上游 `MisaZhu/ewokos.projects` 合入 PR #21（`a15dd97b`）新增覆盖全部 46 个 KUDA M0 Driver API（135 项断言）的合规测试 `kuda/tests/host/test_m0_conformance.c`。我们在 `/Users/q/kudacc-vk-demo/` 实现了 `kuda_vk_bsp.c`（覆写 `kuda_backend_bsp()` 弱符号），在 `kuda_vk.c` 中补齐基于原生 Vulkan `vkCmdCopyBuffer` 的 `kuMemcpyDtoD` 与基于 `vkCmdFillBuffer` 的 `kuMemsetD32`，并用 `kudacc --target lisuan` 将测试核 `m0_vector_add.cu` 编为真实 SPIR-V（`m0_vector_add.kfatbin`），直接链接**未修改的上游 `libkuda` 核心与测试源码**真机实测：

| 运行后端 | 设备 / 驱动 | 加载镜像 | 结果（46 API / 135 断言） | 备注 |
|---|---|---|---|---|
| 上游 CPU 模拟后端 (`run_host_tests.sh`) | Host CPU sim | `vectorAdd.sm_87.cubin` | `45 PASS, 0 FAIL, 1 UNSUPPORTED, 0 NOT_RUN` | core-only 缺二进制解析器，`kuModuleLoad` 为 `UNSUPPORTED` |
| **`kuda_vk_bsp` + `kuda_vk`（真机 GPU）** | **Lisuan 7G100 (`4c54:5006`, VRAM 11707 MiB)** | `ops_vk.kfatbin` (46 kernels) + `m0_vector_add.kfatbin` | **`46 PASS, 0 FAIL, 0 UNSUPPORTED, 0 NOT_RUN`** | `kuModuleLoad` 真实加载 `KFAT/KVK1`；`kernelParams` & `extra` 两次真机 SPIR-V 派发全过；`mhb_pf=0 / mhb_cl_ill=0 / reset_count=0` |
| **`kuda_vk_bsp` + `kuda_vk`（真机 GPU）** | **AMD RX 6600 (`1002:73ff`, MoltenVK 8176 MiB)** | `ops_vk.kfatbin` (46 kernels) + `m0_vector_add.kfatbin` | **`46 PASS, 0 FAIL, 0 UNSUPPORTED, 0 NOT_RUN`** | 同二进制跨厂商 Vulkan 1.1+ 全通过 |
| **`kuda_vk_bsp` + `kuda_vk`（Linux 虚拟机）** | **Ubuntu 24.04.5 LTS（GCC 13.3.0 / glibc 2.39 / Mesa Lavapipe Vulkan 1.4.318）** | `ops_vk.kfatbin` (46 kernels) + `m0_vector_add.kfatbin` | **`46 PASS, 0 FAIL, 0 UNSUPPORTED, 0 NOT_RUN`** | `kudacc` 4/4 单测、`test_m0_vk`（GCC `-Wall -Wextra` 0 警告）、`test_kuda_vk`、`demos/hello_cuda`、`demos/bench_cuda` 全部原生编译通过；8/8 非 warp-32 算子 + `saxpy`（`0.00e+00`）PASS（Lavapipe `subgroupSize=8`） |

> **如何用作驱动回归测试**：后续修改 `LsDRM.kext` 或 `ls-vk-bridge` 后，只需执行一条命令即可在数秒内完成 46-API M0 合规 + 15 个真实 LLM 计算着色器 + 标准 CUDA 程序的完整硬件回归：
> ```bash
> make -C /Users/q/kudacc-vk-demo test-m0-lisuan test-lisuan demo-lisuan
> ```

---

## 4. 综合性能定位、可用边界与跨平台结论

### 4.1 对标 NVIDIA 显卡档位
- **LLM 量化解码 / 显存带宽型计算**（`11.4 GB` 显存 + `244–290 GB/s` 有效带宽）：**≈ RTX 4060 ~ 90% RTX 3060 12GB**（显存大于 8 GB 卡）。
- **实战 FP32 矩阵乘（`SGEMM 2048³ = 4.18–4.41 TFLOPS`）**：**≈ GTX 1660 Super / 接近 RTX 2060 非 Tensor FP32**，已追平并反超同代码 AMD RX 6600（`3.84–4.22 TFLOPS`）。
- **AI 训练 / 生图 / 长文 Prefill（无 Tensor Core）**：实测确认无 `VK_KHR_cooperative_matrix`、FP16 为 **1× FP32 速率**（`10.14–10.66 TFLOPS`）、INT8 `DP4A` 为 `~2.2–3.6 TOPS`，该类场景仍等同于 **无 Tensor Core 的 GTX 1070–1080 / GTX 1660 Ti**。

### 4.2 当前 CUDA 可用边界（“轻量 CUDA 算子子集可用”，非完整生态）
- **✅ 已可用**：标准单文件/精简 `.cu` 算子（`__global__`/`__device__`/`__shared__`/`__syncthreads`/`__shfl_*_sync`/`float4`/`<<<grid,block,shmem,stream>>>`/`cudaMalloc`/`cudaMemcpy`/`cudaStream`），覆盖 EwokOS `kuda` 全部 46 个大模型推理算子。
- **❌ 暂不可用**：PyTorch (`torch.cuda`) / TensorRT / ComfyUI CUDA / vLLM / FlashAttention / 闭源 cuBLAS·cuDNN·cuFFT、复杂 C++ 模板库（CUTLASS/Thrust）、PTX 内联汇编、`wmma` 指令以及直接加载现成 NVIDIA `.cubin`/`.ptx` 二进制。

### 4.3 与本机 `Qwen4-35B-A3B`（`RX 6600 + DDR5`）对比及跨平台性
- **本机 macOS 跑 `Qwen4-35B-A3B`**：继续用无头 **RX 6600（Metal 3）+ 64 GB DDR5**（`22.1–23.1 t/s`，桌面零负担）更稳更实用；7G100 因当前承接双屏桌面（占用 ~3–4.5 GB 显存且共用 Ring0），单卡并未留出显著更多显存。**若在无头独占 11.4 GB 显存（如 Ubuntu 或换主显）或双卡 19.4 GB 跑 20B–32B 稠密模型场景下，7G100 的显存与 260 GB/s 带宽优势即可全面释放。**
- **Ubuntu / Windows 跨平台**：`.kfatbin` 内核为标准 Vulkan SPIR-V 字节码、三端二进制通用。已在 **Ubuntu 24.04.5 LTS（x86_64，GCC 13.3.0 + glibc 2.39 + `libvulkan-dev` + `glslc` + Mesa Lavapipe）** 实测一键脚本 `test-linux.sh` 全量构建通过（补齐了 `kudacc-cc` 自动探测 `g++`/`c++`、`-D_POSIX_C_SOURCE=200809L -D_DEFAULT_SOURCE`、`CFLAGS="-std=gnu99"`、`python3` 替代 `xxd`、`VK_API_VERSION_1_3`/portability 头文件宏保护及 GCC `-Wstringop-truncation` 零警告修复）；在真机或 VFIO 直通的 Ubuntu + 官方 `lisuangpu-dkms` 环境下即可直接对拍 7G100 原生 Linux 独立计算/DMA 队列。Windows 下补 ~60 行 Win32 进程/临时路径适配（或走 MSYS2/MinGW）即可直接对接 7G100 官方 Windows Vulkan 驱动。

---

## 5. 上游贡献与仓库分支状态

已向原仓库 `MisaZhu/ewokos.projects` 提交的两份纯通用、零 Lisuan 专有内容的上游 PR **均已合入 `upstream/main`**，并已完成本地分支同步与清理：

- **PR #22**（`fix/kudacc-glsl-subword-access`，**✅ 已合入 `f8bcd8fb`**）：https://github.com/MisaZhu/ewokos.projects/pull/22  
  修复 `kudacc/src/codegen/glsl.c` 中 `int8_t`/`int16_t` 缺符号扩展、`& 0xffu`/`& 0xffffu` 缺外层括号、`uint16_t` 读写移位误用 `(ba & 1u) * 16u`、以及 `elem_kind()` 错将 `KFE_CHAR`/`KFE_SHORT` 归类为 `KMETA_ELEM_INT` 等 4 处缺陷，并补充 `tests/test_codegen.c` `subword` 回归测试。
- **PR #24**（`perf/kuda-q8-q5-warp-gemv`，**✅ 已合入 `9aa0c2da`**）：https://github.com/MisaZhu/ewokos.projects/pull/24  
  将 `q8_0_gemv.cu` 与 `q5k_gemv.cu` 的 `kudacc` 路径由单线程逐字节扫描升级为匹配 `llm.c` / `packed_ops.c`（`N*32` 线程）的 grid-stride Warp-32 并行归约（`__shfl_down_sync`）。
- **上游同步与分支状态**（`/Users/q/Documents/GitHub/ewokos.projects`）：
  - `main` 已对齐 `upstream/main`（`9aa0c2da`，包含上游 PR #19 out-of-tree 构建、PR #21 46-API M0 合规测试 `a15dd97b`、PR #22、PR #23 Apache-2.0 协议对齐 `105d641d`、PR #24）；
  - 已清理本地已合入临时分支（`fix/kudacc-glsl-subword-access`、`perf/kuda-q8-q5-warp-gemv`），仅保留 `main` 与 `lisuan`；
  - **`lisuan` 分支**（`bdf8e355`）：已无冲突合入最新 `upstream/main`，相对上游仅保留纯 Vulkan 1.1 SPIR-V 后端与 `subgroupAdd` 自动归约 Pass 的 5 个文件差异（`+595/-10`），`make -C kudacc test` 4/4 全部通过，并软链供 `/Users/q/kudacc-vk-demo/ewokos.projects` 直接使用。

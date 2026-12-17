# Lisuan LX 7G100 创始版 — macOS 实测性能总览

> **整理日期**：2026-12-17  
> **实测平台**：Intel Core i9-12900K (16C/24T) · 64 GB DDR5-4800 · **砺算 LX 7G100 创始版**（PCI `4c54:5006`，48 CU / 12 GiB GDDR6，FW `v2.7.2_80a8b7`）· macOS 26.7.3 Tahoe (x86_64)  
> **驱动版本**：`LsDRM 1.3.61` · `LsGopFB 1.2.27` · `LsAccel 1.1.22` · `LsAudio 1.0.5` · `NVMTLDriver` + `libnvmtl_translate v3.2` + `libvulkan_lisuan`（Vulkan 1.3.246）  
> **数据原则**：本文所有指标均来自标准 Metal 3 / Metal 4 / Vulkan 1.3 / `llama.cpp` / Blender / VideoToolbox 实机黑盒实测，不采信未经实测的理论估算。

---

## 1. 一句话定位 & 对标显卡

| 场景类别 | 7G100 实测表现档位 | 对标 NVIDIA / 同机 AMD |
|---|---|---|
| **显存容量** | **`12 GiB` GDDR6**（Vulkan `11,707 MiB` / 可用 `~9.7–11.3 GiB`） | **RTX 3060 (12G) / RTX 2080 Ti (11G)**，领先 RX 6600 (8G) |
| **FP32 通用算力 + 显存带宽** | **`11.28 TFLOPS` FP32** + **`244–265 GB/s` 常规带宽**（量化访存最高 **`290.1 GB/s`**） | 算力对标 **GTX 1080 Ti / RTX 2080 Super**；有效带宽达 GDDR6 理论 `308 GB/s` 的 **86.1%**，对标 **RTX 4060 ~ 85% RTX 3060 12GB**，**领先同机 RX 6600 约 +25%–34%** |
| **实战 FP32 矩阵乘（双缓冲）** | **`4.18–4.41 TFLOPS`**（`SGEMM 2048³`） | **GTX 1660 Super / 接近 RTX 2060 非 Tensor FP32**，**追平并反超同代码 RX 6600 (`3.84–4.22 TF`)** |
| **Metal 3 / 3D 图形 / Blender / 桌面 / 视频** | **Geekbench 7 Metal `12,010`** · **Blender 5.2.1 Workbench 4K `355 ms/帧` / EEVEE 32-TAA `0.66 s/帧`** · 4K@120Hz+2K@60Hz · 4K10 HEVC/AV1 硬解 & 4K10 HEVC 硬编 | 日常 macOS 桌面、Blender Workbench/EEVEE、Godot 4 与 4K 视频硬编解流畅可用（不支持 VP8/VP9 硬解与 AV1 硬编；无专用硬件光追核心，Vulkan 光追走软件计算 BVH） |
| **AI 推理（`llama.cpp` / Ollama Vulkan）** | **无 Tensor Core** · 标准 Vulkan FP16 为 **1× FP32 速 (`10.7 TF`)** · **硬件 INT8 4×8 点积 `38.68 TOPS` (@ `1836 MHz`)** + `llama.cpp` 7G100 专属调优补丁 | `Auto Boost 1998 MHz` 下量化 Prefill 达 `q8_0` **`5.21 TF`** / `q4_0` **`4.95 TF`** / `q4_K` **`4.59 TF` (`176×`)** / `q6_K` **`3.66 TF`**；`n=1` Decode `q4_K` **`869 GF`**（`m=2048,k=4096`）；实跑 **`Qwen4:35b-a3b` `pp512 90.5 / tg64 24.4 t/s`**（单卡 **反超同机 RX 6600 Metal 3**）、**`qwen3-coder:30b` `pp512 132.2 / tg64 29.2–32.7 t/s`** |

---

## 2. 硬件层级与基础特性实测档案

| 硬件/驱动属性 | 实测值 | 工程意义与注意事项 |
|---|---|---|
| 核心频率 / GL2 缓存频率 | 常规 **`1836 MHz / 738 MHz`** · Auto Boost **`1998 MHz / 864 MHz`** | `LsDRM` 滞回自动调频（`Ring0 >= 50%` 持续 `>= 200 ms` 升频，空闲 `2.5 s` 回落）；连续烤 48 CU 满载 FP32 超过 5–6 秒会触发固件降频保护（`GPC ÷ 2`，桌面/带宽/LLM Decode 不触发）；MCU 温功传感器约 10–15 s 低频批量刷新 |
| 存储与缓存层级实测 | **片上共享内存**：每 CU 物理 `128 KiB`（16 Bank，延迟 `~56 cyc`；标准 Vulkan 接口暴露 `32 KiB/WG`）<br>**L1 缓存**：`64 KiB`（延迟 `~108 cyc`，64 B 缓存行）<br>**GL2 二级缓存**：全芯共享 `2 MiB`（延迟 `~300 cyc`）<br>**GDDR6 显存**：`12 GiB` / 192-bit（6 个 MHB 通道，理论 `308 GB/s`，访问延迟 `~508–556 cyc`） | 典型三级片上存储 + 6 通道 GDDR6 架构；高带宽访存需对齐 64 B 缓存行并尽量留在片上共享内存与 2 MiB GL2 局部窗口内，大流式吞吐已逼近 GDDR6 物理带宽上限 |
| PCIe 链路 | **PCIe Gen4 ×16**（`lnksta=1104`） | 物理链路满宽；单次 64 MB `cudaMemcpy` H2D `7.13–7.70 GB/s` / D2H `3.69 GB/s` |
| 显存堆与 BAR0 布局 | **Heap 0**：CPU 可见 BAR0 窗口（`DEVICE_LOCAL \| HOST_VISIBLE`，`LsDRM` 扣除显示缓冲、页表池与 `8 MiB` 同步保留后实际用户可用池约 **`~56 MiB`**）<br>**Heap 1**：`11,579 MiB` 独占 GDDR6（纯 `DEVICE_LOCAL`）<br>**Heap 2**：系统内存（`HOST_VISIBLE \| HOST_COHERENT \| HOST_CACHED`） | **关键避坑**：应用与计算大缓冲必须优先分配纯 `DEVICE_LOCAL`（Heap 1），避免挤占有限 BAR0 池；在 `NVMTLDriver` 中默认仅 `WindowServer` 使用 BAR0 Shared 池（`16 MiB` 上限），后台守护进程直走硬件嗅探系统内存 |
| Subgroup / Shared Memory | **`subgroupSize = 32`**（`ops = 0xff` 全支持）；标准 Vulkan `maxComputeSharedMemorySize = 32,768 B` | 与 32 宽执行粒度一致；在标准 Vulkan 路径下，跨通道 subgroup 归约/洗牌开销明显高于片上 Shared Memory，归约算子优先走 Shared Memory（[llama-cpp-lisuan-7g100-vulkan.patch](patches/llama-cpp-lisuan-7g100-vulkan.patch) 令 `n=1` Decode 提速 `+15%–61%`） |
| Vulkan 1.2 / 1.3 计算与光追扩展 | ✅ `shaderFloat16`、`shaderInt8`、`shaderFloat64`、`storageBuffer8BitAccess`、`storageBuffer16BitAccess`、`shaderIntegerDotProduct`、`bufferDeviceAddress`、`push_descriptor`<br>❌ 无 `VK_KHR_cooperative_matrix`<br>⚠️ 光追扩展（`ray_query` / `acceleration_structure` 等）为 **纯软件 Compute BVH** | 无专用硬件矩阵核心，且 **无专用硬件光追核心（0 RT Core）**（Vulkan 光追扩展由通用计算着色器执行软件 BVH 遍历实现）；支持原生 8/16-bit 显存加载、64-bit GPU 地址与原生硬件双精度浮点 |
| 队列族 | `QF 0`（图形+计算×8）、`QF 1`（DMA×8）、`QF 2`（异步计算×8） | macOS `LsDRM` 用户态提交统一走 **Ring0（`QF 0`）**，内核内部零拷贝/解块/换出走独立 **Ring1 GCE** |

---

## 3. Vulkan 1.3 通用计算与显存带宽实测

> 全部在标准 Vulkan 1.3 路径下、`Auto Boost 1998 MHz`（除特别标注 `1836 MHz` 项）与纯 `DEVICE_LOCAL` GDDR6 显存上实测，全程 `LsDRM` 零重置、零页错。明细见 [Lisuan-CUDA-kudacc-验证报告.md](Lisuan-CUDA-kudacc-验证报告.md)。

| 基准项 | **Lisuan 7G100 (`1998 MHz`)** | **同机 AMD RX 6600 (MoltenVK)** | 说明 |
|---|---:|---:|---|
| **FP32 峰值 FMA ALU** (`17.18 GF`) | **`11.22–11.28 TFLOPS`** | `4.46 TFLOPS`\* | 双倍工作量线性验通，硬件融合乘加 |
| **FP64 峰值 `double fma()`**（常规 `1836 MHz`） | **`81.44 GFLOPS`** | — | 原生硬件 IEEE-754 双精度浮点（`max_abs_err = 0.000e+00`，`1/128` FP32 速率，理论 `88.13 GF` 的 **92.4%**） |
| **FP16 峰值 `f16vec2` ALU** (`17–34 GF`) | **`10.14–10.66 TFLOPS`** | — | 标准 Vulkan 路径实测为 1× FP32 速率（主要收益为减半显存占用与带宽压力） |
| **INT8 4×8 硬件点积** (`dotPacked4x8EXT`) & `llama.cpp` MMQ | **`3.20 TOPS`**（软件展开基线）<br>**`38.68 TOPS`**（**硬件整数点积** @ `1836 MHz`）<br>**`4.59–5.21 TFLOPS`**（`llama.cpp` `n=512` @ `Auto Boost 1998 MHz`） | — | `libvulkan_lisuan.dylib` 启用 `VK_KHR_shader_integer_dot_product`（`LS_VK_DISABLE_HW_DP4A=1` 一键回退），配合 [llama-cpp-lisuan-7g100-vulkan.patch](patches/llama-cpp-lisuan-7g100-vulkan.patch) 禁掉高溢写 `128×128` `L` 瓦片改走 `64×64` `M` 瓦片：`n=512` Prefill 达 `q4_K` **`0.57 → 4.29–4.59 TF` (`+7.5×–8.0×`, 较基线 `164–176×`)**、`q4_0` **`1.71 → 4.74–4.95 TF` (`+2.8×–2.9×`)**、`q8_0` **`5.21 TF`**、`q5_K` **`4.25 TF`**、`iq4_nl` **`4.09 TF`**、`q6_K` **`3.66 TF`** |
| **GDDR6 显存复制** (`float4 Copy`, 128–256 MB RW) | **`244.4–246.9 GB/s`** (`0.549 ms`) | `195.2 GB/s` (`0.688 ms`) | **7G100 快 +25%–26%** |
| **GDDR6 STREAM Triad** (`float4×2`, 384 MB RW) | **`265.25 GB/s`**（`float1` `232.9 GB/s`） | `198.0 GB/s` | **GDDR6 308 GB/s 理论峰值的 86.1%**（**7G100 快 +34%**） |
| **LLM FP32 GEMV** (`4096×4096`, `KUstream`) | **`259.9 GB/s`** (`0.258 ms/op`) | `195.5 GB/s` (`0.343 ms/op`) | **7G100 快 +33%** |
| **量化 `Q8_0×Q8_1` Packed** (`4096²`, Vulkan 1.3) | **`237.0–266.4 GB/s`**（常规）<br>**`290.1 GB/s`**（硬件整数点积，`0.065 ms/op`） | `321.3 GB/s` (`0.059 ms/op`) | 误差 `3.1e-5`，触及 GDDR6 + GL2 缓存上限 |
| **原生 144B GGUF `Q4_K` GEMV** (`4096²`) | **`106.0–107.9 GB/s`** (`0.088 ms/op`) | `121.6–125.2 GB/s` (`0.076 ms/op`) | 误差 `1.2e-4`，零改动 GGUF 磁盘格式 |
| **实战矩阵乘 `SGEMM 2048³`**（双缓冲, 32 KB SMEM） | **`4.18–4.41 TFLOPS`** (`3.89 ms`) | `3.84–4.22 TFLOPS` (`4.07 ms`) | 误差 `5.0e-9`，**反超同代码 RX 6600**；Warp-Tiled 零 Bank 冲突版本在常规 `1836 MHz` 即达 **`4.40 TFLOPS`**（`err=0.0`） |
| **`rmsnorm 64×4096`**（标准 Vulkan subgroup 洗牌） | **`30.8–36.6 µs/op`** (`58–69 GB/s`) | `12.2–13.6 µs/op` (`155–174 GB/s`) | 标准 Vulkan 路径下 subgroup 洗牌开销高于 Shared Memory 归约，改用片上 Shared Memory 归约可显著提速 |
| **PCIe `cudaMemcpy` H2D / D2H** (`64 MB`) | **`7.13–7.70 / 3.69 GB/s`** | `6.21 / 5.91 GB/s` | 7G100 走单次 64 MB 大 DMA；RX 6600 走 8 MB 乒乓流水 |
| **Kernel 发射延迟**（批提交 / 同步往返） | **`5.2 µs` / `76–90 µs`** | `1.8 µs` / `118.7 µs` | 同步往返延迟 7G100 低于 MoltenVK |
| **持久化磁盘着色器缓存**（`ls-vk-bridge`） | **Blender 5.2 EEVEE 105 核：`5,820 ms → 20.7 ms` (`281×`，总耗时 `9.29 → 5.13 s`)**<br>**`llama.cpp Q4_K` 22 核：`9,449 ms → 4.9 ms` (`1,928×`)**<br>**`test_kuda_vk` 15 核：`311 ms → 0.95 ms` (`327×`)** | — | 普通用户态默认启用（`~/Library/Caches/lisuan-vk-sc/`，98 个 EEVEE 核仅占 `1.2 MiB`），系统守护进程 `UID<500` 默认绕过，`LS_VK_DISABLE_SC_CACHE=1` 一键回退；支持图形与计算全管线及 SHA-256 篡改自愈 |

\* RX 6600 理论 FP32 为 `8.93 TFLOPS`，在 MoltenVK 下普通 `a*b+c` 未融合为单周期 FMA 故测得半速 `4.46 TFLOPS`。

---

## 4. Metal 3 / Metal 4、Blender 5.2 与桌面合成实测

> 明细见 [README.md](README.md) 与 [macOS 26优化待办.md](macOS%2026优化待办.md)。

| 测试项 | 优化前基线 | **当前实测结果** | 备注 |
|---|---:|---:|---|
| **Geekbench 7 Metal** | — | **`12,010`** | Metal 3 / Metal 4 / OpenCL / MetalFX 全通 |
| **4K RT 写带宽（DCC/CF + 64 KiB 大页）** | — | **最高 `419 GB/s`** | 64 KiB 显存大页在硬件 DCC/CF 基础上再提 `+9.8% ~ +15.6%` |
| **WindowServer 桌面合成（4K+2K 双屏）** | `62.4 FPS` | **`146.4 FPS`** | 2D Tiled 跨进程 `IOSurface` 零拷贝 + Ring1 GCE 解块 + P1-3 异步表面同步；CPU `-64%`、GPU `-85%`、Ring0 `-59.6%`、`waitUntilCompleted` `443 → 0` |
| **Metal 3 桌面多进程常驻内存（16 守护进程直载 A/B）** | `77.65 MiB/进程`<br>（`16/16` 占 BAR0） | **`45.62 MiB/进程` (`−41.3%`)**<br>（`0/16` 占 BAR0） | `NVMTLDriver` BAR0 按进程门控（默认仅 `WindowServer` 启用，`16 MiB` 上限）+ SysMem 缓冲池 **`2 → 8 → 32 MiB` 渐进扩容**（单进程省 **`32.0 MiB` RSS**，按 54 桌面进程折合省 **`~1.73 GiB`** 并彻底释放 BAR0 池；复现工具见 [ls_metal_multiproc_footprint.m](tools/ls_metal_multiproc_footprint.m)） |
| **Chrome WebGL Aquarium（10,000 鱼）** | `10 FPS` | **`60 FPS` (`6.0×`)** | 满帧运行 |
| **Metal 10k Draw-Call 压测** | `12.6 FPS` | **`132.2 FPS` (`10.5×`)** | 四波高 Draw-Call 优化（分级精简描述符 + 增量绑定 + 零 ARC 异步提交） |
| **Metal 4 热路径推表** | Metal 3 基线 | **Compute `3.8–4.1×` / Render `14.5–16.1×`** | `test_metal4` 20/20 PASS |
| **Blender 5.2.1 LTS — Workbench（Metal 3）** | 挂死 / 报错 | **4K (`3840×1944`) 热渲染均速 `355 ms/帧`**<br>1280×720 同进程连跑 **`2.26 s`** | 原生无环境变量启动，含选中叠加层、2K 贴图 mipmap 与复杂重型工程 `cube_diorama.blend` 零错误 |
| **Blender 5.2.1 LTS — EEVEE（Metal 3）** | 编译崩溃 / 超时 | **1280×720 32-TAA PBR + 阴影热帧 `0.66 s`**<br>16-TAA 连跑 **`5.40 s`** | 配合 [translator-blender-workbench-eevee.patch](patches/translator-blender-workbench-eevee.patch) 511/511 着色器通过 `spirv-val`，全程 `reset_count +0`；注：**Blender 5.x Cycles Metal** 在上游硬编码仅放行 Apple Silicon 统一内存 GPU，Intel x86_64 独显（含 RX 6600 与 7G100）均被上游主动跳过 |
| **多屏显示规格** | — | **4K@120Hz (HBR3+DSC) + 2K@60Hz** | 支持 DP VRR (48–120 Hz)、HDR10、VESA Full Range、热插拔与 S3 睡眠唤醒 |

---

## 5. AI 大模型推理实测（`llama.cpp` / Ollama Vulkan）

> 明细见 [lisuan_ai.md](lisuan_ai.md) 与 [patches/llama-cpp-lisuan-7g100-vulkan.patch](patches/llama-cpp-lisuan-7g100-vulkan.patch)。

| 测试项 | 配置 | 实测性能 | 备注 |
|---|---|---:|---|
| **`ggml-vulkan` 算子正确性回归** (`Vulkan0`) | `MUL_MAT` / `MUL_MAT_ID` / `RMS_NORM` / `FLASH_ATTN_EXT (hsk=192..576)` | **`633/633` · `274/274` · `121/121` · `1,338/1,338` PASS** | 全程 `lsdrm_reset_count +0`、`mhb_pf=0`（覆盖 DeepSeek MLA 576/512、Mistral4 MLA 320/256、`kv=65536`、`Q8_0`/`BF16`/sinks/sparse） |
| **`ggml-vulkan` 量化单算子（`Auto Boost 1998 MHz`）** | `q4_K` `n=512` / `n=1` (`m=2048,k=4096`) / Router `f32` (`m=128,k=2048`) | **`4.59 TF` · `869 GF (19.3 µs)` · `75.2 µs (2.43×)`** | 禁高溢写 `L` 瓦片 + 切换 Shared Memory 归约 + 调优 `DMMV_WG_SIZE_LARGE` 与 `MMVQ` 阈值 |
| **Ollama `Qwen2.5-0.5B-Q4_K_M`** | 7G100 `100% GPU` (483 MB) | **Prefill `510.5 tok/s` · Decode `39.0–47.6 tok/s`** | 对比 12900K 24 线程 CPU：`430.9` / `26.4–28.5 tok/s` |
| **`Qwen4:35b-a3b`（`33.59 GiB`, `qwen4exp`, Q4_K_M）** | 7G100 `Vulkan0` `-ngl 1 / 8 -fa 1` (`-lm none -t 16`) | **`pp512 86.35 / 90.53 t/s` · `tg64 24.38 / 20.53 t/s`** | 修复 `op_offload` 调度器 Bug + FA/Decode 调优后 `tg64` 提速 **`+52%–76%`**，**`-ngl 1` 与 `-ngl 8` 在 `pp512` 与 `tg64` 上双双反超同机 RX 6600 Metal 3（`66.77–69.67 / 20.80–21.64 t/s`）**；双卡 `MTL0/Vulkan0 -ngl 20 -ts 14/6 -fa 0` 达 `pp512 52.45 / tg64 20.04 t/s`（`+20.7%`） |
| **`qwen3-coder:30b`（`17.28 GiB`, `qwen3moe`, Q4_K_M）** | 7G100 `Vulkan0` `-ngl 1 / 8 -fa 1` (`-lm none -t 16`) | **`pp512 132.22 / 129.04 t/s` · `tg64 29.24–32.74 / 26.80 t/s`** | `-ngl 8` `tg64` 由 `13.55 → 26.80 t/s`（**`+97.8%` 近翻倍**）；双卡 `MTL0/Vulkan0 -ngl 30 -ts 20/10 -fa 0` `tg64` 由 `17.62 → 26.25 t/s`（**`+49.0%`**） |

---

## 6. 视频硬件编解码（VPU：VC9000D / VC9000E）实测

> 通过 `liblsvt_h264.dylib` 自动注册至 macOS VideoToolbox（`max_diff = 0` 比特一致），支持 **4K10 硬解 + 4K 硬编 + 3D 合成三路并发零卡顿**。

| 功能 | 编码格式与规格 | 实测吞吐 | 硬件限制说明 |
|---|---|---:|---|
| **硬件解码 (VC9000D)** | H.264 4K | **`60.4 FPS`** | 硬件与官方用户态解码库 **不支持 VP8 / VP9 硬解** |
| **硬件解码 (VC9000D)** | HEVC 4K Main10 (10-bit) | **`75.7 FPS`** | NV12 / P010 输出与软解 0 误差 |
| **硬件解码 (VC9000D)** | AV1 4K 10-bit | **`53.7 FPS`** | — |
| **硬件编码 (VC9000E)** | H.264 1080p BGRA 录屏 | **`224.6 FPS`** | 官方用户态编码库 **未开放 AV1 硬编** |
| **硬件编码 (VC9000E)** | HEVC Main 4K (NV12 / BGRA) | **`86.7 / 77.9 FPS`** | — |
| **硬件编码 (VC9000E)** | HEVC Main10 4K 10-bit P010 | **`80.3 FPS`** | 支持 `x420` / `l10r` / `BGRA` 输入 |

---

## 7. 关键性能陷阱与使用建议（速查）

1. **显存分配避开受限 BAR0 池**：任何 Vulkan/计算程序分配 GPU 缓冲应优先纯 `DEVICE_LOCAL`（Heap 1, `~11.3 GiB`），切勿把大缓冲塞进 CPU 可见 BAR0 窗口（`LsDRM` 用户可用池约 `~56 MiB`）；`NVMTLDriver` 默认仅对 `WindowServer` 开放 BAR0 Shared 缓冲（`16 MiB` 上限），按需可用 `NVMTL_SHARED_VRAM=1` 或 `NVMTL_BAR1_BUDGET_MB=N` 覆写。
2. **重负载长计算开启 `Auto Boost`**：在 `LisuanMonitor.app` 开启 `Auto`（`debug.lsdrm_auto_boost=1`），持续负载 > 200 ms 自动拉起 `1998 MHz / GL2 864 MHz`（+10% ~ +16%），空闲 2.5 s 自动回落静音。
3. **重预填充防止 5 秒 Watchdog**：在 macOS `llama.cpp` Vulkan 下使用 7G100 做大上下文预填充时，建议加 `-fit off -ub 32`（或 `64`）避免单次 `vkQueueSubmit` 超时。
4. **Intel 12–14 代（Alder Lake+）宿主机高并发避坑**：在 macOS 26 混合架构（P+E 核）上执行 24 线程满载 CPU+GPU 并发压测时，XNU 调度器深 C-State 唤醒路径可能触发与显卡驱动无关的内核 Panic（`recount_current_processor_usage`）；建议压测/推理工具限制线程数（如 `llama.cpp -t 4..16`）或在 BIOS 关闭深 C-State（C6+）。
5. **驱动回归一键自检**：
   - 计算回归：在 [kudacc-vk-demo](kudacc-vk-demo) 目录运行 `make test-lisuan` 快速验证 15 个计算着色器；
   - 桌面多进程占用回归：编译并运行 [tools/ls_metal_multiproc_footprint.m](tools/ls_metal_multiproc_footprint.m) 验证 16 并发桌面守护进程的 BO / CPU 映射 / RSS 与 GPU 零错误。

---

## 8. 关联详细文档索引

- 驱动全栈说明与图形/VPU 总览：[README.md](README.md)
- macOS 26 优化台账与后续可扩展研究路线：[macOS 26优化待办.md](macOS%2026优化待办.md)
- CUDA 算子编译与通用计算验证报告：[Lisuan-CUDA-kudacc-验证报告.md](Lisuan-CUDA-kudacc-验证报告.md)
- 显卡硬件、显存物理布局与渲染管线科普：[Lisuan-显卡与显存原理科普.md](Lisuan-显卡与显存原理科普.md)
- Ollama / `llama.cpp` Vulkan 适配与补丁：[lisuan_ai.md](lisuan_ai.md)
- 历史全版本优化台账（macOS 15）：[Lisuan-待办与优化清单.md](Lisuan-待办与优化清单.md)

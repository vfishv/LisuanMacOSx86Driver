# Lisuan LX 7G100 创始版 — macOS 实测性能总览

> **整理日期**：2026-12-14  
> **实测平台**：Intel Core i9-12900K (16C/24T) · 64 GB DDR5-4800 · **砺算 LX 7G100 创始版**（PCI `4c54:5006`，48 CU / 12 GiB GDDR6，FW `v2.7.2_80a8b7`）· macOS 26.7.3 Tahoe (x86_64)  
> **驱动版本**：`LsDRM 1.3.60` · `LsGopFB 1.2.27` · `LsAccel 1.1.22` · `LsAudio 1.0.5` · `NVMTLDriver` + `libnvmtl_translate v3.2` + `libvulkan_lisuan`（Vulkan 1.3.246）  
> **数据原则**：本文所有指标均来自本机实机测量，不采信未经实测的理论估算。

---

## 1. 一句话定位 & 对标显卡

| 场景类别 | 7G100 实测表现档位 | 对标 NVIDIA / 同机 AMD |
|---|---|---|
| **显存容量** | **`12 GiB` GDDR6**（Vulkan `11,707 MiB` / 可用 `~9.7–11.3 GiB`） | **RTX 3060 (12G) / RTX 2080 Ti (11G)**，领先 RX 6600 (8G) |
| **FP32 通用算力 + 显存带宽** | **`11.28 TFLOPS` FP32 + `244–260 GB/s` 带宽**（量化最高 `290 GB/s`） | 算力对标 **GTX 1080 Ti / RTX 2080 Super**；有效带宽对标 **RTX 4060 ~ 85% RTX 3060 12GB**，**领先同机 RX 6600 约 +25%–33%** |
| **实战 FP32 矩阵乘（手写双缓冲）** | **`4.18–4.41 TFLOPS`**（`SGEMM 2048³`） | **GTX 1660 Super / 接近 RTX 2060 非 Tensor FP32**，**已追平/反超同代码 RX 6600 (`3.84–4.22 TF`)** |
| **3D 图形 / 桌面 / 视频硬编解** | **Geekbench 7 Metal `12010`** · 4K@120Hz+2K@60Hz · 4K10 HEVC/AV1 硬解 & 4K10 HEVC 硬编 | 日常 macOS 桌面与 4K 视频剪辑/硬编解流畅可用（不支持 VP8/VP9 硬解与 AV1 硬编） |
| **AI 推理 / 量化 Prefill & Decode** | **无 Tensor Core** · FP16 **1× FP32 速 (`10.7 TF`)** · **INT8 `DP4A` 原生解锁 (`38.68 TOPS` @ `1836 MHz`)** + `llama.cpp` 7G100 专属调优 | `Auto Boost 1998 MHz` 下量化 Prefill 达 `q8_0` **`5.21 TF`** / `q4_0` **`4.95 TF`** / `q4_K` **`4.59 TF` (`176×`)** / `q5_K` **`4.25 TF`** / `iq4_nl` **`4.09 TF`** / `q6_K` **`3.66 TF`**；`n=1` Decode `q4_0` **`531 GF`** / `q4_K` **`419 GF`** / `q8_0` **`398 GF` (`212 GB/s`)** |

---

## 2. 硬件底层特性实测档案（Vulkan 1.3.246 探针）

| 硬件/驱动属性 | 实测值 | 工程意义与注意事项 |
|---|---|---|
| 核心频率 / GL2 缓存频率 | 常规 **`1836 MHz / 738 MHz`** · Auto Boost **`1998 MHz / 864 MHz`** | `LsDRM` 滞回自动调频（`Ring0 >= 50%` 持续 `>= 200 ms` 升频，官方 Windows 唯一开放提频档位）；连续烤 48 CU 满载 FMA 超过 5–6 秒会触发固件 `GPC ÷ 2`（`999 / 904 MHz`）功率/电流保护（桌面/带宽/LLM Decode 不触发）；MCU 温功传感器约 10–15 s 低频批量刷新 |
| PCIe 链路 | **PCIe Gen4 ×16**（`lnksta=1104`） | 物理链路满宽；单次 64 MB `cudaMemcpy` H2D `7.7 GB/s` / D2H `3.7 GB/s` |
| 显存堆结构（3 个 Heap） | **Heap 0**：`128 MiB` BAR1（`DEVICE_LOCAL \| HOST_VISIBLE`）<br>**Heap 1**：`11,579 MiB` 独占 GDDR6（纯 `DEVICE_LOCAL`）<br>**Heap 2**：`32,768 MiB` SysMem | **关键坑点**：分配 GPU 缓冲必须避开 128 MiB BAR1，优先纯 `DEVICE_LOCAL`，否则溢出到 SysMem 带宽暴跌至 `15 GB/s` |
| Subgroup / Shared Memory | **`subgroupSize = 32`**，`ops = 0xff`（`arith`/`shuffle`/`ballot`/`quad` 全支持）；`maxSharedMem = 32,768 B` | 与 NVIDIA warp=32 同宽，但 **ISA 实证无硬件并行跨通道洗牌指令**（仅标量 `MOVLN`）：`subgroupAdd` 展开为 ~180 条串行指令、`subgroupShuffle` 退化为 32 轮瀑布循环，归约算子优先走 Shared Memory（[llama-cpp-lisuan-7g100-vulkan.patch](patches/llama-cpp-lisuan-7g100-vulkan.patch) 令 `n=1` Decode 提速 `+15%–61%`） |
| Vulkan 1.2 / 1.3 计算扩展 | ✅ `shaderFloat16`、`shaderInt8`、`storageBuffer8BitAccess`、`storageBuffer16BitAccess`、`shaderIntegerDotProduct`、`bufferDeviceAddress`、`push_descriptor`<br>❌ 无 `VK_KHR_cooperative_matrix` | 确认无硬件矩阵核心扩展；支持原生 8-bit/16-bit 显存加载与 64-bit GPU 地址 |
| 队列族 | `QF 0`（图形+计算×8）、`QF 1`（DMA×8）、`QF 2`（异步计算×8） | 当前 macOS `LsDRM` 用户态提交统一走 **Ring0（`QF 0`）**，内核内部拷贝走 **Ring1 GCE** |

---

## 3. 通用计算与轻量 CUDA（`kudacc-vk` / Vulkan 1.3）实测

> 全部在 `Auto Boost 1998 MHz`、纯 `DEVICE_LOCAL` GDDR6 显存下实测，全程 `LsDRM` 零重置、零页错。明细见 [Lisuan-CUDA-kudacc-验证报告.md](Lisuan-CUDA-kudacc-验证报告.md)。

| 基准项 | **Lisuan 7G100 (`1998 MHz`)** | **同机 AMD RX 6600 (MoltenVK)** | 说明 |
|---|---:|---:|---|
| **FP32 峰值 FMA ALU** (`17.18 GF`) | **`11.22–11.28 TFLOPS`** | `4.46 TFLOPS`\* | 双倍工作量线性验通，硬件自动融合 FMA |
| **FP16 峰值 `f16vec2` ALU** (`17–34 GF`) | **`10.14–10.66 TFLOPS`** | — | **实测 1× FP32 速率**（ISA 铁证：`G100TargetLowering` 把 `v2f16` 绑定到 2 个 32-bit `F32` CRF、`FMA.hp` 仅单标量 16-bit 精度、`mapDot2AddHalfInsts` 显式转 FP32 FMA 且 `libSC.so` 0 处生成 `0x0e DP2A`；仅省显存/带宽，无 2× FP16 ALU） |
| **INT8 `DP4A` 峰值** (`dotPacked4x8EXT`) & `llama.cpp` MMQ | **`3.20 TOPS`**（原厂软件展开）<br>**`38.68 TOPS`**（**原生 `DP4A`** @ `1836 MHz`）<br>**`4.59–5.21 TFLOPS`**（`llama.cpp` `n=512` @ `Auto Boost 1998 MHz`） | — | **`libvulkan_lisuan.dylib` 生产级透明接通 + [llama-cpp-lisuan-7g100-vulkan.patch](patches/llama-cpp-lisuan-7g100-vulkan.patch)（15 行 `0x4c54` 专属调优）**：① 常规 `1836 MHz` 标准 `dotPacked4x8EXT` 实测 **`38.68 TOPS` (`12.1×`, `bad=0`)**，并修复 `libSC.so` `shl i16` 误编译（解锁 `Q6_K`）；② 禁掉撞 `MaxCrf=190` 墙致 329–539 次溢写的 `128×128` `L` 瓦片后，`Auto Boost 1998 MHz` 同频 A/B 下 `n=512` Prefill 达 `q4_K` **`0.57 → 4.29–4.59 TF` (`+7.5×–8.0×`, 较原厂 `164–176×`)**、`q4_0` **`1.71 → 4.74–4.95 TF` (`+2.8×–2.9×`)**、`q8_0` **`5.21 TF`**、`q5_K` **`4.25 TF`**、`iq4_nl` **`4.09 TF`**、`q6_K` **`3.66 TF`**；③ `mul_mat_vec` 切回 SHMEM 归约并设 2 行/warp 后，同频 `n=1` Decode 全面反超原厂（`q4_0` **`531.4 GF` `+37.5%`**、`q4_K` **`401.5–419.4 GF` `+51%–61%`**、`q5_K` **`339.3 GF` `+37.6%`**、`q8_0` **`398.3 GF` `212 GB/s`**）；全量回归 **`1,505/1,505` PASS**，`LS_VK_DISABLE_HW_DP4A=1` 一键回退 |
| **GDDR6 显存复制** (`float4 Copy`, 128 MB RW) | **`244.4 GB/s`** (`0.549 ms`) | `195.2 GB/s` (`0.688 ms`) | **7G100 快 +25%** |
| **GDDR6 STREAM Triad** (`float1`, 192 MB RW) | **`231.9–232.9 GB/s`** | `198.0 GB/s` | **7G100 快 +18%** |
| **LLM FP32 GEMV** (`4096×4096`, `KUstream`) | **`259.9 GB/s`** (`0.258 ms/op`) | `195.5 GB/s` (`0.343 ms/op`) | **7G100 快 +33%** |
| **纯 CUDA `Q8_0×Q8_1` Packed** (`4096²`, `subgroupAdd`) | **`237.0–266.4 GB/s`** (`0.071 ms/op`) | `321.3 GB/s` (`0.059 ms/op`) | 误差 `3.1e-5` |
| **VK 1.3 原生 `DP4A` `Q8_0×Q8_1`** (`4096²`) | **`290.1 GB/s`** (`0.065 ms/op`) | — | 误差 `3.1e-5`，触及 GDDR6 + GL2 缓存上限 |
| **纯 CUDA 原生 144B GGUF `Q4_K`** (`4096²`) | **`106.0–107.9 GB/s`** (`0.088 ms/op`) | `121.6–125.2 GB/s` (`0.076 ms/op`) | 误差 `1.2e-4`，零改动 GGUF 磁盘格式 |
| **实战矩阵乘 `SGEMM 2048³`** (`db16 swz`, 32 KB SMEM) | **`4.18–4.41 TFLOPS`** (`3.89 ms`) | `3.84–4.22 TFLOPS` (`4.07 ms`) | 误差 `5.0e-9`，**反超同代码 RX 6600**；按 ISA 改写为 **Warp-Tiled 零 Bank 冲突 + `As` 向量读** 后，仅在常规 `1836 MHz` 即达 **`4.40 TFLOPS`**（较基线 `4.01 TF` **+9.7%** 峰值 / **+13.4%** 均值，`err=0.0`） |
| **`rmsnorm 64×4096`** (`×50 KUstream`) | **`30.8–36.6 µs/op`** (`58–69 GB/s`) | `12.2–13.6 µs/op` (`155–174 GB/s`) | ISA 实证根因：kernel 用 `__shfl_down_sync`，7G100 无硬件并行洗牌，编译为 5 轮×32 迭代串行 `MOVLN` 瀑布循环（换 Shared Memory 归约即可消除） |
| **PCIe `cudaMemcpy` H2D / D2H** (`64 MB`) | **`7.13–7.70 / 3.69 GB/s`** | `6.21 / 5.91 GB/s` | 7G100 走单次 64 MB 大 DMA；RX 6600 走 8 MB 乒乓流水 |
| **Kernel 发射延迟**（批提交 / 同步往返） | **`5.2 µs` / `76–90 µs`** | `1.8 µs` / `118.7 µs` | 同步往返 7G100 低于 MoltenVK |

\* RX 6600 理论 FP32 为 `8.93 TFLOPS`，在 MoltenVK 下普通 `a*b+c` 未融合为单周期 FMA 故测得半速 `4.46 TFLOPS`。

---

## 4. 3D 图形、Metal 与桌面合成实测

> 明细见 [README.md](README.md) 与 [Lisuan-待办与优化清单.md](Lisuan-待办与优化清单.md)。

| 测试项 | 优化前基线 | **当前实测结果** | 备注 |
|---|---:|---:|---|
| **Geekbench 7 Metal** | — | **`12,010`** | Metal 3 / Metal 4 / OpenCL / MetalFX 全通 |
| **4K RT 写带宽（DCC/CF + 64 KiB 大页）** | — | **最高 `419 GB/s`** | 64 KiB 大页在 DCC 基础上再提 `+9.8% ~ +15.6%` |
| **WindowServer 桌面合成（4K+2K 双屏）** | `62.4 FPS` | **`146.4 FPS`** | 2D Tiled 跨进程 `IOSurface` + Ring1 GCE 解块；CPU `-64%`、GPU `-85%`、Ring0 `-59.6%` |
| **Chrome WebGL Aquarium（10,000 鱼）** | `10 FPS` | **`60 FPS` (`6.0×`)** | 满帧运行 |
| **Metal 10k Draw-Call 压测** | `12.6 FPS` | **`132.2 FPS` (`10.5×`)** | 四波高 Draw-Call 优化（精简描述符 + 增量绑定 + 零 ARC 异步提交） |
| **Metal 4 热路径推表** | Metal 3 基线 | **Compute `3.8–4.1×` / Render `14.5–16.1×`** | `test_metal4` 20/20 PASS |
| **多屏显示规格** | — | **4K@120Hz (HBR3+DSC) + 2K@60Hz** | 支持 DP VRR (48–120 Hz)、HDR10、VESA Full Range、热插拔与 S3 睡眠唤醒 |

---

## 5. AI 大模型推理实测（Ollama / `llama.cpp`）

> 明细见 [lisuan_ai.md](lisuan_ai.md) 与 `/Users/q/llama.cpp/LOCAL-GUIDE-Qwen4-RX6600.md`。

| 测试项 | 配置 | 实测性能 | 备注 |
|---|---|---:|---|
| **`ggml-vulkan` 算子正确性** (`Vulkan0`) | 17 种浮点/量化 `MUL_MAT` | **217/217 PASS** | 修复 `libSC.so` 有符号 `unpack8(int32)` 缺陷后全通 |
| **`ggml-vulkan` `MUL_MAT(q4_K)` 单行/小 batch** | `m=4096, n=1..3, k=14336` | **`471.9–516.6 GFLOPS`** (`248.9–682.1 µs`) | — |
| **`ggml-vulkan` `MUL_MAT(q4_K)` 大 batch 预填充** | `m=4096, n=512, k=14336` | **`712.77 GFLOPS` (`84.36 ms`)** | 修复 `mul_mm.comp` 寄存器溢出前仅 `26.23 GFLOPS`（**提速 27.2×**） |
| **Ollama `Qwen2.5-0.5B-Q4_K_M`** | 7G100 `100% GPU` (483 MB) | **Prefill `510.5 tok/s` · Decode `39.0–47.6 tok/s`** | 对比 12900K 24 线程 CPU：`430.9` / `26.4–28.5 tok/s` |
| **本机跑 `Qwen4-35B-A3B` (33.6 GiB) 选型结论** | macOS 双屏在 7G100、RX 6600 无头 | **推荐 `RX 6600 Metal 3 + DDR5`：`pp256 = 63.8 t/s`、`tg = 22.1–23.1 t/s`** | 7G100 因承接双屏桌面（占 ~3–4.5 GB 且共用 Ring0），单卡留余显存与无头 RX 6600 相近；**无头独占 7G100（11.4 GB）或双卡 Vulkan（19.4 GB 跑 20B–32B 稠密模型）时 7G100 优势才彻底释放** |

---

## 6. 视频硬件编解码（VPU：VC9000D / VC9000E）实测

> 通过 `liblsvt_h264.dylib` 自动注册至 macOS VideoToolbox（`max_diff = 0` 比特一致），支持 **4K10 硬解 + 4K 硬编 + 3D 合成三路并发零卡顿**。

| 功能 | 编码格式与规格 | 实测吞吐 | 硬件限制说明 |
|---|---|---:|---|
| **硬件解码 (VC9000D)** | H.264 4K | **`60.4 FPS`** | 硅片与官方闭源 UMD **不支持 VP8 / VP9 硬解** |
| **硬件解码 (VC9000D)** | HEVC 4K Main10 (10-bit) | **`75.7 FPS`** | NV12 / P010 输出与软解 0 误差 |
| **硬件解码 (VC9000D)** | AV1 4K 10-bit | **`53.7 FPS`** | — |
| **硬件编码 (VC9000E)** | H.264 1080p BGRA 录屏 | **`224.6 FPS`** | 官方 `gf_drv_video.so` **未开放 AV1 硬编** |
| **硬件编码 (VC9000E)** | HEVC Main 4K (NV12 / BGRA) | **`86.7 / 77.9 FPS`** | — |
| **硬件编码 (VC9000E)** | HEVC Main10 4K 10-bit P010 | **`80.3 FPS`** | 支持 `x420` / `l10r` / `BGRA` 输入 |

---

## 7. 关键性能陷阱与使用建议（速查）

1. **显存分配避开 BAR1（128 MiB）**：任何 Vulkan/计算程序分配显存应优先纯 `DEVICE_LOCAL`（Heap 1, 11.3 GiB），切勿把大缓冲塞进 `DEVICE_LOCAL | HOST_VISIBLE`（Heap 0, 仅 128 MiB）。
2. **重负载长计算开启 `Auto Boost`**：在 `LisuanMonitor.app` 开启 `Auto`（`debug.lsdrm_auto_boost=1`），持续负载 > 200 ms 自动拉起 `1998 MHz / GL2 864 MHz`（+10%~16%），空闲 2.5 s 自动回落静音。
3. **重预填充防止 5 秒 Watchdog**：在 macOS `llama.cpp` Vulkan 下使用 7G100 做大上下文预填充时，建议加 `-fit off -ub 32`（或 `64`）避免单次 `vkQueueSubmit` 超时。
4. **驱动回归一键自检**：修改 `LsDRM` / `ls-vk-bridge` 后，执行 `make -C /Users/q/kudacc-vk-demo test-lisuan` 可在 1 秒内完成 15 个真实计算着色器的硬件回归。

---

## 8. 关联详细文档索引

- 驱动全栈说明与图形/VPU 总览：[README.md](README.md)
- macOS 26 优化台账与后续可扩展研究路线：[macOS 26优化待办.md](macOS%2026优化待办.md)
- CUDA 算子编译、微架构摸底与优化详情：[Lisuan-CUDA-kudacc-验证报告.md](Lisuan-CUDA-kudacc-验证报告.md)
- 显卡硬件、显存物理布局与 ISA 原理科普：[Lisuan-显卡与显存原理科普.md](Lisuan-显卡与显存原理科普.md)
- Ollama / `llama.cpp` Vulkan 适配与补丁：[lisuan_ai.md](lisuan_ai.md)
- Qwen4-35B-A3B 一键启动与双卡指南：`/Users/q/llama.cpp/LOCAL-GUIDE-Qwen4-RX6600.md`
- 历史全版本优化台账（macOS 15）：[Lisuan-待办与优化清单.md](Lisuan-待办与优化清单.md)

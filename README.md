# Lisuan LX 7G100 创始版 — macOS 15 / 26 (x86_64) GPU Driver Stack

**中文** | [English](README_EN.md)

> 面向 **砺算科技（Lisuan Tech）LX 7G100 系列**（PCI `4c54:5000..500E`，实测创始版 `4c54:5006`，48 CU / 12 GiB GDDR6，固件 `v2.7.2_80a8b7`）的 macOS 15 Sequoia / macOS 26 Tahoe x86_64 全栈开源显卡驱动、Metal 3 / Metal 4 / Vulkan 渲染管线、VideoToolbox 硬件视频编解码与原生硬件监控应用。
>
> **交流群（QQ）**：`1125744009`

---

## 实测软硬件环境

| 项目 | 已验证版本 |
|---|---|
| **显卡型号** | **砺算科技 LX 7G100 系列**（驱动支持全系 15 SKU `4c54:5000..500E`，实测创始版 `4c54:5006`，48 CU / 12 GiB GDDR6，FW `v2.7.2_80a8b7`） |
| **操作系统** | **macOS 15.7.9 Sequoia**（Build `24G830`，x86_64）· **macOS 26.7.3 Tahoe**（Build `25G342`，x86_64） |
| **黑苹果引导** | **OpenCore `1.0.8`**（`REL-108-2026-09-27`） |
| **Xcode / SDK / KDK** | **Xcode `26.6`**（`17F113`）· **macOS SDK `26.5`**（`25F70`）· **Apple Clang `21.0.0`** · **`KDK_15.7.9_24G830.kdk`** / **`KDK_26.7.3_25G342.kdk`** |
| **必需 `boot-args`** | `amfi=0x80 amfi_get_out_of_my_way=0x1`（见下方说明与 [how2Build.md](how2Build.md)） |
| **官方 Ubuntu 驱动** | [砺算科技驱动下载中心（Linux / Ubuntu）](https://www.lisuantech.com/driving-center/download?type1=4&type2=7&type3=2) |

---

## 功能支持与后续计划

> 以下为精简能力总览；完整技术细节、寄存器/实机压测数据与排障记录见 [Lisuan-待办与优化清单.md](Lisuan-待办与优化清单.md) 与 [macOS 26优化待办.md](macOS%2026优化待办.md)。

### 显示输出
- ✅ **全系 15 SKU 支持、单/双卡混刷双屏 & 热插拔 / 无闪 DPMS**（`LsGopFB 1.2.33` / `LsAccel 1.1.23`）：扩展匹配全部 15 个 7G100 SKU（`4c54:5000..500E`，`IOPCIPrimaryMatch` + Display 主类校验严格隔离 HDA `0x5010` 防止误抢占 `card0`）；支持纯单卡独立冷启，也支持双卡下由其他显卡（如 AMD）主屏冷启后将显示器改插回 7G100 自动 DPE 冷启热插拔点亮（`-lsnogopoff`）；支持 **4K@120Hz（HBR3）+ 2K@60Hz** 混刷扩展、空闲 Head 0/1 热插拔、息屏 HPD 唤醒，`1.2.27` 普通息屏 DPMS 与系统 S3 分离（`34 ms` 双屏无闪纯 DPMS 亮屏，零误触 S3 冷复位与 Underflow），以及 `1.2.30` 双通道 GPU 软复位前 MMIO 静默（消除 NMIPI Panic）。
- ✅ **DP VRR、4K@60Hz 真 10-bit HDR10、DSC 1.2b、只读链路遥测与 VESA Full Range 色彩**（`LsGopFB 1.2.33`）：支持 **DP Adaptive-Sync / FreeSync VRR**（48–120 Hz 孪生模式，`-lsvrroff`）、**DP HDR10 静态元数据**（**4K@60Hz 真 10-bit RGB 4:4:4 + HDR10 630 nits 已实机点亮通过**，系统设置原生 HDR 开关，`-lshdroff`）、内建完整 **DP 1.4a DSC 1.2b + FEC** 引擎、纯内存零 AUX 只读 DP 链路与 DSC/FEC DPCD 遥测（`debug.lsgopfb_dp_link` / `debug.lsgopfb_dpcd_dsc`）、10-bit 硬件扫描（`X2R10G10B10`）、**DP VESA Full Range**（根治画面发白，`debug.lsgopfb_dp_range=0/1`）及 256×30-bit 硬件 Gamma LUT（恒等/HDR 自动无损旁路）。
- ✅ **原生硬件光标、DPE 真中断与无撕裂翻页**（`LsGopFB 1.2.33` / `LsDRM 1.3.40+`）：原生硬件光标平面（`DISP_CURSOR_PLANE`）、100% 硬件 DMA Blit + VSync 边沿原子硬 Flip（`1.2.22` 修复光标更新清零翻页触发位并串行化翻页/光标寄存器），开机默认启用 **Vector 1 DPE 真硬件 VSync / HPD 中断**（`-lsnodpeirq`，`1.2.27` 改为边沿触发 `IRQ_HPD` 根治唤醒后每 5 秒 `CP irq unhandles` 轮询刷屏）。

### 渲染与性能优化
- ✅ **Metal 3 / Metal 4 / Vulkan 1.3 / OpenCL & MetalFX**（`NVMTLDriver` + `libnvmtl_translate v3.2` + `libvulkan_lisuan`）：全栈硬件加速，**Geekbench 7 Metal `12010`** / OpenCL 全通；支持 **Metal 4** 热路径优化（Compute 推表 `3.8–4.1×`、Render 推表 `14.5–16.1×`、`Suspending/Resuming`、`test_metal4` 20/20 PASS）与 Apple 原生 **MetalFX**（`MTLFXSpatialScaler` / `MTLFXTemporalScaler` / `MTL4FXSpatialScaler`）；白名单零排除（`nvmtl-allow.txt` 仅 `*`，支持只读共享着色器缓存预热）。
- ✅ **桌面合成与扫描输出零拷贝**（`LsDRM 1.3.48+` + `LsAccel 1.1.20` + `NVMTLDriver`）：
  - 独立硬件拷贝环 **Ring1（`RB_INDEX_GCE`）** 与 3D Ring0 并行承接 VRAM → BAR0 零拷贝扫描输出（`WindowServer` Ring0 GPU **`-59.6%`**，`pub_cache_hits 99.95%`，`-lsgceoff`）；
  - **2D Tiled 跨进程 `IOSurface` 共享显存默认启用**（`row % 32` + 浏览器/Electron 沙箱直通 + Ring1 GCE 硬件 2D 解块，`-lssurfshareoff`），消除 `WindowServer` 4K/2K 中间合成表面 `99.99%` PCIe 回读（桌面合成 `62.4 → 146.4 FPS`、CPU `-64%`、GPU `-85%`）；
  - **P1-3 内核表面同步异步提交**（`debug.lsaccel_surface_gpu_on=1`，`-lssurfgpuoff`）、256 槽整图 LRU 纹理池 `g_ipark`（`cf_allocs -97.9%`）与 AVX2 4 路异步上传。
- ✅ **硬件 DCC/CF 显存压缩 + 64 KiB 显存大页**（`LsDRM 1.3.26+`）：开机默认开启 80 MiB 硬件 DCC/CF 压缩池（`-lscfoff`）与 64 KiB 显存大页（`-lsnohugepage`），4K RT 写带宽在 DCC 之上再提 **`+9.8% ~ +15.6%`**（高达 `419 GB/s`）。
- ✅ **高 Draw-Call 四波优化与应用兼容修复**（`NVMTLDriver` + `libnvmtl_translate` + `libvulkan_lisuan`）：分级精简描述符布局 + SPIR-V 紧凑重映射 + 增量绑定 + 零 ARC 与解锁异步提交，**Chrome WebGL Aquarium 10,000 鱼 `10 → 60 FPS (6.0×)`**、Metal 10k-draw `12.6 → 132.2 FPS (10.5×)`；桌面/系统进程自动启用 32 MiB 内部 CB 池（单进程省 **`224 MiB`** 物理内存，游戏与 `WindowServer` 保持 256 MiB，`NVMTL_SMALL_CB_POOL=0/1`）并预触碰 ELF 客体跨页分配以免疫 macOS x86_64 XNU `_fpnoextflt` XMM 清零导致的 `dxil_emit_*` 崩溃；同步修复 WebGL 单元素采样器数组、3D Memoji（`Half3`）、Android Studio/JBR 2× HiDPI 非 POT `NEAREST` UV 截断、Godot 4 `opengl3` 字体黑块及 MoltenVK Argument Buffers PBR 渲染。
- ✅ **本地 AI 推理（Vulkan LLM）**：提供 [lisuan_ai.md](lisuan_ai.md) 与 `llama.cpp` / Ollama 原生 Vulkan 后端补丁（修复 `Q8_0` 算子与 `mul_mm` 溢出，可用显存 `~9.7 GiB`，实机 `100% GPU` 推理）。

### 显存、稳定性与中断/节能
- ✅ **12 GiB GDDR6 零泄漏管理、大页表池 & 满载自动换出/换入**（`LsDRM 1.3.72`）：128 并发 VM、每进程动态 65,536 BO、262K O(1) Umap、退出 100% 零泄漏；`1.3.54` 新增 **Ring1 GCE 跨进程冷 BO 自动换出与按需换入**（含压缩纹理，`-lsevictoff`），14 GiB 超显存双进程实测 0 误差；`1.3.55` 升级 **64 MiB 页表池 + O(1) L2 哈希 + 4K SysMem VA 紧排**（彻底根除多应用重载下的 L2 页表耗尽）；`1.3.62` 新增 **16 MiB `WindowServer` 专属 BAR0 预留**、**独立计算看门狗**与**温控保护动态 Auto-Boost**；`1.3.68` 扩展支持全系 15 SKU（`4c54:5000..500E`）并透出 `debug.lsdrm_mcu_info`（MCU 构建日期与 GDDR6 MR8 颗粒诊断）。
- ✅ **全应用沙箱直连、双卡崩溃隔离与单卡保屏熔断**（`LsDRM 1.3.72` + `LsGopFB 1.2.33` + `LsAccel 1.1.23` + `libvulkan_lisuan`）：`IOAccelerator` 沙箱代理、日志限速与无锁显示管线 `pageoff`；完整 Ring0 流控 / 真实 `drm_syncobj` / `os_wait_from_cpu` 挂死修补、92 步 GPU Hang 软复位 + VPU 自动重建与 **Guilty VM 隔离**；`1.3.56` 新增**内核故障熔断器**（`-lsnofaultbreaker`）并关闭 `libvulkan_gf.so` 运行期断言自杀（`g_pil_runtime_assert_enabled=0`）；`1.3.66/1.3.67` 补齐双通道软复位前 MMIO 静默（消除 NMIPI Panic）、单卡 `reset_storm` 会话驱逐与 MHB 最近故障 `sysctl`；`1.3.69` 改为实时遍历在线非丽算 PCI `IODisplay` 精确判定单/双卡拓扑；`1.3.71` 采用 `IOPCIPrimaryMatch` + Display 主类校验杜绝 HDA `0x5010` 抢占 `card0`；`1.3.72` 新增统一 2100 ms MCU 遥测缓存（零邮箱被动读取温度/功耗）与**单卡 `reset_failed` 保屏不断显**（PCIe 在线时保留桌面扫出在线、仅隔离 3D/Compute）；`1.3.70` 提供仅限 root `/dev/dri/cardN` 的管理桥（手动风扇与 20% 安全下限、18 路 PVT、白名单只读遥测，`-lsadminoff`）。
- ✅ **双向量 PCIe MSI、A1 时钟门控与静默日志**（`LsDRM 1.3.32+` / 全栈四 kext）：Vector 0 围栏中断快路径 + Vector 1 MHB 故障/热告警/DPE 中断（`-lsnomiscirq`）、默认开启 **A1 硬件时钟门控**（`-lscgoff`），以及四份 kext 日常日志默认静默（`-lsverbose` / `debug.ls*_verbose=0/1`）。

### 视频硬件编解码（VideoToolbox）
- ✅ **硬件视频解码（VC9000D，`liblsvt_h264.dylib` + `LsDRM 1.3.50+`）**：自动注册至 VideoToolbox，支持 **H.264**（含隔行 MBAFF，4K `60.4 FPS`）、**HEVC 8/10-bit**（4K Main10 `75.7 FPS`）与 **AV1 8/10-bit**（含动态 Superres，4K 10-bit `53.7–79 FPS`），搭配 4 路 AVX2 非时态拷贝与解码 SysMem 分域路由，NV12/P010 输出与软解 **0 误差（`max_diff=0`）**。（注：7G100 硅片硬件不支持 VP8/VP9 解码。）
- ✅ **硬件视频编码（VC9000E，`liblsvt_h264.dylib` + `LsDRM 1.3.50+`）**：支持 **H.264**（1080p BGRA 录屏 `224.6 FPS`）、**HEVC Main**（4K NV12 `86.7 FPS` / 4K BGRA `77.9 FPS`）、**HEVC Main10 10-bit P010**（4K10 `80.3–124.5 FPS`，支持 `x420`/`l10r`/`BGRA` 输入，`LS_NO_VPU_ENC=1` 可关）以及按后端能力自动注册的 **4K AV1（`'av01'`）** 硬件编码；VPU 独立双锁（`gVpuDecLock`/`gVpuEncLock`）+ 200 µs 亚毫秒等待支持 **4K10 硬解 + 4K 硬编 + 3D 合成三路并发零卡顿**。（注：官方 `gf_drv_video.so` 桥接路径不暴露 AV1 编码，自动按弱符号门控跳过。）

### 原生硬件音频
- ✅ **DP / HDMI 原生硬件音频（PCI `4c54:5010`，`LsAudio 1.0.7` + `LsGopFB 1.2.16+`）**：独立原生 `IOAudioFamily` 驱动（零 Lilu / AppleALC 补丁，与板载声卡共存），支持按需热插拔动态发布（空 DP 口自动隐藏，`-lsaudioallpins` / `-lsaudiooff`）、44.1–192 kHz 16/24-bit LPCM、原生音量/静音、纯 MSI 中断、`1.0.5` 边沿 MSI 排空与两级自恢复看门狗、`1.0.6` GPU 软复位前 MMIO 静默协作及 `1.0.7` HDA 热插拔超时防护。

### 电源管理与硬件监控
- ✅ **整机 ACPI S3 睡眠 / 唤醒全栈支持**（`LsDRM 1.3.72` + `LsGopFB 1.2.33` + `LsAudio 1.0.7`）：休眠由 Ring1 GCE DMA 保存 80 MiB CF 表与全部活跃显存，默认启用可换页压缩模式（`debug.lsdrm_s3_pageable=1`，适配 16/32/64 GiB 机型，`-lss3wired` 可切高速 wired 直写）；`LsGopFB 1.2.28/1.2.29+` 将真 S3 唤醒卸载出 `gIOPMWorkLoop` 并在 `setPowerState(1)` 立即返回 `kIOPMAckImplied`（配合 `fS3WakeEpoch` 代次保护与 `fInS3` MMIO 拦截），彻底解除 `IOPMStrictTreeOrder` 下阻塞同级 `LsDRM` 导致的 20 秒唤醒死锁与黑屏；唤醒恢复 ReBAR / BAR0..5、双屏 4K@120 + 2K@60 零花屏亮屏及 DP 音频（macOS 15 与 26 均已实机验通）。
- ✅ **活动监视器逐进程 GPU、`LisuanMonitor.app` 与双卡一键停用/动态超频**（`LsDRM 1.3.72` + `LsGopFB 1.2.33` + `LsAccel 1.1.23` + `LisuanMonitor 1.0.11`）：原生支持活动监视器 GPU 标签页整卡与**逐进程 `% GPU` / `GPU 时间`**（`-lsprocstatsoff`）；`LisuanMonitor.app` 实时展示 6 路温度、功耗、电压、7 路频率、BAR0 预留与占用率（支持深色/浅色/跟随系统主题），内置手动 Boost Lock 与滞回**自动动态 MCU Boost**（1836 ↔ 1998 MHz，默认关，`lsautoboost=1` / `-lsboostoff`），并在**双卡模式下自动提供带防黑屏保护的「停用 / 启用 7G100」开关**（`< 1 ms` 软断开 7G100 显示、降频待机并将新应用 Metal/Vulkan/VPU 切至副卡，随时一键恢复）。

### 后续计划
- ⏳ **DPE 进阶直扫**：规划 `Linear+DCC` 无损压缩直扫、原生 `FP16` HDR 零着色器直扫与独立硬件 `Overlay (Epl1)` 分阶段验证路线。
- ⏳ **用户态 Ring1 GCE 异步拷贝队列（`QF[1]`）与 Ring 2 `VEM` 环扩展**：将大纹理上传与视频缩放/色彩转换进一步卸载出 3D Ring0，实现多引擎并行。
- ⏳ **MMU 稀疏显存（`LS_GF_UPDATE_GPUVA`）**：补实动态 L2 PTE 绑定/解绑，解锁 `MTLSparseTexture` 与 Metal 4 Placement Sparse。
- ⏳ **显示与细节收口**：DSC 1.2b 四口动态路由、Dell 切分辨率偶发闪烁排查与 macOS 26 下 VRR 补验。

---

## 架构总览

```text
+-------------------------------------------------------------------+
|  macOS Apps / WindowServer / CoreAnimation / Metal 3 / 4 / OpenCL |
+---------------------------------+---------------------------------+
|  NVMTLDriver.bundle (Metal 3/4) |       LisuanMonitor.app         |
|  libnvmtl_translate.dylib       |   (菜单栏 + 60s 曲线 + CLI)     |
+---------------------------------+----------------+----------------+
|  libvulkan_lisuan.dylib (ls-vk-bridge)           |                |
|  -> ELF Host: libvulkan_gf.so + libSC.so         | sysctl / IOKit |
+---------------------------------+----------------+                |
|   LsAccel.kext (1.1.23)         |   LsAudio.kext (1.0.7)          |
|   IOAccelerator 代理/遥测/同步  |   热插拔 + S3 + 恢复 DP 音频    |
+----------------+----------------+----------------+----------------+
| LsGopFB.kext   |         LsDRM.kext (1.3.72)                      |
| (1.2.33)       |  MMU/PT(64M) · DCC/CF · Ring0+1(GCE) · MSI2      |
| VRR/HDR/DSC/S3 |  Clock Gating · Boost · Evict · FaultBreaker · S3|
+----------------+--------------------------------------------------+
|     Lisuan LX 7G100 Hardware (PCI 4c54:5000..500E & 4c54:5010)    |
+-------------------------------------------------------------------+
```

---

## 目录结构

| 目录 / 文件 | 说明 |
|---|---|
| `ls-drm/` | `LsDRM.kext` 内核渲染驱动、硬件原语校验（`verify_hw_primitives.c`）与离线回归（`test_render_core_offline.c`） |
| `ls-gopfb/` | `LsGopFB.kext`（含 `LsAmdGopFB` 单卡 WSAA 子类、DDM 显示/VRR/HDR10/HAU ELD 音频/热插拔/DPMS/硬 Flip） |
| `ls-audio/` | `LsAudio.kext`（独立原生 `IOAudioFamily` DP/HDMI 硬件音频驱动，直驱 PCI `4c54:5010`、零 Lilu/AppleALC） |
| `ls-accel/` | `LsAccel.kext`（`IOAccelerator` 沙箱代理、表面 GPU 同步与硬件 DMA Blit 呈现管线） |
| `ls-vk-bridge/` | `libvulkan_lisuan.dylib` Vulkan 1.3 桥接层、ELF 宿主加载器与 IOKit DRM 传输层 |
| `ls-metal-plugin/` | `NVMTLDriver.bundle` Metal 3 / 4 插件、`stage2_metal_test` / `test_metal4` 回归测试与部署脚本 |
| `ls-vpu/` | `liblsvt_h264.dylib` VideoToolbox 硬件视频解码（VC9000D）与硬件视频编码（VC9000E，含 Main10） |
| `ls-gpu-monitor/` | `LisuanMonitor.app` 原生 macOS GPU 实时监控应用（Cocoa + IOKit + Metal） |
| `tools/` | 一键构建/安装脚本与 `ls_gpu_stress.sh` / `ls_metal_burn.m`（7G100 压力测试、性能分析与零泄漏对账套件） |
| [LICENSE](LICENSE) | PolyForm Noncommercial License 1.0.0 完整许可协议文本 |
| [how2Build.md](how2Build.md) | 完整环境配置、AMFI 参数说明、编译构建、安装部署与排障指南 |
| [lisuan_ai.md](lisuan_ai.md) | Ollama / `llama.cpp` 原生 Vulkan 后端本地 AI 推理适配指南 |
| [Lisuan-7G100-性能总览.md](Lisuan-7G100-性能总览.md) | 图形、计算、AI 推理/训练、ReBAR 与多引擎硬件并发实测性能总览 |
| [Lisuan-待办与优化清单.md](Lisuan-待办与优化清单.md) | macOS 15 详细基线快照、已完成里程碑、实测数据与后续优化清单 |
| [macOS 26优化待办.md](macOS%2026优化待办.md) | macOS 26 Tahoe（Metal 4 / Liquid Glass / MetalFX）专项优化与验收记录 |
| [Lisuan-路线图与进度总览.md](Lisuan-路线图与进度总览.md) | 项目架构演进与阶段性实测记录 |

---

## 快速开始

- 构建、OpenCore `boot-args` 配置与安装步骤请查阅 **[how2Build.md](how2Build.md)**。
- **开发调试 Tips**：**强烈建议准备 2 台显示器 + 2 张显卡（保留 1 张免驱 AMD 显卡作为备用亮机卡）**，调试新版本 `.kext` 若遇单卡登录黑屏可插上备用卡直接进桌面查日志修复，稳定后再拔副卡测纯单卡。
- 必需从官方下载 Linux/Ubuntu 驱动提取 `libvulkan_gf.so`、`libSC.so` 与 `gf_drv_video.so`：[https://www.lisuantech.com/driving-center/download?type1=4&type2=7&type3=2](https://www.lisuantech.com/driving-center/download?type1=4&type2=7&type3=2)。
- 历史早期探索代码归档于 `legacy-archive` 分支；`main` 分支仅保留当前生产路线代码与文档。

### FFmpeg 命令行硬件编解码（VideoToolbox）

GUI 应用（Safari / Chrome / QuickTime / IINA / OBS）会自动经由 `NVMTLDriver.bundle` 注册 `liblsvt_h264.dylib`；纯命令行 `ffmpeg` 不会主动加载 Metal 插件，在 `~/.zshrc` 中加入以下函数即可让系统 `ffmpeg` 命令直接走 7G100 硬件编解码（升级 Homebrew `ffmpeg` 不受影响，设 `LS_NO_VPU=1` 可临时关闭）：

```zsh
ffmpeg() {
  local _lsvt="/Library/GPUBundles/nvmtl/liblsvt_h264.dylib"
  if [[ -f "$_lsvt" && -z "${LS_NO_VPU:-}" ]]; then
    DYLD_INSERT_LIBRARIES="${_lsvt}${DYLD_INSERT_LIBRARIES:+:$DYLD_INSERT_LIBRARIES}" command ffmpeg "$@"
  else
    command ffmpeg "$@"
  fi
}
```

执行 `source ~/.zshrc` 后即可直接使用：

```bash
# 硬件解码（H.264 / HEVC 8&10-bit / AV1 8&10-bit）
ffmpeg -hwaccel videotoolbox -i input.mp4 -f null -

# 硬件编码（H.264 / HEVC 8&10-bit Main10）
ffmpeg -i input.mp4 -c:v h264_videotoolbox -b:v 8M out_h264.mp4
ffmpeg -i input.mp4 -c:v hevc_videotoolbox -b:v 8M out_hevc.mp4

# 全链路硬件转码（VC9000D 硬解 → VC9000E 硬编）
ffmpeg -hwaccel videotoolbox -i input.mp4 -c:v hevc_videotoolbox -b:v 8M out.mp4

# 核对硬件任务计数是否递增
sysctl debug.lsdrm_vpu_dec_jobs debug.lsdrm_vpu_enc_jobs
```

---

## 开源协议（License）

- 本仓库整体采用 **[PolyForm Noncommercial License 1.0.0](https://polyformproject.org/licenses/noncommercial/1.0.0/)**（仅限非商业用途、个人学习与技术研究），以与上游参考项目保持协议兼容：
  - `ls-metal-plugin/` 及其 `IOFramebuffer` / `IOAccelerator` / Metal 3 翻译框架参考自 [NullMoth `nvidia-macos-driver`](https://github.com/NullMoth/nvidia-macos-driver)（PolyForm Noncommercial 1.0.0）；
  - 硬件寄存器与命令包原语依据砺算官方 Linux 驱动（`lisuangpu-dkms-262.2.0.56`，Dual MIT / GPL-2.0）的 MIT 条款移植，并通过 `verify_hw_primitives` 逐 MMIO / 逐字节离线差分校验；
  - 本项目自研的 `ls-drm/`、`ls-gopfb/`、`ls-audio/`、`ls-accel/`、`ls-vk-bridge/`、`ls-gpu-monitor/` 源码在不违反上述第三方条款的前提下亦遵循本项目协议。
- 官方闭源用户态二进制（`libvulkan_gf.so`、`libSC.so`）**不包含在本仓库中**，请用户自行从砺算官方渠道下载并遵守砺算科技软件许可协议。

---

## 免责声明（Disclaimer）

1. **非官方社区项目**：本项目为个人技术研究与社区实验性质，与 **砺算科技（Lisuan Tech）** 及 **Apple Inc.** 无任何官方关联、背书或技术支持关系。相关商标与专利归各自权利人所有。
2. **无担保（AS-IS）**：本软件及文档按“现状（AS IS）”提供，不附带任何明示或默示的适销性、特定用途适用性或不侵权担保。
3. **内核与硬件风险**：本项目包含运行于 macOS 内核态（Ring 0）的第三方 `.kext` 驱动，可能导致系统崩溃（Kernel Panic）、黑屏无法启动、数据丢失或极端情况下的硬件异常。**请务必在非生产测试机上使用，并在操作前完整备份重要数据与 EFI 引导。**
4. **系统安全降级提示**：加载未签名内核扩展及第三方 Metal 驱动需要关闭 SIP 并配置 `amfi=0x80 amfi_get_out_of_my_way=0x1`，这会显著降低 macOS 的代码签名与库校验防护等级。请充分了解相关安全风险后自行决定是否使用，一切后果由使用者自行承担。

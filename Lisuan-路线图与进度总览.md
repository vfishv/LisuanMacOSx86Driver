# Lisuan 7G100 macOS 15 驱动新路线图与进度总览

> **文档日期**：2026-12-02 02:06（Stage 0~5 全绿 PASS！单卡 Lisuan 7G100 已完整实现 macOS 15.7.9 Metal 3 / OpenCL、双屏扩展、原生 **4K `3840×2160@60Hz` / 2K 动态分辨率切换 + HiDPI**、**DP 热插拔**、**DPMS 休眠唤醒**、**7G100 硬件 DMA Blit 呈现（`44,765/44,765` 帧 100% 硬搬运 + 硬 Flip，零 CPU 像素拷贝）** 以及 **Geekbench 7.1.0 Metal（得分 `12010`）/ OpenCL 双栈真卡跑通**，已打里程碑 tag `v1.2.4-stage5-hwblit-geekbench7-pass`）  
> **目标平台**：macOS 15.7.9 Sequoia（x86_64，MacPro7,1，Intel i9-12900K）  
> **目标显卡**：Lisuan 7G100（PCI `4c54:5006`，12 GiB VRAM）  
> **新路线实测与审批索引**：[Lisuan-新路线-实测与审批索引.md](~/WorkBuddy/2026-11-05-06-55-24/Lisuan-新路线-实测与审批索引.md)（集中收录 `LsDRM 1.1.0–1.1.3`、`LsGopFB 1.0.0`、`LsAccel 1.0.0–1.0.6` 全部依据、UUID、实测结果与负结果）  
> **旧路线备份**：[Lisuan-路线图与进度总览.legacy-backup-20261129.md](~/WorkBuddy/2026-11-05-06-55-24/Lisuan-路线图与进度总览.legacy-backup-20261129.md)（历史 `ls-kext/` 0.9.0–0.9.151 研究与实测索引 [REF-MAP.md](~/WorkBuddy/2026-11-05-06-55-24/ls-kext/REF-MAP.md)、[HANDOFF.md](~/WorkBuddy/2026-11-05-06-55-24/ls-kext/HANDOFF.md) 均原样保留）

---

## 1. 路线优化与架构转型依据

对两份参考代码进行全量源码审计后，确认以下 4 个决定性事实：

1. **macOS 15 WindowServer 只走 Metal**：在 [nvidia-macos-driver](~/Documents/GitHub/nvidia-macos-driver) 中，`NV2DContext`/`NVGLContext` 均为空壳（[nvaccel_stubs.h:187-230](~/Documents/GitHub/nvidia-macos-driver/kexts/NVRM/accel/nvaccel_stubs.h#L187-L230)），WindowServer 仅通过 `MetalPluginName` → `MTLIOAccelDevice` 做硬件合成；没有 Metal 插件就会退化为 `CA::OGL::SW` CPU 渲染。
2. **NullMoth `NVMTLDriver.bundle` 已是多厂商 Metal-over-Vulkan 架构**：[nvmtl_vk.c:86-143](~/Documents/GitHub/nvidia-macos-driver/plugin/nvmtl_vk.c#L86-L143) 已通过标准 Vulkan 1.3 接口支持多厂商（NVK / RADV / ANV）Metal 3 翻译，无需从零编写 Metal 前端或 AIR/SPIR-V 翻译器。
3. **Lisuan 官方 Linux Vulkan 1.3 ICD 与编译器可直接在 macOS 原生同进程运行**：借助 NullMoth 的 [elfhost.c](~/Documents/GitHub/nvidia-macos-driver/plugin/dlss/elfhost.c) + [lnxlibc.c](~/Documents/GitHub/nvidia-macos-driver/plugin/dlss/lnxlibc.c) 模式，无需重写 SPIR-V→G100 ISA 编译器，也无需重写 Mesa/Vulkan 驱动，直接复用官方 `libvulkan_gf.so` + `libSC.so`。
4. **Lisuan Linux KMD 98% 开源且渲染接口极简**：[lisuangpu-dkms-262.2.0.56](~/Downloads/Lisuan/driver-analysis/dkms/usr/src/lisuangpu-dkms-262.2.0.56) 仅暴露 23 个 `GF_*` 渲染 DRM ioctl（[lisuan_drv.c:199-223](~/Downloads/Lisuan/driver-analysis/dkms/usr/src/lisuangpu-dkms-262.2.0.56/lisuan_drv.c#L199-L223)），且内置 `vram_only=1` 模式；闭源部分仅 40 KB（`gf_hw_cmds.o` 13 KB + `gf_hw_misc.o` 27 KB），反汇编 [cmds.dis](~/Downloads/Lisuan/driver-analysis/proprietary/cmds.dis) / [misc.dis](~/Downloads/Lisuan/driver-analysis/proprietary/misc.dis) 已完备。

### 总体四层架构

```
macOS 应用 / WindowServer (Metal 3 / CoreAnimation)
  │  MTLIOAccelDevice / MetalPluginName
  ▼
[Layer 4] NullMoth Metal 3 Plugin (NVMTLDriver.bundle -> 扩展支持 vendor 0x4c54)
  │  dlopen("libvulkan_lisuan.dylib") -> vk_icdGetInstanceProcAddr (标准 Vulkan 1.3)
  ▼
[Layer 3] ls-vk-bridge: libvulkan_lisuan.dylib (macOS Mach-O ICD 包装层)
  │  elfhost (ELF64 加载 + %fs 重写 + TLSDESC) + lnxlibc + drm_backend
  │  ├── 进程内直接加载 Linux libvulkan_gf.so (Vulkan 1.3.246 ICD)
  │  └── 进程内按需加载 Linux libSC.so (SPIR-V -> NIR -> DXIL -> G100 ISA)
  ▼  open/ioctl/mmap /dev/dri/renderD128
[Layer 2] LsDRM.kext (移植 lisuangpu-dkms 核心渲染引擎 + NMDRM 字符设备框架)
  │  MMU / VRAM 分配器 / RingBuffer / 调度器 / IRQ / 23 个 GF_* ioctl
  ▼
[Layer 1] LsGopFB + LsAccel (参考 NMGopFB/gopfb.cpp + NVRM/accel)
  │  承接固件 GOP 帧缓冲 (WC 映射 + 60Hz VBL) + IOKit IOAccelerator/IOSurface 呈现
  ▼
Lisuan 7G100 硬件 (PCI 4c54:5006)
```

---

## 2. 分阶段路线图与当前进度

| 阶段 | 目标 | 重启次数 | 状态 | 核心交付物 / 判据 |
|---|---|---|---|---|
| **Stage 0** | 离线证明 `libvulkan_gf.so` + `libSC.so` 在 macOS x86-64 同进程运行并核对 `nvmtl_vk.c` 兼容性 | **0** | ✅ **已完成** | [ls-vk-bridge/stage0_test.c](~/WorkBuddy/2026-11-05-06-55-24/ls-vk-bridge/stage0_test.c) → `EXIT=0`；13/13 `INSTANCE_FNS`、107/107 `DEVICE_FNS`、43/43 特性全通；Compute+Graphics 编译并通过 `GF_CS` 产出真实 G100 DMA 包 |
| **Stage 0.5** | 封装标准 macOS Vulkan ICD `libvulkan_lisuan.dylib` + `lisuan_icd.json` + 真实 `/dev/dri/renderD128` 透传层（含 Darwin↔Linux ioctl 转换与离线 mock 降级） | **0** | ✅ **已完成** | [libvulkan_lisuan.dylib](~/WorkBuddy/2026-11-05-06-55-24/ls-vk-bridge/libvulkan_lisuan.dylib) 仅导出 4 个标准 ICD 符号；实测通过 `test_icd_dlopen`（真实模式安全返回 0 设备；`LS_VK_MOCK=1` 完整编管线）以及官方 Khronos `/usr/local/lib/libvulkan.dylib` Loader（`test_vk_loader` → `vkQueueSubmit -> 0`） |
| **Stage 1A** | `LsDRM.kext` 只读探针（暴露 `/dev/dri/renderD128` + `QUERY_CARD_INFO`，零硬件写） | 1 次 | ✅ **真卡实测 PASS** | 真卡加载 `LsDRM`、识别 `4c54:5006` (`slc=0xffffff, mhb=6, 12 GiB`)，`test_stage1a_enum` 通过官方 Khronos Loader 枚举出 Vulkan 1.3.246（102 项扩展） |
| **Stage 1B** | `LsDRM.kext` 1.1.1 真卡无头渲染出图（零显示/CRTC/PLL 改动，含 sysmem + PT 专区 + MHB/PCIe init） | 2 次 | ✅ **真卡实测 PASS** | 历史构建 `LsDRM.kext` v1.1.1（78,400 B，UUID `98E7C114-46E8-33FF-B713-FF0C43639275`，当前磁盘已演进至 v1.1.3）真卡通过 Vulkan 1.3 红三角形离屏渲染回读 PASS（`stage1b_real_g100.ppm`） |
| **Stage 2** | 接入 NullMoth `NVMTLDriver.bundle`（App 级 Headless Metal 3，零 WindowServer 风险） | 1 次 | ✅ **Compute + Graphics 均真卡 PASS** | 历史构建 `LsAccel.kext` v1.0.0（`LsVkAccel`，UUID `0F68ECC1-F7B1-3A6F-B76C-8C89582582DD`，与 `LsGpu` 0 冲突，当前磁盘已演进至 v1.0.6）+ `/Library/GPUBundles/NVMTLDriver.bundle` 上机；原生 `MTLCopyAllDevices()` 枚举出 7G100；**Test 1 Compute `vec_add` (1024 floats) PASS (`mismatches=0`)** + **Test 2 Graphics 256×256 红三角形 + Blit 回读（`--gfx-only`，零绕过开关）PASS（`64,32,16,255` / `0,0,255,255`）** |
| **Stage 2.5** | `LsDRM.kext 1.1.2` 多提交稳定性收口（修复连续第 3~4 笔提交 Ring0 停滞） | 1 次 | ✅ **真卡 5/5 全绿 PASS** | 历史构建 `LsDRM.kext` v1.1.2（UUID `54E1D40F-DA18-3A91-8829-4E760916DD3A`，当前磁盘已演进至 v1.1.3）补齐 6 通道 MHB `barrier_rw_local`（`lisuan_ring.h:76-89`）+ `init_gpu_state` 192 B 对齐（`gf_ringbuffer.c:318-333`）+ `gf_clear_fence_irq`（`misc.dis:0x18f0`）；单次开机无环境变量连续 5 次完整 `./stage2_metal_test`（30 笔 Ring0 提交，0.29–0.36s/轮）全部 `EXIT=0` PASS |
| **Stage 3** | `LsGopFB` + `LsAccel` 接入 macOS WindowServer Metal 桌面（零 CRTC/PLL 改动） | 12 次 | ✅ **真卡实测全通 PASS（壁纸干净 + 文字清晰 + 稳定 0 崩溃）** | **当前已加载栈**：[LsDRM.kext](~/WorkBuddy/2026-11-05-06-55-24/ls-drm/build/LsDRM.kext) v1.1.6（UUID `16F59710-085D-3829-A2D0-823099E9EACA`）+ [LsGopFB.kext](~/WorkBuddy/2026-11-05-06-55-24/ls-gopfb/build/LsGopFB.kext) v1.0.0（UUID `BBD681E2-D6A3-33B8-A86E-DA0DDE8352A3`）+ [LsAccel.kext](~/WorkBuddy/2026-11-05-06-55-24/ls-accel/build/LsAccel.kext) v1.0.7（UUID `6AB64E96-510E-3AF2-ADED-33D4007816AE`）+ `NVMTLDriver.bundle`（UUID `53918D30-F7A2-323A-B648-3A5158FD3E30`）。<br>**08:22–08:41 里程碑验收 PASS**：macOS 15.7.9 Sequoia 完整 Metal 3 + `WindowServer` 桌面在 Lisuan 7G100（`2560×1440`）上稳定点亮，背景壁纸无花屏、Finder/系统设置文字清晰、12 GB 显存全量可用、登录后长期运行 `0` 崩溃（详见 [实测与审批索引](~/WorkBuddy/2026-11-05-06-55-24/Lisuan-新路线-实测与审批索引.md)） |
| **Stage 4** | 日常可用性与原生多屏演进（多进程 App / 硬件双缓冲翻页 / 原生 EDID & 4 口 DP 多屏扩展桌面） | 6 次 | ✅ **4A + 4B-1 + 4C-1 + 4C-2 单卡多屏扩展桌面全部真卡 PASS！** | **4A（PASS，`LsDRM 1.2.2`）**：13 路独立 `procid` 硬件 VM + 页表页回收 + 16k VA/VRAM/BO span 池 + `128 MiB` GOP 保留区 + 无锁 `LS_GF_SYNC_WAIT`，三进程并发 `320.4 / 318.1 FPS` 且 WindowServer 长期 0 崩溃；<br>**4B-1（PASS）**：每头独立 A/B 硬件双缓冲原子翻页（`11,450/11,450` 帧 100% 翻页 + 98.6% 脏像素跳过）；<br>**4C-1 & 4C-2（PASS，`LsGopFB 1.1.0` + `LsAccel 1.1.1`）**：链接 Lisuan 官方 28 文件 DDM 显示引擎（`liblsdisp.a`）+ 修复 `kConnectionSupportsHLDDCSense` + 全 4 口 DP（`DP_A..DP_D`）4 头 `IOFramebuffer` / 4 路 `DisplayPipe` / 4-head `AGDC K5`（`nvk5_answer_heads`）；真卡实测 **单卡 7G100 双屏扩展桌面（`HD270 DP` `0xb0000000` + `DELL U2725QE` `0xb1e00000`）双路同步首帧 `flip=1` 稳定点亮**！ |
| **Stage 5** | 原生 4K/HiDPI 切分辨率 + DP 热插拔 + DPMS + 7G100 硬件 DMA Blit 呈现 + Geekbench 7 Metal & OpenCL | 3 次 | ✅ **全通 PASS！** | **`LsGopFB 1.2.0` + `LsAccel 1.1.3` + `LsDRM 1.2.4` + `libvulkan_lisuan.dylib` (`BB06C307`) + `NVMTLDriver.bundle` (`CD83F307`)**：<br>① **原生显示/模式/热插拔 PASS**：双屏每头 64 MiB WC 槽位、`2560x1440` + `3840x2160`（`pclk=533250 kHz, double=1 -> st=0`）双向切换与 HiDPI、`DP_A` 热拔出/插回自动复亮；<br>② **Geekbench 7 Metal & OpenCL 真卡跑通 PASS**：`NVMTLDevice vendorName` 兼容 `AppleMetalOpenGLRenderer` + `ls_vk_icd.c` SPIR-V 1/8/16-bit `OpPhi` 扩宽至 32-bit（绕开 `libSC.so` `phi i16` 校验中止），实测 **Metal 11/11 跑完（10/11 PASS，得分 `12010`）、OpenCL 11/11 跑完（9/11 PASS，0 崩溃）**；<br>③ **7G100 硬件 DMA Blit 呈现 + 64-VM `procid` LRU PASS**：`LsDRM 1.2.4` 实现 `raw_blit`+`ifence_wait`（`verify_hw_primitives` 19/19 与 `gf_hw_cmds.o` 逐字节一致）+ `LsAccel 1.1.3` 直调 `LsDRMBlitSurface`，双屏实测 **`44,765 / 44,765` 帧 100% 硬件 DMA 搬运 + 硬 Flip（0 超时、0 崩溃，支持 `debug.lsaccel_hwblit=0/1` 热切）**。 |

---

## 3. Stage 0 已实测结论摘要（2026-11-29）

详细日志见 [ls-vk-bridge/s0_full.log](~/WorkBuddy/2026-11-05-06-55-24/ls-vk-bridge/s0_full.log)：

- **ELF 加载与运行时修补**：
  - `libvulkan_gf.so`：`unresolved=0`，重写 2,921 处 `%fs:0x28` + 5 处 `TLSDESC` 指令；
  - `libSC.so`：`unresolved=0`，重写 37,861 处 `%fs:0x28` + `__once_proxy` TLS 槽位；
- **Vulkan 1.3.246 能力审计（对照 `nvmtl_vk.c`）**：
  - `INSTANCE_FNS`：13/13（缺失 0）；`DEVICE_FNS`：107/107（缺失 0）；
  - Vulkan 1.0/1.1/1.2/1.3 特性：43/43 全部为 `1`（含 `shaderInt64`、`bufferDeviceAddress`、全部 12 项 `descriptorIndexing` bindless 特性、`dynamicRendering`、`synchronization2`、`scalarBlockLayout`、`shaderFloat16`、`shaderInt8`、`vulkanMemoryModel`、`shaderBufferInt64Atomics`、`sparseBinding`、`sparseResidencyImage2D`、`multiview`、`dualSrcBlend`、`tessellation`、`depthBounds`、`wideLines`）；
  - `kWant[17]` 扩展：已支持 10/17（另含 `VK_KHR_push_descriptor` 与 `VK_EXT_vertex_attribute_divisor` v3），缺失的 7 项均为 `nvmtl_vk.c` 内置优雅降级项，**0 项硬性阻塞**；
- **端到端编译与 G100 DMA 产出**：
  - Compute + Graphics (VS+FS) SPIR-V → NIR → DXIL → `libSC.so` → G100 ISA 全部返回 `VK_SUCCESS (0)`；
  - `vkQueueSubmit` 触发真实 `GF_CS`（`dma[0]: 220 B, 1001be02 00000000 01000200 25001101 ...`）；
  - 整个流程实际仅调用 **10 个 `GF_*` ioctl**（`0x00/01/02/03/05/06/07/0b/0c/0d`）。

### Stage 0.5 交付成果（2026-11-29）

- [ls_drm_uapi.h](~/WorkBuddy/2026-11-05-06-55-24/ls-vk-bridge/ls_drm_uapi.h)：`LsDRM.kext` 与 `ls-vk-bridge` 共享的 Darwin DRM UAPI 契约（含 `LS_DRM_IOCTL_VERSION/GET_UNIQUE/GEM_CLOSE/GET_CAP/GET_PCIINFO`、`LS_DRM_IOCTL_MMAP_BO/MUNMAP_BO` 及全部 23 个 `LS_GF_*` 编号，经核验所有结构体均 < 512 B，完全在 Darwin `IOCPARM_MAX=4096` 以内）。
- [drm_backend.c](~/WorkBuddy/2026-11-05-06-55-24/ls-vk-bridge/drm_backend.c)：双模后端——默认真实透传 `/dev/dri/renderD*`（完成 Linux `_IOC` ↔ Darwin `_IOC` 方向位与编码转换、`EINTR/EAGAIN` 重试、`stat/fstat` 合成 DRM major 226、`LS_DRM_IOCTL_MMAP_BO` 映射）；显式设置 `LS_VK_MOCK=1` 时启用离线 7G100 模拟。
- [ls_vk_icd.c](~/WorkBuddy/2026-11-05-06-55-24/ls-vk-bridge/ls_vk_icd.c) + [lisuan_icd.json](~/WorkBuddy/2026-11-05-06-55-24/ls-vk-bridge/lisuan_icd.json)：封装标准 Mach-O Vulkan ICD `libvulkan_lisuan.dylib`（导出表仅 4 符号：`_vk_icdNegotiateLoaderICDInterfaceVersion`、`_vk_icdGetInstanceProcAddr`、`_vk_icdGetPhysicalDeviceProcAddr`、`_vkGetInstanceProcAddr`；自动优先探测 Linux `libstdc++.so.6`/`libgcc_s.so.1`，无则回退 macOS GNU 运行时）。
- 实测通过：
  - [test_icd_dlopen.c](~/WorkBuddy/2026-11-05-06-55-24/ls-vk-bridge/test_icd_dlopen.c)（模拟 `NVMTLDriver` 直接 `dlopen`）：无 `/dev/dri` 时安全返回 0 设备；`LS_VK_MOCK=1` 下 `vkCreateDevice` 与 `vkCreateComputePipelines` 均返回 `VK_SUCCESS (0)`。
  - [test_vk_loader.c](~/WorkBuddy/2026-11-05-06-55-24/ls-vk-bridge/test_vk_loader.c)（链接官方 Khronos `/usr/local/lib/libvulkan.dylib`）：通过 `VK_ICD_FILENAMES=lisuan_icd.json` 完整跑通 `vkCreateInstance` → `vkEnumeratePhysicalDevices` → `vkCreateDevice` → `vkCreateComputePipelines` → `vkQueueSubmit -> 0`。

### 离线前置推进成果（2026-11-29，0 重启）

- **① Metal 3 AIR → NullMoth 翻译器 → `libvulkan_lisuan.dylib` → `libSC.so` → G100 ISA 全链路打通**：
  - 离线编出 NullMoth [libnvmtl_translate.dylib](~/WorkBuddy/2026-11-05-06-55-24/ls-vk-bridge/xlate-target/release/libnvmtl_translate.dylib)（15.4 MB）；
  - 提前暴露并解决生产级兼容障碍：NullMoth 翻译器默认发射 `OpCapability FloatControls2 (6029)`（Vulkan 1.3.277），而 Lisuan `libvulkan_gf.so` 为 Vulkan 1.3.246 会在 `spirv_to_nir` 崩溃；已在 [ls_vk_icd.c](~/WorkBuddy/2026-11-05-06-55-24/ls-vk-bridge/ls_vk_icd.c) 的 `vkCreateShaderModule` 拦截层内置自动剥离（可选 fast-math 提示，语义无损）；
  - [test_metal_to_g100.c](~/WorkBuddy/2026-11-05-06-55-24/ls-vk-bridge/test_metal_to_g100.c) 实测 4 类 Apple Metal AIR Shader（Compute SSBO、Compute Tex2D Write、Graphics Vertex、Graphics Fragment）全部一次通过 `vkCreateComputePipelines` / `vkCreateGraphicsPipelines -> 0`。
- **② Stage 1B 核心 40 KB 硬件原语纯 C 还原与逐字节对拍 + 出图验收程序**：
  - [ls_hw_primitives.h](~/WorkBuddy/2026-11-05-06-55-24/ls-drm/ls_hw_primitives.h) / [ls_hw_primitives.c](~/WorkBuddy/2026-11-05-06-55-24/ls-drm/ls_hw_primitives.c)：纯 C 完整还原 Stage 1B 所需的 29 个核心原语（`gf_hw_misc.o` 18 个含 `gf_set_mhb_fb_vf` + `gf_hw_cmds.o` 11 个 Ring 命令包与 TLB 失效函数），并通过 macOS 15 `-mkernel -Wall -Werror` 内核编译；
  - [verify_hw_primitives.c](~/WorkBuddy/2026-11-05-06-55-24/ls-drm/verify_hw_primitives.c)：直接加载原版 Linux `gf_hw_misc.o` + `gf_hw_cmds.o` 差分对拍，**17 / 17 项全部 100% 逐位一致（0 失败）**（121 次 MMIO 读写 + 1,272 字节命令流完全一致）；
  - [stage1b_triangle.c](~/WorkBuddy/2026-11-05-06-55-24/ls-vk-bridge/stage1b_triangle.c)：真卡红色三角形离屏渲染 + `vkCmdCopyImageToBuffer` 回读像素校验 + PPM 导出工具已编好并在 `LS_VK_MOCK=1` 下跑通。
- **③ Stage 1B 核心渲染引擎（[ls_render_core.c](~/WorkBuddy/2026-11-05-06-55-24/ls-drm/ls_render_core.c)）内核编译 + 零 Mock 真驱动离线端到端闭环**：
  - 实现完整的 `vram_only=1` 渲染内核引擎：BAR0 VRAM 分配器（永久保留底部 `[0..32 MiB)` 保护 GOP）、3 级 40-bit CPU 页表（L0/L1/L2 `8/10/10/12`，含 `lisuan_vm_cpu.c:202-210` 的 VRAM L2 `pfn<<2` 编码）、GFX Ring0 提交器（`begin` + `tlb_inv` + `dma` + `fence` + `end` + PCIe WC 刷读 + `MMIO_TAIL` 字节门铃）及核心 `GF_*` ioctl 派发；
  - 通过 macOS 15 `-mkernel -nostdinc -Wall -Werror` 零警告编译，`nm -u` 仅依赖纯内核 KPI 符号；
  - [test_render_core_offline.c](~/WorkBuddy/2026-11-05-06-55-24/ls-drm/test_render_core_offline.c) 直接用真实 `libvulkan_gf.so` + `libSC.so` 驱动 `ls_render_core.c`（**零 mock 桩**）跑通 **Compute + 256×256 BGRA8 Graphics Triangle** 双管线 `vkQueueSubmit`：**RESULT: PASS (0 failures)**：
    - 138 个 BO（58.77 MiB）+ 15,008 个 4 KiB PTE，`[0..32 MiB)` GOP 保护区 **0 字节被改写**；
    - 全部 6 个真实提交 DMA 缓冲（Compute 220+1568+628 B + Graphics 220+4284+628 B）的 GPUVA 经真实硬件 L0→L1→L2 页表回溯（`ls_render_walk_pt`）100% 精准命中 VRAM 物理地址并读出真实 G100 DMA 指令；
    - Ring0 门铃 `TAIL` 寄存器 `MMIO +0x10008` 写入字节偏移 `0x6a0`（`1696`，`submits=4, fence=4`）精准触发。
- **④ Layer 4 (`NVMTLDriver.bundle`) + Layer 1 (`LsAccel.kext` + `LsGopFB.kext`) 全量离线编通与实测**：
  - [ls-metal-plugin/build/NVMTLDriver.bundle](~/WorkBuddy/2026-11-05-06-55-24/ls-metal-plugin/build/NVMTLDriver.bundle)（2.3 MB，0 警告，仅对 `nvmtl_vk.c`/`NVMTLDevice.m` 施加 ~20 行 `0x4c54` 补丁）：[test_nvmtl_live.c](~/WorkBuddy/2026-11-05-06-55-24/ls-metal-plugin/test_nvmtl_live.c) 实测真实 12,000 行 NullMoth Metal 3 后端直接驱动 `libvulkan_lisuan.dylib` → `libvulkan_gf.so` + `libSC.so`，完整跑通 `nvmtl_vk_init -> 0`、Buffer/256×256 BGRA8 Image 创建、Metal AIR Compute+Graphics 管线编译与 `nvmtl_vk_submit_wait_at -> 0`（并顺带确认 `libvulkan_gf.so` 的 `vkWaitForFences` 在用户态轮询 `GF_SYNC_CREATE` 共享页，`drm_backend.c` 离线模拟同步补齐 `GF_SYNC_SIGNAL` 写回）；
  - 历史离线初版 `LsGopFB.kext`（59,392 B，UUID `7B2DFD4D-B287-387C-AC4A-6838F5027CA6`，后续实机版已更新为 UUID `BBD681E2`，`-Wall -Werror` 0 警告，`plutil -lint: OK`，16 个纯 Apple KPI）：零 CRTC/PLL 写入，默认启用（`-lsgopfboff` 关闭）；
  - 历史离线初版 `LsAccel.kext`（181,488 B，UUID `8E6E6377-AF1C-361F-B000-3C5150EF6D65`，后续实机版已演进至 v1.0.6 `2DF023D5`，`-Wall -Werror` 0 警告，`plutil -lint: OK`，19 个纯 Apple C KPI，零 NVIDIA RM 依赖）：发布 `MetalPluginName=../../../Library/GPUBundles/NVMTLDriver`，内置 Stage 3 `LsVkDisplayPipe`（`nm_hybrid.h` 脏像素 WC 拷贝）。

### 真卡实测进展（2026-11-30，第 1 次冷启动）

- **Stage 1A 实测 PASS**：
  - `LsDRM.kext 1.1.0`（UUID `DD762430-178F-3914-8162-11410F2A126E`）在 macOS 15.7.9 成功加载并与 `LsGpu.kext` 共存，`/dev/dri/card0` 与 `/dev/dri/renderD128` 正常创建，启动期 `boot_mmio_writes=0`；
  - 真实硬件 strap：`bar0=0xb0000000 (256 MiB)`、`gpc=0x00000008`、`fbCfg=0x12121212`、`slc=0xffffff`、`mhb=6`、`vram=12288 MiB`；
  - `test_stage1a_enum` 经官方 Khronos `libvulkan.dylib` → `libvulkan_lisuan.dylib` → `libvulkan_gf.so` 完整识别出 `LISUAN 7G100 Series Graphics (4c54:5006) Vulkan 1.3.246`（102 项扩展），`RESULT: PASS`。
- **Stage 1B 首次上机探针定位 4 项精确根因并产出 1.1.1 修正版**：
  - 实测发现：`libvulkan_gf.so` 在 Vulkan 1.3 下预分配 `1,024 × 256 KB = 256 MiB` 的 `dom=0x3` 系统内存池（超出 224 MiB BAR0）；4 KiB L2 页表与用户 BO 混用同一 VRAM 池导致碎片化；进程退出未回收 BO；次卡冷启动（显示器接 AMD）`pre-init MMIO` 显示 `fb_vf=0xffff`、`hw_head=0xfa28`（需执行 `gf_hw_mhb_init + gf_pci_mem_config_init`）。
  - **已批准并构建 `LsDRM.kext 1.1.1`**（`78,400 B`，UUID `98E7C114-46E8-33FF-B713-FF0C43639275`，[install-lsdrm-1.1.1.sh](~/WorkBuddy/2026-11-05-06-55-24/ls-drm/install-lsdrm-1.1.1.sh)）：
    1. 独立 4 MiB 页表/内核专区 `[32..36 MiB)`，主显存池 `[36..256 MiB)` 零碎片；
    2. `dom=0x3/0x4` 系统内存 BO 后端（`IOBufferMemoryDescriptor` + `lisuan_vm_cpu.c:201-211` `sysmem=1, snoop=1` L2 PTE，映射表扩至 4096 槽）；
    3. 进程级 `owner_id` 追踪，`lsdrm_close()` 自动回收未释放 BO/Sync/Ctx；
    4. 惰性初始化默认执行 `gf_hw_mhb_init + gf_pci_mem_config_init`（支持 `lsdrm_nomhb=1` 关闭）；
    5. 离线 Vulkan 1.3 全量压测（[test_render_core_offline.c](~/WorkBuddy/2026-11-05-06-55-24/ls-drm/test_render_core_offline.c)）：1,034 BO / 72,352 个 4 KiB PTE（总映射空间 `282.6 MiB`，其中绝大多数为 `dom=0x3` sysmem BO，BAR0 显存实际仅占 `24.63 MiB`），6 个 Compute+Graphics DMA 全部 SYSMEM PTE 回溯命中，`RESULT: PASS (0 failures)`。

### Stage 2 & Stage 2.5 真卡实测进展（2026-11-30 03:20–19:27）

- **`LsAccel.kext 1.0.0` 上机共存（零冲突）**：
  - 上机前排查发现旧 `LsGpu.kext (0.9.151)` 已占用全部 14 个 `Ls*` `OSMetaClass`（`IOProbeScore=100`）；遂将 `ls-accel` 全部 14 个类重命名为 `LsVk*`（主类 `LsVkAccel`，`IOProbeScore=200`），`comm -12` 校验 0 冲突，同步更新 `NVMTLDriver.bundle` 识别 `LsVkAccel`，经 [install-lsaccel-1.0.0.sh](~/WorkBuddy/2026-11-05-06-55-24/ls-accel/install-lsaccel-1.0.0.sh) 安装。
  - 冷启验证：`com.lisuan.LsAccel (1.0.0)`（UUID `0F68ECC1-F7B1-3A6F-B76C-8C89582582DD`）与 `com.lisuan.driver.LsDRM (1.1.1)`（UUID `98E7C114-46E8-33FF-B713-FF0C43639275`）干净共存，`ioreg -rc LsVkAccel` 正常发布 `MetalPluginName = "../../../Library/GPUBundles/NVMTLDriver"`，`debug.lsaccel_headless=1`、`debug.lsaccelfb=0`，AMD RX 6600 主屏不受影响。
  - 另修复了 [ls_vk_icd.c](~/WorkBuddy/2026-11-05-06-55-24/ls-vk-bridge/ls_vk_icd.c) `preload_runtime()` 重复 `dlopen` 两份 `libstdc++.6.dylib` 的问题，并将 `/Library/GPUBundles/nvmtl-allow.txt` 保持严格白名单（避免多进程并发打爆 BO 池）。
- **原生 Apple `Metal.framework` Compute + 3D Graphics 双双真卡 PASS ✅**：
  - **Test 1 Compute**：`MTLCopyAllDevices()` 原生枚举出 `AMD Radeon RX 6600` + `LISUAN 7G100 Series Graphics`，**`vec_add (1024 floats): PASS (mismatches=0, out[0]=3.00 out[10]=13.00)`**。
  - **Test 2 3D Graphics**：`./stage2_metal_test --gfx-only`（零绕过开关，默认全开 `FBFETCH` + `BINDLESS` + `ASYNC_COMMIT` + `tri_vs` 数组 + `Blit` 回读）真卡 **PASS**：`corner(4,4) BGRA=(64,32,16,255)`、`center(128,128) BGRA=(0,0,255,255)`，证明 Layer 4 (`NVMTLDriver`) 与 Layer 3 (`libvulkan_lisuan.dylib`) 全部正常。
- **Stage 2.5 多提交停滞修复并真卡验收 PASS ✅（`LsDRM.kext 1.1.2`，UUID `54E1D40F-DA18-3A91-8829-4E760916DD3A`）**：
  - 根因定位：1.1.1 在敲 `MMIO_TAIL` 门铃前仅读 MHB 通道 0，未按 `0x100` 步长刷新全部 6 个 MHB 通道，导致连续快速提交时 GPU 从通道 1–5 读到未落盘的 L2 PTE / Ring0 / `kcmd`。
  - 1.1.2 补齐 `barrier_rw_local`（`lisuan_ring.h:76-89`）、`init_gpu_state` 192 B 对齐（`gf_ringbuffer.c:318-333`）与 `gf_clear_fence_irq`（`misc.dis:0x18f0`），冷启验收不带任何环境变量连续 **5/5 次完整 `./stage2_metal_test`**（同进程 Compute + 3D Graphics + Blit，30 笔 Ring0 提交，0.29–0.36s/轮）全部 `EXIT=0` PASS；追加真机压测 **100 帧 Ring0 64 KiB 回绕 `20.6 ms`（按高精度计时 `4,855.5 FPS`）PASS** + **4K `3840×2160` 3D 渲染+`31.64 MiB`（`33,177,600 B` / `33.18 MB`）Blit 回读 `4 ms` PASS**。
- **Stage 3A & Stage 3B 真卡实测进展（2026-12-01 01:33–02:51）**：
  - **Stage 3A（01:33）**：`LsGopFB.kext 1.0.0`（UUID `BBD681E2-D6A3-33B8-A86E-DA0DDE8352A3`）插 7G100 冷启成功领养 `2560x1440 pitch=10240 @ 0xb0000000`（WC 映射 + 60 Hz VBL，0 CRTC 写入），插 AMD 自动退让；锁定黑屏根因为 `LsAccel 1.0.0` 未自动 `armDisplayPipe()`（`Unable to find display pipe for IOFB service`）且 `NVMTLDevice.m:748` 拒绝 `WindowServer`。
  - **Stage 3B 内核真卡 PASS（02:38:10）**：安装 `LsAccel.kext 1.0.1`（UUID `8BDBF5F7-7227-38F4-9A71-ADA131F9E7BF`，[install-lsaccel-1.0.1.sh](~/WorkBuddy/2026-11-05-06-55-24/ls-accel/install-lsaccel-1.0.1.sh)）与更新后的 `NVMTLDriver.bundle` 后插 7G100 冷启：
    - 内核日志确认 `LsVkAccel: Stage 3B armed: LsGopFB attached to LsVkDisplayPipe (WC dirty-pixel copy active)`、`headless=0, lsaccelfb=1`；
    - `GPUWrangler` 配对 `LsVkAccel` + `LsGopFB`，`CoreDisplay` 输出 `GPU: FB: 1 of 1 opened`，`Unable to find display pipe` 错误彻底消失，全程零 panic/崩溃；
    - 唯一剩余阻塞：`02:38:12.594` `AMFI` 因 Library Validation 拦截 `WindowServer(177)` 加载 ad-hoc 签名的 `NVMTLDriver.bundle`（`mapping process is a platform binary, but mapped file is not`），与 NullMoth [README.md](~/Documents/GitHub/nvidia-macos-driver/README.md#L51-L100) 要求一致；无需修改或重装任何 kext/bundle，只需在 OpenCore `EFI/OC/config.plist` 的 `boot-args` 追加 `amfi=0x80 amfi_get_out_of_my_way=0x1` 后插 7G100 重启验收亮屏。
- **Stage 3B 免重启真卡预排雷 & Stage 4A 摸底/预研（2026-12-01 03:20–03:27）**：
  - **WindowServer / CoreAnimation Metal 3 预排雷 9/9 全绿 PASS（0 LSB 误差）**：在 [stage2_metal_test.m](~/WorkBuddy/2026-11-05-06-55-24/ls-metal-plugin/stage2_metal_test.m) 新增 `--ws-preflight`，在真实 7G100 上全部一次通过：
    - `WS-1/2` `2560×1440` `IOSurface` 纹理上传 + 线性采样 + Alpha 混合 + `ScissorRect` + `IOSurface` 写回 PASS；
    - `WS-3` `RGBA16Float` HDR 中间层 → `BGRA8Unorm_sRGB` 硬件 sRGB 编码 PASS（`225,137,188,255`）；
    - `WS-4` Compute 5-tap 高斯模糊（`texture2d<read/write>`）PASS（`63,138,0,255`）；
    - `WS-5` 连续 60 帧 `2560×1440` 双缓冲 `IOSurface` 合成 PASS（**`0.199s` / `301.3 FPS` / `3.3 ms/帧`**）；
    - `WS-6` `Depth32Float_Stencil8` 模板裁剪蒙版、`WS-7` `MTLVertexDescriptor` + `UInt16` 索引绘制、`WS-8` 10-bit `BGR10A2Unorm`、`WS-9` 3 帧异步流水线并发提交全部 PASS。
  - **真卡 Metal 3 性能摸底（`--bench`，同机 7G100 vs AMD RX 6600）**：
    - Metal 3 特性集：`Common1/2/3=1, Mac2=1, Metal3=1, ArgBuf Tier 2, BC=1, RT=1` 与原生 AMD 完全对齐；
    - **FP32 Compute FMA**：7G100 **`10.21 TFLOPS`**（`0.084s`）vs RX 6600 `6.27 TFLOPS`（`0.137s`，+63%）；
    - **Private VRAM 带宽**（`32 MiB` 乒乓 × 100）：7G100 **`222.9 GB/s`**（`0.030s`）vs RX 6600 `184.3 GB/s`（`0.036s`，+21%，证实 `MTLStorageModePrivate` 在 GDDR6 显存满速运行）；
    - **3D 1080p 网格**（32,768 三角形 + Depth + Phong × 120 帧）：7G100 **`6,577.8 FPS`**（`215.5 Mtri/s`, `13.64 Gpix/s`）vs RX 6600 `17,590.2 FPS`，两卡中心渲染像素 **`[172,172,172,255]` 逐位一致**。
  - **Stage 4A 多进程独立 VM 架构调研（基于 Linux KMD 源码）**：
    - 确认当前 `LsDRM 1.1.2` 为单全局页表（单 `WindowServer` 桌面安全，但开多进程前必须隔离 VM）；
    - 7G100 硬件原生提供 `GFGPU_NUM_PROCID = 14`（[lisuan_procid.h:13](~/Downloads/Lisuan/driver-analysis/dkms/usr/src/lisuangpu-dkms-262.2.0.56/lisuan_procid.h#L13)）：`procid=0` 供内核全局映射（`ls_gf_set_mmu_pid_0_entry` 写 `mmu_base + 0x40 + i*4`，[misc.dis:2746](~/Downloads/Lisuan/driver-analysis/proprietary/misc.dis#L2746)），`procid=1..13` 供最多 13 个并发用户进程（超限按 LRU 复用）；
    - Ring0 提交时在命令流内直接通过 `ls_gf_hw_get_job_run_begin_cmds(..., procid)` + `ls_gf_get_tlb_inv_cmd(..., procid, vm_root_l0_offset, L0_dirty, ...)` 绑定每进程 L0 根表并刷 TLB（[gf_job.c:208-310](~/Downloads/Lisuan/driver-analysis/dkms/usr/src/lisuangpu-dkms-262.2.0.56/gf_job.c#L208-L310)），全套原语均已在 [ls_hw_primitives.h](~/WorkBuddy/2026-11-05-06-55-24/ls-drm/ls_hw_primitives.h#L46-L85) 就绪；
    - 改造计划：① 每 `owner_id` 独立 `ls_vm` + `procid`（1..13 LRU）；② 页表区扩至 16 MiB 或 L1/L2 放 sysmem；③ `LS_MAX_BOS` 扩至 `32768` + `lsdrm_close` 回收整棵 VM（先在离线压测跑通 8 进程并发再出上机清单）。
  - **Stage 4 全景源码调研（12 GiB VRAM / 硬件 Copy / GPU 软复位 / 原生显示，2026-12-01 03:36）**：
    - **12 GiB 完整显存解锁（零 Resizable BAR 需求）**：`lisuan_device.h:30-36` 定义 `dom_visual_vram=1`（`[0..256 MiB)` BAR0）与 `dom_invisual_vram=2`（`[256 MiB..12 GiB)` 纯 GPU 显存）；Metal `MTLStorageModePrivate` 永不 CPU `mmap`，只需给 `dom=2` 加跨度分配器并填 L2 PTE `pfn<<2` 即可释放全部 12 GiB GDDR6；
    - **硬件 Copy 引擎直拷贝（Stage 4B）**：`gf_trans.c:93-104` 提供 `gf_hw_get_raw_blit_cmds`（支持 `RB_INDEX_GCE` 或直接走 `RB_INDEX_GFX`），可将 `IOSurface` 经硬件 DMA 直接搬运至 `BAR0 + 0x0`，把 `LsVkDisplayPipe` 拷贝 CPU 占用降至接近 0%；
    - **GPU Hang 软复位（免拔电）**：`lisuan_ring.c:209-264`（`lisuan_sched_recover_gpu`）+ `misc.dis:1517`（`gf_reset_hw`）给出完整热恢复序列（`gf_reset_hw` → `gf_hw_mhb_init` → `lisuan_vm_reinit_bypass_pt` → 重建 Ring0 → `gf_init_gpu_state`）；
    - **原生显示演进（Stage 4C）**：`display/` 结构清晰（`disp_plane.c` 508 行 / `disp_crtc.c` 646 行 / `disp_pll.c` 445 行 / `disp_dp_aux.c` 2296 行），可拆为 **4C-1**（仅移植 `disp_plane.c` 硬件双缓冲 Page Flip，零 PLL/CRTC 风险）与 **4C-2**（EDID/DP AUX + 模式切换 + 多屏热插拔）。
- **Stage 3C 真卡实测里程碑 & Stage 3D 构建就绪（2026-12-01 04:06–05:11）**：
  - **04:06 启动**：加完 OpenCore `amfi=0x80 amfi_get_out_of_my_way=0x1` 后，`WindowServer(177)` 顺利加载 `NVMTLDriver.bundle` → `libvulkan_lisuan.dylib` → Linux `libvulkan_gf.so` 并完成 `vkCreateInstance`（零 AMFI/JIT 拦截），仅在 `open("/dev/dri/renderD128", O_RDWR)` 处被 Seatbelt 沙盒拦截；
  - **Stage 3C 沙盒穿透真卡 PASS（04:35:55–04:36:08）**：基于 `com.apple.WindowServer.sb:83`（`(allow iokit-open (iokit-registry-entry-class-prefix "IOAccel"))`）与 NullMoth `NVRM.cpp:2387`（`IOAccelNVRMBridge`），在 `LsDRM 1.1.3`（UUID `CA094A13-D02E-3A2D-B3AC-00C781ED93A3`）新增 `IOAccelLsDRMClient` 并在 [drm_backend.c](~/WorkBuddy/2026-11-05-06-55-24/ls-vk-bridge/drm_backend.c) 实现 IOKit 自动回退；插 7G100 冷启实测 **`WindowServer(177)` 成功初始化 7G100、翻译 Apple `CoreDisplay` / `QuartzCore` 着色器，并以 `2.72–10.33 ms/帧` 连续渲染写回 `2560×1440` 桌面 `IOSurface`（`G13 surface-out #1..#6`）**；
  - **Stage 3D 实测推进与 `LsAccel 1.0.6` 实测结果（05:15–06:22）**：
    - `05:31`（`LsAccel 1.0.3`）屏幕亮出鼠标指针；`05:43`（`LsAccel 1.0.4`）`LsVkAgdcControl` 应答 `0x980` 后 `Unable to find display pipe` 归零；`05:56`（`LsAccel 1.0.5`）`initFramebufferResource()` 4 次全部成功、`GATES: accel+0xc78=0x02 pipe 0 active(+0x298)=1 wsaaDefer(+0x282)=0`；
    - `06:19`（`LsAccel 1.0.6`，`197,584 B`，UUID `2DF023D5-011C-3BD3-BA5E-0B13867905D0`，[install-lsaccel-1.0.6.sh](~/WorkBuddy/2026-11-05-06-55-24/ls-accel/install-lsaccel-1.0.6.sh)）：`WindowServer` 成功打开 `IOAccelDisplayPipeUserClient2`（`type=4 -> 0x0`），`LsVkAgdcControl` 应答 K5 `0x921 (LINKCONFIG)` 与 `0x711 (PLANESCALER)`，**首次触发 `LsVkDisplayPipe::validateTransaction -> OK`**，但在 `performTransaction()` 前一步触发 `IOGraphicsAccelerator2::freeToPrepareMapping: failed to wire down video map. needed 14745600, used 14745600, size 0 bytes`（`0xe00002be`）。
    - `06:39:59–07:42`（**Stage 3D 亮屏突破与画质/稳定性收口**）：
      - **`LsAccel 1.0.7`**（`197,664 B`，UUID `6AB64E96-510E-3AF2-ADED-33D4007816AE`，[install-lsaccel-1.0.7.sh](~/WorkBuddy/2026-11-05-06-55-24/ls-accel/install-lsaccel-1.0.7.sh)）：经 `KDK_15.7.9_24G830.kdk` 反汇编证伪 `VRAM,totalsize` 猜想，按 `0x3a84e`/`0x3c1d9`（`cfg+0x20 -> +0x358`）与 `0x5621a`（`IOAccelVidMemory::wire -> allocPhysical`）修正后，**`06:39:59.522` 首次打印 `LsVkDisplayPipe: first frame presented 2560x1440 fmt=0x42475241 rows=1440 words=3686400`，7G100 显示器首次点亮输出 macOS 15 WindowServer 画面（持续 4,000+ 帧、`2.66 ms/帧`）**；
      - **`LsDRM 1.1.4`**（UUID `DE312087`）：将 `64 MiB CF` 压缩表迁至 12 GiB 显存顶端 `0x2FC000000`（`cl_base=0x17E00, cl_size=4`）并解锁 `11.68 GiB` `dom_invisual_vram`，锁屏时钟彻底清晰无青/黑孔洞；
      - **`LsDRM 1.1.5`**（UUID `31D772F9`）：按 `lisuan_gem.c:885-888` 与 `libvulkan_gf.so:0x193c46–0x193c51` 修复 `GF_GET_CELLINDEX`/`GF_ALLOC_CELL_INDEX` 返回 `0xFFFFFFFF` 关闭 0 号压缩槽踩踏，**地球壁纸 8×8 压缩花屏彻底消除，背景完全干净**；
      - **`LsDRM 1.1.6`**（`89,680 B`，UUID `16F59710-085D-3829-A2D0-823099E9EACA`，[install-lsdrm-1.1.6.sh](~/WorkBuddy/2026-11-05-06-55-24/ls-drm/install-lsdrm-1.1.6.sh)）：针对 6 份 `WindowServer-*.ips`（`libvulkan_gf.so+0x1c17b4` `create_chip_image()` NULL）新增 `[64..128 GiB)` GPUVA 空闲回收表并将 PT 页表区扩至 `16 MiB`（`LS_MAX_PT_L2=4096`），离线回归 `PASS`，待安装验收；
      - **文字错位根因免重启复现**：本机真卡 `MTLBuffer` 线性纹理实测证实 `libvulkan_gf.so` 忽略 `VK_EXT_image_drm_format_modifier` 的自定义 `rowPitch`（`64×64 BGRA8 pitch=1024` 第 0 行 64/64 PASS、第 1–63 行全错；自然行距 `R8Unorm pitch=256` 4096/4096 PASS），下一步在用户态 `NVMTLDriver` 关闭 7G100 的 `g_linmod` 即可修复（全部版本审批与负结果明细见 [Lisuan-新路线-实测与审批索引.md](~/WorkBuddy/2026-11-05-06-55-24/Lisuan-新路线-实测与审批索引.md)）。

---

## 4. 工程纪律与开源合规约定

1. **硬件/内核铁律**（见 [AGENTS.md](~/WorkBuddy/2026-11-05-06-55-24/AGENTS.md)）：
   - 任何涉及 kext 或写硬件的版本，必须先出变更清单（改动点、源码/反汇编依据、单一判据、风险、回退方案），经用户批准后再写代码；
   - kext 安装/卸载必须冷启动（关机 → 拔 AC 30 秒 → 开机），开机后用 `kmutil showloaded` 核对版本与 UUID；
   - 涉及 `/Library/Extensions` 或 `/var/db` 的命令由用户使用 `sudo` 手动执行，并标明风险等级；
   - 构建/安装 kext 前须通过 `/usr/bin/python3 tools/grounding_gate.py <版本号>` 检查。
2. **许可证与归属**：
   - 复用/改编自 [nvidia-macos-driver](~/Documents/GitHub/nvidia-macos-driver) 的文件须在文件头注明来源、作者（NullMoth Systems）及 `PolyForm Noncommercial 1.0.0` 许可；
   - 移植自 [lisuangpu-dkms-262.2.0.56](~/Downloads/Lisuan/driver-analysis/dkms/usr/src/lisuangpu-dkms-262.2.0.56) 的代码保留原版权与 `Dual MIT/GPLv2` 声明。
3. **本机工具链注意**：
   - Python 一律使用 `/usr/bin/python3`（勿用 miniconda python）；
   - 链接 Mach-O 二进制/动态库前先 `rm -f $@` 再重新链接并 `codesign -f -s - $@`，避免 XNU vnode `cs_blob` 缓存异常。

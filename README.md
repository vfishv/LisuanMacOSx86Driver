# Lisuan LX 7G100 创始版 — macOS 15 (x86_64) GPU Driver Stack

**中文** | [English](README_EN.md)

> 面向 **砺算科技（Lisuan Tech）LX 7G100 创始版（Founders Edition）**（PCI `4c54:5006`，48 CU / 12 GiB GDDR6，固件 `v2.7.2_80a8b7`）的 macOS 15 Sequoia x86_64 全栈开源显卡驱动、Metal 3 / Vulkan 1.3 渲染管线、VideoToolbox 硬件视频解码与原生硬件监控应用。
>
> **交流群（QQ）**：`1125744009`

---

# 目前的问题

- 调整显示器分辨率可能导致黑屏或闪烁（如切换 Dell 显示器分辨率时出现闪烁）
- 高负载 3D / WebGL 游戏（如 Saltline）在 `LsDRM 1.3.26` + `NVMTLDriver F6EBF9E8` 下已消除死机、WindowServer 40s watchdog 与桌面卡死，硬件 DCC/CF 显存压缩池（`debug.lsdrm_cf_enable=1`）、64 KiB 显存大页（`debug.lsdrm_huge_page=1`）与 `debug.lsdrm_hw_limit=4` 均已默认启用，稳态帧率提升至 `39.5 fps`（开箱默认）/ `44.7 fps`（中位 `59.2 fps`，启用 `RO=2`）；画面水平断裂（上下不一致）与固件 Boost 开关仍在待办中

---

## 实测软硬件环境

| 项目 | 已验证版本 |
|---|---|
| **显卡型号** | **砺算科技 LX 7G100 创始版**（PCI `4c54:5006`，48 CU / 12 GiB GDDR6，FW `v2.7.2_80a8b7`） |
| **操作系统** | **macOS 15.7.9 Sequoia**（Build `24G830`，x86_64） |
| **黑苹果引导** | **OpenCore `1.0.8`**（`REL-108-2026-09-27`） |
| **Xcode / SDK / KDK** | **Xcode `26.3`**（`17C529`）· **macOS SDK `26.2`**（`25C58`）· **Apple Clang `17.0.0`** · **`KDK_15.7.9_24G830.kdk`** |
| **必需 `boot-args`** | `amfi=0x80 amfi_get_out_of_my_way=0x1`（见下方说明与 [how2Build.md](how2Build.md)） |
| **官方 Ubuntu 驱动** | [砺算科技驱动下载中心（Linux / Ubuntu）](https://www.lisuantech.com/driving-center/download?type1=4&type2=7&type3=2) |

---

## 功能支持与待办列表

| 状态 | 类别 | 功能项 | 说明 |
| :---: |---|---|---|
| ✅ | 显示 | 纯单卡混刷双屏（4K@120Hz + 2K@60Hz）& 10-bit 硬件管线 / Gamma LUT（`LsGopFB 1.2.6`） | 拔掉副卡独立启动，支持双屏扩展、原生 **4K@120Hz（HBR3 + DSC + 1C4P PLL）+ 2K@60Hz 混刷双屏**、HiDPI 动态切分辨率（modeset 静音 Flip/VBL + 双缓冲清零防闪烁）、10-bit 硬件扫描（`DISP_FB_FMT_X2R10G10B10` / `kIO30BitDirectPixels` + ABI v4 `scanout_30bit`，支持 `-lsno10bit`）、每头 256×30-bit 硬件 CRTC Gamma LUT、`Reg_Sr_2f.Epl0_Vsync_On_Flip` 硬件 VSync 边沿翻页、`LsGopFBWaitFlip` 锁存等待与 `Rback_Vcounter` 硬件锁相 VBL |
| ✅ | 显示 | DP 热插拔 & DPMS 息屏唤醒 | 显示器热插拔与息屏/亮屏稳定恢复 |
| ✅ | 显示 | 7G100 硬件 DMA Blit + 双缓冲 VSync 原子硬 Flip | 100% 硬件呈现，Blit 前确认上一帧翻页已锁存，消除拖动撕裂锯齿 |
| ✅ | 渲染 | Metal 3 / Vulkan 1.3 / OpenCL 硬件加速 | `NVMTLDriver.bundle` + `libvulkan_lisuan.dylib`，Geekbench 7 Metal `12010` / OpenCL 全通 |
| ✅ | 渲染 | 全应用沙箱直连（`LsAccel 1.1.12`） | `IOAccelerator` 沙箱代理，WindowServer / Safari / Chrome / 微信 / IDE 等 0 崩溃；支持实时 `PerformanceStatistics` GPU 遥测、逐进程 `IOAccelSubmitter2`（活动监视器 `% GPU` / `GPU 时间`）、跨进程共享 VRAM 生命周期钉住、反向 DMA `pageoff`、翻页前 VSync 等待、`IOSurface::getLockSeed()` ABI v2 零拷贝一致性传递、10-bit `X2R10G10B10` 扫描适配（`l10r` 零拷贝 DMA Blit + `BGRA`/`RGhA` 8↔10-bit 无色偏转换），以及 `start()` 静态预缓存 9 个高频平台函数 `OSSymbol *` |
| ✅ | 显存 | 完整 12 GiB GDDR6 显存与零泄漏资源管理 | 128 并发 VM、每进程动态 65,536 BO 表、Free-only 区间分配器、262K O(1) Umap、退出/注销 100% 零泄漏 |
| ✅ | 性能 | 独立硬件拷贝环 Ring1（`RB_INDEX_GCE`）+ 片上 VRAM → BAR0 零拷贝扫描输出（`LsDRM 1.3.26` + `LsAccel 1.1.12` + `NVMTLDriver F6EBF9E8`） | 启用 7G100 独立硬件拷贝环 **Ring1（`RB_INDEX_GCE`, BAR2 `0x10010..0x1001c`）** 走 `procid=0` + Bypass 窗口与 3D/Compute Ring0 硬件并行承接 4K@120Hz 零拷贝扫描输出 Blit（支持 `debug.lsdrm_gce_blit=0/1` 热切与 `-lsgceoff` 急停）；叠加 `SURF_PUBLISH` 双槽乒乓 PT 缓存、16 槽双缓冲乒乓 + 片上 GDDR6 局部脏区恢复 + `UNPUBLISH` + `IOSurface::getLockSeed()` 校验，实机 `gce_blits/zc_blits = 13,073/13,073（100%）`、`WindowServer` Ring0 GPU 占用 **`297.9 → 120.2 ms/s（-59.6%）`**、Ring0 `submits/s` **`-28.9%`**、双屏无花屏无撕裂无闪烁（开机默认 `zerocopy=1` / `gce_blit=1`） |
| ✅ | 性能 | App → WindowServer 跨进程 IOSurface VRAM 零拷贝与低延迟围栏（`LsDRM 1.3.26` + `LsAccel 1.1.12`） | 实机 A/B 测得 2560×1440 双进程 **`34.8 → 651.0 FPS (+1771% / 18.7×)`**、`[WS-5]` **`290.5 → 1036.1 FPS (+257% / 3.6×)`**；内核 `IOSurface` 生命周期钉住 `4096` 槽精确零泄漏（`pins - unpins == shared_surfs`）；三段自适应亚毫秒围栏等待（`debug.lsdrm_fastwait=1`，99.8% 命中 200 µs 段）、O(1) 哈希与 Ring0 栈缓冲均已实机验通；默认 `debug.lsdrm_surfshare=0`（4K 桌面实测 `LINEAR` 退化反降速）/ `debug.lsdrm_zerocopy=1` / `debug.lsdrm_gce_blit=1`（均支持 `sysctl` 热切换） |
| ✅ | 性能 | 7G100 硬件 DCC / CF 显存压缩池 + 64 KiB 显存大页默认启用（`LsDRM 1.3.26`） | ① **硬件 DCC/CF 压缩池**：对齐 Linux `lisuan_gem.c:1710` 将 CF 表置于 `dom_invisual_vram` 底部 `0x10000000`（`cl_base=0x00800`、`MMIO 0x18034=0x04000800`、`DMC=0x89240492`），按实测 6-MHB `22/21` 线性映射律预留完整 `80 MiB`（`[0x10000000..0x15000000)`）与顶部 `373 MiB gap_size`，开机默认 `debug.lsdrm_cf_enable=1`（`-lscfoff` 急停）；② **64 KiB 显存大页（`MEM_TYPE_64KB`）**：对齐 Linux `lisuan_drv.c:310` / `lisuan_vm_cpu.c:61,195-219`，4K/64K 虚拟地址池硬隔离（零冲突）、仅 `>= 64 KiB` VRAM BO 启用大页（`< 64 KiB` 保持 4 KiB 零 BAR0 膨胀），开机默认 `debug.lsdrm_huge_page=1`（`-lsnohugepage` 急停），4K 64 MiB RT 写带宽在 DCC 之上再提 **`+9.8% ~ +15.6%`**（未压缩 `197 → 221–228 GB/s`、DCC `377 → 414–419 GB/s`），全套回归（`test_cf_profile` 20/20、`test_cf_decode3` 7/7、`--ws-preflight` 9/9、VC9000E/D 硬编硬解 4/4）全部零错、`reset_count=0` |
| ✅ | 性能 | `NVMTLDriver` `-O2` + 解锁异步提交 + 默认 BAR0 GDDR6 + Compute PSO 缓存 + 异步上传池 + 融合 `SurfaceOut`（`F6EBF9E8`） | 解锁 `nvmtlSubmitAheadUnlocked` 异步提交（消除 `CrGpuMain` `69.3% → 0.0%` 类锁阻塞，`sched_throttles -61.3%`，`NVMTL_AHEAD_LOCKED=1` 回退）；7G100 开箱默认启用 `<= 256 KiB` / `48 MiB` BAR0 硬件一致直通 GDDR6 VRAM（`Type 2`，索引绘制 VRAM 命中 `8.1% → 99.7%`）+ 可选 `NVMTL_SHARED_VRAM_RO=2` 大缓冲 12 GiB VRAM 加速（Saltline `32.0 → 39.5 fps` 默认 / **`44.7 fps` + `59.2 fps` 中位** `RO=2`）；叠加 SHA-256 Compute PSO LRU 缓存（**`6.9×`**）、16 槽 `HOST_CACHED` 异步上传池 + `200 ms` `LS_ZC_OP_QUERY` 缓存 + `didModifyData` 直通（2K 异步上传 **`2.71×`**、`didModifyData` **`920×`**）与融合 `SurfaceOut`（`189.9 → 272.9 FPS +43.7%`） |
| ✅ | 稳定性 | GPU Hang 硬件软复位 & VPU 恢复（`LsDRM 1.3.7`） | 完整移植 `gf_reset_hw`（92 步 MMIO 逐位校验），软复位后自动重建 VC9000D/E VCMD，Blit 超时放宽至 2000 ms，`1.3.7` 新增 `LsDRMGetTelemetry` 遥测接口 |
| ✅ | 监控 | 活动监视器整卡 + 逐进程 GPU 统计 & `LisuanMonitor.app`（`LsDRM 1.3.16` + `LsAccel 1.1.10`） | 系统活动监视器 GPU 标签页 / `⌘4` 历史曲线支持整卡占用率、温度、风扇、VRAM 与**逐进程 `% GPU` / `GPU 时间`**（经 `LsVkProcSubmitter : IOAccelSubmitter2` 实时发布，实机 11 进程验通，支持 `-lsprocstatsoff`）；`LisuanMonitor.app`（`1.0.1` 金色 7G 图标）提供 6 路片上温度、功耗、电压、7 路频率与 25 Hz 占用率 |
| ⬜ | 电源 | 整机 S3 睡眠 / 唤醒实机验收 | `LsDRM 1.3.0` `setPowerState` 框架已合入，待实机完成 `pmset sleepnow` 唤醒验证 |
| ✅ | 性能 | 4K@120Hz 桌面提交与 `WindowServer` 合成开销优化（P1-A + P1-B + P3） | 已完成 Compute PSO 缓存（`6.9×`）、异步上传池与查询缓存（`2.71×`）、独立硬件拷贝环 Ring1（`RB_INDEX_GCE`，`WindowServer` Ring0 GPU **`-59.6%`**）及内核 `pa0`/`OSSymbol` 预缓存（注：`surfshare=1` 因 4K 强制 `LINEAR` 退化保持默认 `0`） |
| ⬜ | 音频 | DP / HDMI 硬件音频输出（PCI `4c54:5010`） | 接入 7G100 板载 HDA 音频控制器 |
| ✅ | 媒体 | 硬件视频解码引擎（VC9000D VCMD + `gf_drv_video.so`） | 已在 macOS 15 真机跑通 22 个硬件 Profile，H.264 128×128 首帧硬件解码 NV12 像素与 FFmpeg 软解 **0 误差（`max_diff=0`）** |
| ✅ | 媒体 | VideoToolbox 硬件视频解码插件（`liblsvt_h264.dylib`） | 已接入 `NVMTLDriver.bundle` 自动注册，支持 **H.264**（1080p `149.3 FPS`）、**HEVC 8/10-bit**（720p `228.9/176.9 FPS`、4K Main10 `40.5 FPS`）与 **AV1 8/10-bit**（720p `290.7/185.9 FPS`、4K 10-bit `48.7 FPS`，已修复 Chrome 多标签页暂停切换与动态切分辨率死锁），NV12/P010 输出与 FFmpeg 软解 **0 误差（`max_diff=0`）** |
| ✅ | 媒体 | VideoToolbox 硬件视频编码引擎（VC9000E，H.264 / HEVC） | 已打包进 `liblsvt_h264.dylib`（自动注册，支持 `LS_NO_VPU_ENC=1` 开关），`VTCompressionSession` 原生命中硬件（`UsingHardwareAcceleratedVideoEncoder=TRUE`），实测 **H.264**（1080p `127.1 FPS` / 720p BGRA 录屏全链路 `135.0 FPS`）与 **HEVC**（1080p 全链路 `92.9 FPS` / 720p BGRA `146.9 FPS`）编解码闭环零错误（注：官方 `gf_drv_video.so` 未开放 AV1 编码） |
| ⬜ | 兼容 | 白名单零排除（清理 `nvmtl-allow.txt` 剩余 3 项） | 修复 `-SecurityAgent`（`SCNMTLMorphDeformer`）与优化 `-VTDecoderXPCService` / `-WallpaperVideoExtension` |
| ⬜ | 显示 | HDR10 元数据输出（`disp_hdr.c`） | 10-bit `X2R10G10B10` 硬件扫描与 `LsAccel` `l10r`/`BGRA`/`RGhA` 转换已打通，待接入 macOS HDR10 开关与静态元数据下发 |
| ✅ | 渲染 | WebGL 单元素采样器数组兼容（`fps3ademo-saltline` 白屏修复，`libnvmtl_translate FF0EEC74`） | 补丁 [translator-single-element-sampler-array.patch](patches/translator-single-element-sampler-array.patch) 修复 `metal2vulkan` 对 Three.js/ANGLE `array<sampler, 1>`（`byval([1 x ptr addrspace(2)])`）翻译拒收导致的 GPU 进程崩溃与 WebGL 白屏，已接入 CI 自动编译并实机验通 |
| ✅ | 稳定性 | `LsDRM` Ring0 流控 / `kcmd` 防覆写 / 真 `drm_syncobj` / 高 DMA 上限与 WindowServer 40s Watchdog 根治（`LsDRM 1.3.26` + `libvulkan_lisuan 6ED78880`） | 补齐 Ring0 `mmio_head` 空间校验、64 KiB `kcmd`（2048 槽）退休保护、非强抢无锁 `procid` 驱逐、真实 `LS_GF_CS` `signal_objects` + `DRM_IOCTL_SYNCOBJ_WAIT`、WindowServer/Blit 高优直通与 `hw_limit=4`（普通应用双在途防串行限流）；`1.3.21+` 进一步将 `LS_MAX_DMA_PER_CS` 提至 `1000`、`LS_MAX_CS_SYNCOBJS` 提至 `256`（`>16` 堆路径降栈）、保护 VPU `dma_count==0` 分发不误劫持 GFX 围栏、新增 `LS_GF_CS` 错误日志与 `WAIT_SUBMIT >5s` 二进制 syncobj 排空兜底，实机 `reset_count=0`、`syncobj_timeouts=0`、`--ws-preflight 9/9 PASS` |
| ⬜ | 显示/性能 | 重度 WebGL/3D 画面水平断裂（Tearing）与固件 Boost 超频开关 | 纯用户态解锁提交、BAR0 直通 GDDR6（Saltline `32.0 → 39.5/44.7 fps`）与 `LsDRM 1.3.26` 硬件 DCC/CF 显存压缩池 + 64 KiB 大页 + `hw_limit=4` 均已默认开启；剩余待办为固件 Boost 开关与重度 3D 画面水平断裂 |
| ⬜ | 进阶 | 超频模式开关（Boost Mode：1836 → 1998 MHz） | 待提取 Windows 驱动 MCU 邮箱 Boost 命令号后接入 `LsDRM` 与 `LisuanMonitor.app` |
| ⬜ | 体验 | 全栈内核日志默认静默（`-lsverbose` 开关） | 日常运行零多余内核日志 |

---

## 架构总览

```text
+-------------------------------------------------------------------+
|  macOS Apps / WindowServer / CoreAnimation / Metal 3 / OpenCL     |
+---------------------------------+---------------------------------+
|   NVMTLDriver.bundle (Metal 3)  |       LisuanMonitor.app         |
|   libnvmtl_translate.dylib      |  (菜单栏 + 60s 曲线 + CLI)      |
+---------------------------------+----------------+----------------+
|   libvulkan_lisuan.dylib (ls-vk-bridge)          |                |
|   -> ELF Host: libvulkan_gf.so + libSC.so        | sysctl / IOKit |
+---------------------------------+----------------+                |
|   LsAccel.kext (1.1.12)         |                                 |
|   IOAccelerator 代理/遥测/逐进程|                                 |
+----------------+----------------+----------------+----------------+
| LsGopFB.kext   |         LsDRM.kext (1.3.26)                      |
| (1.2.6)        |  MMU/PT · Ring0(GFX) + Ring1(GCE) · Zero-Copy    |
| VSync硬Flip/LUT|  VPU · 共享显存 · MCU 传感器 · GPU 软复位 · 遥测 |
+----------------+--------------------------------------------------+
|         Lisuan LX 7G100 创始版 Hardware (PCI 4c54:5006)           |
+-------------------------------------------------------------------+
```

---

## 目录结构

| 目录 / 文件 | 说明 |
|---|---|
| `ls-drm/` | `LsDRM.kext` 内核渲染驱动、硬件原语校验（`verify_hw_primitives.c`）与离线回归（`test_render_core_offline.c`） |
| `ls-gopfb/` | `LsGopFB.kext`（含 `LsAmdGopFB` 单卡 WSAA 子类、DDM 显示/热插拔/DPMS/硬 Flip） |
| `ls-accel/` | `LsAccel.kext`（`IOAccelerator` 沙箱代理与硬件 DMA Blit 呈现管线） |
| `ls-vk-bridge/` | `libvulkan_lisuan.dylib` Vulkan 1.3 桥接层、ELF 宿主加载器与 IOKit DRM 传输层 |
| `ls-metal-plugin/` | `NVMTLDriver.bundle` Metal 3 插件、`stage2_metal_test` 回归测试与部署脚本 |
| `ls-vpu/` | `liblsvt_h264.dylib` VideoToolbox 硬件视频解码（VC9000D）与硬件视频编码（VC9000E） |
| `ls-gpu-monitor/` | `LisuanMonitor.app` 原生 macOS GPU 实时监控应用（Cocoa + IOKit + Metal） |
| [LICENSE](LICENSE) | PolyForm Noncommercial License 1.0.0 完整许可协议文本 |
| [how2Build.md](how2Build.md) | 完整环境配置、AMFI 参数说明、编译构建、安装部署与排障指南 |
| [Lisuan-待办与优化清单.md](Lisuan-待办与优化清单.md) | 当前基线快照、已完成里程碑与后续 P1/P2 优化清单 |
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

# 硬件编码（H.264 / HEVC）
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
  - 本项目自研的 `ls-drm/`、`ls-gopfb/`、`ls-accel/`、`ls-vk-bridge/`、`ls-gpu-monitor/` 源码在不违反上述第三方条款的前提下亦遵循本项目协议。
- 官方闭源用户态二进制（`libvulkan_gf.so`、`libSC.so`）**不包含在本仓库中**，请用户自行从砺算官方渠道下载并遵守砺算科技软件许可协议。

---

## 免责声明（Disclaimer）

1. **非官方社区项目**：本项目为个人技术研究与社区实验性质，与 **砺算科技（Lisuan Tech）** 及 **Apple Inc.** 无任何官方关联、背书或技术支持关系。相关商标与专利归各自权利人所有。
2. **无担保（AS-IS）**：本软件及文档按“现状（AS IS）”提供，不附带任何明示或默示的适销性、特定用途适用性或不侵权担保。
3. **内核与硬件风险**：本项目包含运行于 macOS 内核态（Ring 0）的第三方 `.kext` 驱动，可能导致系统崩溃（Kernel Panic）、黑屏无法启动、数据丢失或极端情况下的硬件异常。**请务必在非生产测试机上使用，并在操作前完整备份重要数据与 EFI 引导。**
4. **系统安全降级提示**：加载未签名内核扩展及第三方 Metal 驱动需要关闭 SIP 并配置 `amfi=0x80 amfi_get_out_of_my_way=0x1`，这会显著降低 macOS 的代码签名与库校验防护等级。请充分了解相关安全风险后自行决定是否使用，一切后果由使用者自行承担。

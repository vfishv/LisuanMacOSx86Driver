# Lisuan 7G100 macOS 15 驱动 — 待办与优化清单

> **最后更新**：2026-12-07 12:50  
> **当前分支 / 提交**：`main`（已冷启验通 **`LsDRM 1.3.36`** `D35EC15E` + **`LsAccel 1.1.13`** `14574350` + **`LsGopFB 1.2.16`** `5E0E8225` + **`LsAudio 1.0.1`** `2C304118` + **`libnvmtl_translate v3.2`** `7513AB19` + **`liblsvt_h264`** `0277EA2B` + **`NVMTLDriver`** `AF0F45D8` + **`libvulkan_lisuan.dylib`** `41EDA54E`：涵盖 MCU Boost Lock、Guilty VM 隔离、双向量 PCIe MSI（Vector 0 围栏快路径 + Vector 1 MHB 故障/热告警/可选显示中断）、A1 硬件时钟门控默认开启、`libvulkan_gf.so` `os_wait_from_cpu` 挂死盲区修补、**阶段 1 智能门控 + 阶段 2A 2D Tiled 跨进程 `IOSurface` 共享显存开机默认启用（`LsDRM 1.3.36` `debug.lsdrm_surfshare=1`，`row % 32` 全 7 组 `dst_sub256` 32B 步长硅片验通，叠加沙箱 `ls_nvk_surfshare_caps` 探测与 `pipe()` 占位 fd 回退让 Chrome/Electron/Safari 严格 GPU 沙箱全通，`test_surfshare_2proc` 13/13 达 `554.3 FPS` / `7.37×`）+ `SURF_PUBLISH` VA 区间精准失效（`pub_cache_hits` 命中率 `1.81% → 99.95%`）**、**纯用户态四波高 Draw-Call 优化（分级精简 `VkDescriptorSetLayout` + SPIR-V 紧凑 Binding `0..33` + 分 Set 增量绑定 + 零时钟 trace + 零 ARC / `last_p == p` / `UBO_ONLY` 尾区跳过 + Wave 4 `buf_addr` 影子/`TEX16` 16 槽裁剪/1024 槽页/连续顶点批量绑定/`supportsFamily:` O(1) 缓存，Chrome WebGL Aquarium 10,000 条鱼 `10 → 40 FPS` / `4.0×`、30,000 条鱼实机达 `25–26 FPS`，10k-draw 编码 `19.4×` / `132.2 FPS`）**、DP VRR、硬件光标、DP HDR10、DP VESA Full Range（根治 DELL 发白）、按需热插拔 DP/HDMI 硬件音频、PCIe `maxTransferRate` 回退，以及白名单零排除（`*`）！）  
> **关联文档**：[Lisuan-路线图与进度总览.md](Lisuan-路线图与进度总览.md) · [README.md](README.md) · [how2Build.md](how2Build.md)

---

## 1. 当前基线快照

| 模块 | 当前已装机版本 | 当前磁盘最新构建 | 状态 |
|---|---|---|---|
| `LsDRM.kext` | **`1.3.36`** (`D35EC15E`) | **`1.3.36`** (`D35EC15E`) | ✅ 已冷启验通！在 `1.3.34` 基础上，**`1.3.35` 放宽 2D Tiled `surfshare` 行步长至 `row % 32`（覆盖任意宽度窗口，7G100 硅片全部 7 组 `dst_sub256` 0 误差）并新增 `SURF_PUBLISH` VA 区间精准失效（`pub_cache_hits` 命中率 `1.81% → 99.88%`，新增 `pub_cache_misses`/`pub_cache_invs`）**；**`1.3.36` 将 `debug.lsdrm_surfshare` 开机默认置 `1`**（保留 `-lssurfshareoff` 与 `sysctl` 急停，真实桌面冷启 `6,047` 次零拷贝 2D Tiled 提交、`51/51` GCE 解块 `pageoff_fail=0`、`reset_count=0`、`mhb_pf=0`） |
| `LsGopFB.kext` | **`1.2.16`** (`5E0E8225`) | **`1.2.16`** (`5E0E8225`) | ✅ 已冷启验通！涵盖 4K@120Hz + 2K@60Hz 混刷双屏、`1.2.8` 原生硬件光标平面、`1.2.9–1.2.12` 息屏 HPD 唤醒 + 单屏预留空闲 Head 1 随时热插副屏 + **DP Adaptive-Sync / FreeSync VRR 孪生模式**、`1.2.13` 副屏热插拔黑屏根治、`1.2.14` **DP HDR10 静态元数据**（DELL U2725QE 开启 Smart HDR 后免重启热更新 `IOFBTimingRange` 与 53 档 HDR10 孪生模式，macOS 系统设置原生出现「高动态范围（HDR）」开关）、`1.2.15` GPU 侧 HAU/ELD DP 音频桥接 + 多屏 `debug.lsgopfb_hdr*` 聚合观测，以及 **`1.2.16` DP VESA Full Range（0–255 / 0–1023，`MSA MISC0[3]=0` 根治 DELL U2725QE 画面发白，支持 `debug.lsgopfb_dp_range=0/1` 零灭屏实时切换）+ 恒等 Gamma LUT 10-bit 无损旁路** |
| `LsAudio.kext` | **`1.0.1`** (`2C304118`) | **`1.0.1`** (`2C304118`) | ✅ 已冷启验通！独立原生 `IOAudioFamily` 驱动（零 Lilu / 零 `AppleALC` / 零 `AppleHDA` 补丁，与板载 Realtek `AppleHDAController` 100% 共存），直驱 PCI `4c54:5010`（实测 `GCAP=0x4001` 4 路 OSS / 64OK、`STATESTS=0x2` CAD 1、Codec `0x4c545020`、4 个 DP 输出 Pin）；**`1.0.1` 升级为按需热插拔动态发布**（`published=0x9 == eld_mask=0x9`，仅显示接入的 `DELL U2725QE` 与 `HD270 DP`，未接空口彻底隐藏；稳定端口 UID `LsAudio:4c54:5010:DP_A..D`；异步 `stopAudioEngine()` + `terminate(0)` 防死锁；`-lsaudioallpins` 可强开全 4 口），支持 44.1/48/96/192 kHz × 16/24-bit 立体声 LPCM、纯整数无 SSE 裁剪器（`fp_insns=0`、0 LSB 误差）+ 原生音量滑块与静音、纯硬件 MSI 环回中断（`msi=1`、`timer_cnt=0`），支持 `-lsaudiooff` 急停 |
| `LsAccel.kext` | **`1.1.13`** (`14574350`) | **`1.1.13`** (`14574350`) | ✅ 已冷启验通！在 `1.1.12`（`IOSurface::getLockSeed()` ABI v2 + `start()` 预缓存 9 个高频 `OSSymbol *` + 10-bit `l10r`/`BGRA`/`RGhA` 转换）基础上，`1.1.13` 新增 200/s 内核日志限速（#382） |
| `libvulkan_lisuan.dylib` | **`41EDA54E`** | **`41EDA54E`** | ✅ 已实机验通！含真实 `drmSyncobj*`、IOKit-first 零泄漏、`libSC.so` `MVT::i8` 修复、`libvulkan_gf.so` `os_wait_from_cpu`（`0x1796c0`）三阶段单调墙钟 + `LS_GF_SYNC_WAIT` 升级修补、v4 导入元数据与 `LS_DRM_IOCTL_SURF_OPEN_V2` 2D Tiled/`EXISTING_ONLY` 适配，以及 **沙箱安全 `ls_nvk_surfshare_caps()` 零副作用 ioctl 探针** |
| `libnvmtl_translate.dylib` | **`7513AB19`** | **`7513AB19`** | ✅ NullMoth `v3.2` + `patches/translator-single-element-sampler-array.patch`（单元素采样器数组修复 + v3.2 翻译稳定性改进） |
| `liblsvt_h264.dylib` | **`0277EA2B`** | **`0277EA2B`** | ✅ VC9000D 硬解（H.264 / HEVC / AV1）+ VC9000E 硬编（H.264 / HEVC）统一 VideoToolbox 插件，带 `LS_NO_VPU_ENC=1` 开关 |
| `NVMTLDriver.bundle` | **`AF0F45D8`** | **`AF0F45D8`** | ✅ 已实机验通（Wave 4 + 沙箱零拷贝全通，纯用户态 `-O2`）！在 `D3E34CAC`（四波高 Draw-Call 优化 + 2D Tiled `row % 32` 放宽 / Linear 严保 `256 B`）基础上，**新增 `nvmtl_ls_surfshare_poll` 沙箱 `EPERM` 回退调用 `ls_nvk_surfshare_caps()` 及 `/dev/null`→`pipe()` 占位 fd 回退**，彻底打通 Chrome / Electron / Safari 严格 GPU 沙箱的 2D Tiled 跨进程零拷贝（双重禁止沙箱下 2560×1440 双进程 `79.2 → 336.6 FPS / +4.25×`、`pageoffs_tiled +11/11`）；实机 Metal 10k-draw 编码 **`71.26 → 3.67 ms`（`19.4×`，`132.2 FPS`）**、2k Three.js 多材质 **`22.25 → 2.82 ms`（`7.9×`，`117.9 FPS`）**、Chrome WebGL Aquarium 10,000 条鱼 `10 → 40 FPS (4.0×)` / **30,000 条鱼 `25–26 FPS`（Chrome GPU `nvmtlSurfaceOutFusedReadback` `memmove` 归零，`WindowServer` CPU `58.7% → 49.6%`）**、`--ws-preflight` 9/9 PASS（`[WS-5]` `1050.1 FPS`）、`test_tier_switch` 5/5 PASS、`test_dyn_stride_switch` PASS、`test_surfshare_2proc` 13/13 PASS（**554.3 FPS**） |
| `LisuanMonitor.app` | **`1.0.2`** | **`1.0.2`** | ✅ 原生菜单栏 + 暗色仪表盘 + `--once` CLI + 金色 `7G` Dock 图标 + MCU Boost 交互开关 |

---

## 2. 已完成里程碑

- [x] **Stage 0 ~ Stage 5 全通**：Metal 3 / OpenCL、12 GB VRAM、双屏扩展、原生 4K/HiDPI 动态切分辨率、DP 热插拔、DPMS 息屏唤醒、7G100 硬件 DMA Blit + 双缓冲原子硬 Flip、Geekbench 7（Metal `12010` / OpenCL 跑通）。
- [x] **纯单卡 7G100（拔掉 AMD）双屏无黑屏全通**（`v1.2.6-singlegpu-dual-monitor-pass`）：
  - 反汇编 `CoreDisplay.framework` 定位 `GetGPUVendorForFramebufferService` 类名匹配；
  - `LsGopFB 1.2.1` 新增空子类 `LsAmdGopFB : public LsGopFB`，单卡触发 `kIOWSAA = 0x80000013 → 0x11`，双屏 100% `HW-BLIT + Flip` 零报错。
- [x] **全应用沙箱直连与崩溃清零**（`LsDRM 1.2.6` + `LsAccel 1.1.4`）：紧凑句柄 `[1..65536]` + `IOAccelerator` 沙箱代理，Chrome / 微信 / Antigravity 等 0 崩溃。
- [x] **日志静默与临时文件清理**：`NVMTLDriver` 默认仅记 `LOG_ERR`（`/tmp/nvmtl.log` 降至 449 B），`LsGopFB` 关闭 DDM hex 刷屏，清理 607 个 `dump_dxil_*.bin`。
- [x] **`NVMTLDriver` `-O2` + 关闭 4 项重型诊断**（`26c5207`）：关闭默认 `NVMTL_DISPATCH_WITNESS` / `NVMTL_LOSS_RECORDS` / `NVMTL_TABLE_SHADOW` / `NVMTL_INDIRECT_WITNESS`，`WindowServer` CPU 从 `97.5%` 降至 `79.2%`，`--ws-preflight` 9/9 PASS。
- [x] **`LsDRM 1.2.7` + `LisuanMonitor.app` 上机验通**（`1768f5c`）：空 L2 页表实时回收 + 同进程 `task_t` 引用计数 + MCU 邮箱传感器（`v2.7.2_80a8b7`，6 路核心温度 `39–47°C`、风扇 `1706 RPM`、功耗 `96 W`、电压 `905/765 mV`、7 路模块频率、VRAM `1.44 / 12.00 GiB`、25 Hz Ring0 占用率）全通，`verify_hw_primitives` 28/28 PASS。

---

## 3. 待办列表（按优先级）

### P0 — 稳定性与容量上限（当前首要，由 1.2.7 实测水位暴露）
- [x] **内核根治 65,536 BO/Umap/16K-Span 天花板 + 进程退出零泄漏（`LsDRM 1.2.8` + `libvulkan_lisuan 9FCD87EA` 上机验通）**
  - 每进程独立动态 BO 句柄表（`vm->bos` 2048→65536）、Free-only 排序区间分配器（实测 1,345 MiB 仅占 73 spans）、`LS_MAX_VMS 64→128`、`kMaxUserMaps 65536→262144`（O(1) 游标）。
  - `libvulkan_lisuan` 统一优先走 `IOAccelLsDRMClient`（`drmGetDevices2` + `b_open`），实测 `LisuanMonitor --once` 退出前后 `VMs=33/33`、`Umaps=33098/33098` 精确归零，`lsof /dev/dri/renderD128 = 0`。

### P1 — 核心性能与日常体验
- [x] **零拷贝扫描输出 + 内核去自旋 + `VkFence` 复用池（`v1.2.9-zerocopy-sensors-pass` 全线验通）**
  - **阶段 A（`527e42c`）**：`NVMTLDriver` 32 槽 `VkFence` 池 + 紧致行 `image_read` 整块复制，实测 `[WS-5]` `209.8 → 290.5 FPS (+38.5%)`。
  - **阶段 B（`6cf585b`）**：`LsDRM 1.2.9` 去自旋 + 片上 VRAM→BAR0 零拷贝直出（修复 `pfn<<2` + GL2 屏障），实测 **3,081+ 帧 0 花屏 0 错帧**，显示 PCIe 搬运清零（支持热开关 `debug.lsdrm_zerocopy=0/1`）。
- [x] **`LsDRM 1.3.7` + `LsAccel 1.1.5` 活动监视器 GPU 遥测全通（2026-12-04）**：
  - `LsDRM 1.3.7`（`6EA6A6B1`）提供 `LsDRMGetTelemetry`（Ring0 / VRAM / VPU + 2 秒节流 MCU 缓存）；`LsAccel 1.1.5`（`64AA4C25`）在独立 `IOWorkLoop` 25 Hz 采样并每 240 ms 合并发布 `IOAccelerator::PerformanceStatistics`；
  - 开启 `defaults write com.apple.ActivityMonitor ShowGPUTab -bool true` 后活动监视器顶部 `GPU` 标签页与 `⌘4` GPU 历史记录实机验通（`Device Utilization %` / `Temperature(C)` / `Fan Speed(RPM)` / `vramUsedBytes` 实时跳动）。
- [x] **`LsDRM 1.3.13/1.3.14` + `LsAccel 1.1.9` 活动监视器逐进程 GPU 统计全通 & `zerocopy=0` 默认化（2026-12-04）**：
  - 反汇编 `SafeEjectGPU`（`apps_under_service` `0x7ffa0a556859..0x7ffa0a556b2a`）、`Activity Monitor`（`-[SMGPUMonitor updateGPUStats]` `0x100042aed..0x100043a73`）与 KDK 15.7.9 `IOAcceleratorFamily2`（`0x18820`/`0x18924`/`0x1ef7c`），锁定逐进程统计契约为 `IOAccelSubmitter2` 子节点的 `IOUserClientCreator` + `accumulatedGPUTime` + `lastSubmittedTime`（`mach_absolute_time()` ticks）；
  - `LsDRM 1.3.13`（`F1206601`）实现每 `ls_vm` 归属、64 槽 Ring0 在途作业 FIFO 队列与单调时间游标（加权分摊、长任务实时入账、空闲轮询 500 µs 封顶、内核线程 blit 归属 `WindowServer`），离线 7/7 单测 PASS；`LsAccel 1.1.9`（`FD1FF2B7`）新增 `LsVkProcSubmitter : IOAccelSubmitter2` 独立 workloop 发布与自动清理；实机冷启验通活动监视器「GPU」页 10 进程实时 `% GPU` / `GPU 时间`（`WindowServer` `+445.5 ms/2s`、`Antigravity Helper` `+286.0 ms/2s`、空闲进程 `+0 ms`、0 复位）。
  - `LsDRM 1.3.14`（`50D267E8`）将开机默认 `debug.lsdrm_zerocopy` 设为 `0`（已冷启验通，消除窗口拖动原位置残影/错位碎片，保留 `sysctl debug.lsdrm_zerocopy=1` 热启）；安装脚本：[install-lsdrm-1.3.14-lsaccel-1.1.9.sh](ls-drm/install-lsdrm-1.3.14-lsaccel-1.1.9.sh)。
- [x] **4K@120Hz 混刷双屏 & 10-bit `X2R10G10B10` 硬件扫描全通（`LsGopFB 1.2.4 → 1.2.6` + `LsAccel 1.1.10`，2026-12-04）**：
  - `LsGopFB 1.2.4` 解锁 HBR3 + DSC + 2400 MHz 1C4P PLL（64 档模式）与 modeset 静音 Flip/VBL，实现 **4K@120Hz + 2K@60Hz** 混刷双屏；
  - `LsGopFB 1.2.6`（`369EA144`）+ `LsAccel 1.1.10`（`6059132B`）新增 10-bit `DISP_FB_FMT_X2R10G10B10` / `kIO30BitDirectPixels` + ABI v4 `scanout_30bit`（支持 `-lsno10bit`），并打通 `l10r` 零拷贝 DMA Blit 与 `BGRA`/`RGhA` 8↔10-bit 无色偏转换，已冷启验通（`15,209/15,209` 帧 HW-BLIT + Flip、`flip_wait_timeouts=0`）；安装脚本：[install-lsgopfb-1.2.6-lsaccel-1.1.10-10bit.sh](ls-gopfb/install-lsgopfb-1.2.6-lsaccel-1.1.10-10bit.sh)。
- [ ] **收口 `debug.lsdrm_zerocopy=1` 偶发轻微闪烁 & Safari 视频播放横线撕裂（原位置残影已于 `LsDRM 1.3.17/1.3.18` + `LsAccel 1.1.11` + `NVMTLDriver 13C1764F` 消除并默认开启！）**
  - **2026-12-04 残影根治与开机默认开启已验通（`1.3.18` + `1.1.11` + `13C1764F`）**：通过 `LS_ZC_SLOTS` 16 槽双缓冲乒乓 `buf[2]`、片上 GDDR6 恢复 `nvmtl_ls_scanout_try_restore()` + `_zcGen`、回退/淘汰 `UNPUBLISH`、`LS_BLIT_SLOTS=16` 与 `IOSurface::getLockSeed()` ABI v2 校验，冷启默认 `zerocopy=1` 一次进桌面（`6,935/6,954` 帧 99.7% 零拷贝、`unpublishes=11` 有效拦截切换期旧槽、`[WS-5]` `147.0 → 190.6 FPS (+29.7%)`、`reset_count=0`，窗口拖动原位置残影/错位碎片消除，保留 `-lszerocopyoff` 与 `sysctl` 急停）。安装脚本：[install-lsdrm-1.3.17-lsaccel-1.1.11-zerocopy.sh](ls-drm/install-lsdrm-1.3.17-lsaccel-1.1.11-zerocopy.sh)、[install-lsdrm-1.3.18-zerocopy-default-on.sh](ls-drm/install-lsdrm-1.3.18-zerocopy-default-on.sh)。
  - **剩余细项**：① `zerocopy=1` 下偶发轻微闪烁待后续排查（核查 `NVMTLDriver` 首帧发布时序与 `LsGopFB` VSync 翻页对齐）；② Safari 视频播放横线撕裂待与 Saltline 画面断裂一并定位。
- [x] **进一步压低 `WindowServer` 合成 CPU 与 4K@120Hz 桌面总体开销（P1-A `96DE9798` + P1-B 极低风险子集 `C3F0CB5F` + P3 `LsDRM 1.3.19` / `LsAccel 1.1.12` 全线冷启验通！）**
  - **有效优化 0A（2026-12-04，P1-A `96DE9798`，纯用户态免重启已验通）**：针对 4K@120Hz 下 `DisplaysExt`（`ImageIO`/`CMPhoto`）缩略图管线重复编译/销毁导致 483.6% CPU 的问题，在 `NVMTLDevice.m` 增加 SHA-256 内容寻址 Compute PSO 内存 LRU 缓存（复用 PSO 及 `p->var[]` 变体表）并将热路径 `fopen` 改为 `nvlog_every` 门控；7G100 实机 20 次循环 A/B 从 `155.77 ms` 降至 **`22.52 ms`（`6.9×`）**，`DisplaysExt` 高 CPU 与 `/private/tmp/nvmtl.log` 磁盘写彻底清零。
  - **有效优化 0B（2026-12-05，P1-B 极低风险子集 `C3F0CB5F`，纯用户态免重启已验通）**：① 为 `nvmtl_asyncup`（`nvmtl_vk.c`）新增 16 槽可复用 `HOST_CACHED` 上传缓冲池 `g_up_pool`（单槽 `64 MiB` / 总池 `192 MiB`，带 `NVMTL_NO_UP_POOL=1` 开关）并改用单遍 / SSE4.1 `nvmtl_copy_from_surface`，消除每帧重建 BO 与 3,600+ 页表映射开销；② `NVMTL_UPSTAGE_KEEP` 从 `32 MiB` 提至 `64 MiB`；③ 新增 32 槽 `200 ms` TTL `LS_ZC_OP_QUERY` 查询缓存（非 WindowServer 原子无锁跳过，`PUBLISH` 失败即时失效）；④ 在 `NVMTLTexture` 实现 `-didModifyData {}` 快路径；实机 A/B 20 帧 2K 异步上传 **`477.62 → 176.48 ms（23.88 → 8.82 ms/帧，2.71×）`**、`didModifyData` 2,000 次 **`6.441 → 0.007 ms（920×）`**、`--ws-preflight` `9/9 PASS`、`/private/tmp/nvmtl.log` 零生成。（注：WindowServer 异步 `surface-in` 因仍需独立 `vkQueueSubmit` 且与 `up_token` 零拷贝融合有耦合风险，已暂缓不合入。）
  - **负结果记录（2026-12-05，4K@120Hz 桌面在线热开 `debug.lsdrm_surfshare=1` A/B 实测）**：桌面态热开 `surfshare=1` 运行完全稳定（`shared_surfs=125`、`pins=2751/unpins=2662`、`pageoff_ok=315`、`pageoff_fail=0`、`reset_count=0`，无花屏无闪烁），但**实际体感反而变慢**——根因：① `nvmtl_vk.c:12127` 强制共享 `IOSurface` 退化为 `VK_IMAGE_TILING_LINEAR`，丢失 7G100 2D Tiling/压缩布局，4K 片元采样变慢（`WindowServer` GPU `297.9 → 316.2 ms/s`、`Antigravity` `100.1 → 201.2 ms/s`）；② 瞬态图层频繁触发 `+30.2 pins/s`、`+26.8 unpins/s`、`+6.4 pageoff/s`、`+115.6 BO/s` 与 `IOSurfaceCopyValue` IPC，反而使 Ring0 提交从 `+2,083/s` 升至 `+2,252/s`。**结论：保持 `debug.lsdrm_surfshare=0` 默认关闭，暂缓 P2**（除非后续 `libvulkan_gf` 支持跨进程 `OPTIMAL` / DRM modifier 共享）。
  - **有效优化 0C（2026-12-05，P3 `LsDRM 1.3.19` `DC6B565D` + `LsAccel 1.1.12` `FB2E2133`，已冷启验通！）**：
    1. 对照 Linux 官方源码（`gf_ringbuffer.c:86-166,249-261` / `lisuan_ring.c:113-116,259-262` / `gf_job.c:353-434` / `gf_trans.c:45-53,93-160` / `lisuan_ring.h:76-89`）与 `cmds.dis`（`0x06f0..0x07c8`、`0x1289..0x14da`、`0x09f9..0x0bf2`、`0x17c0..0x17da`），移植并逐字节验证 5 项 GCE Ring1 原语（`verify_hw_primitives` **`35 PASSED, 0 FAILED`**、`test_render_core_offline` **`CHECK A~M` 0 failures**）；
    2. 启用 7G100 独立硬件拷贝环 **Ring1（`RB_INDEX_GCE`, BAR2 `0x10010..0x1001c`）** 走 `procid=0` + 1:1 MMU Bypass 窗口承接 VRAM→BAR0 零拷贝扫描输出 Blit，与 3D/Compute Ring0（`RB_INDEX_GFX`）真正硬件并行，零页表修改、零 TLB 失效、零 `procid` 争用、零 `gHighPrioWaiters` 误让行；提供实时热开关 `debug.lsdrm_gce_blit=1/0`、启动急停 `-lsgceoff` 与计数器 `debug.lsdrm_gce_blits`；
    3. `SURF_PUBLISH` 新增双槽乒乓 `(gpuVa, bytes, pa0, va_unmap_gen)` 缓存（`debug.lsdrm_pub_cache_hits`），`LsAccel 1.1.12` 在 `start()` 预缓存 9 个高频平台函数 `const OSSymbol *`；
    4. **实机冷启验收**：`gce_blits/zc_blits = 13,073/13,073（100.0%）`、`pub_cache_hits = 10,359`、`WindowServer` Ring0 GPU 占用由 `297.9 ms/s` 降至 **`120.2 ms/s（-59.6%）`**、Ring0 `submits/s` 由 `2,083/s` 降至 **`1,482/s（-28.9%）`**、`reset_count = 0`、`zc_seed_drops = 0`、`ring/kcmd/procid_waits = 0`、`--ws-preflight` `9/9 PASS`，4K@120Hz + 2K@60Hz 双屏**无花屏、无撕裂、无闪烁**；安装脚本：[install-lsdrm-1.3.19-lsaccel-1.1.12-gce-ring1.sh](ls-drm/install-lsdrm-1.3.19-lsaccel-1.1.12-gce-ring1.sh)。（注：高 BO 抖动期 `WindowServer` 释放无关临时 BO 会触发 per-VM `va_unmap_gen` 保守重检，后续可按需细化为区间重叠失效。）
  - **有效优化 1（2026-12-02，`917285EE`）**：在 `nvmtl_keep_verdict` 保留 100% witness 机制的前提下，将 `sched_yield()` 忙等替换为 `usleep(50)`，冷启验通无卡死，`WindowServer` CPU 降至 `~66%`。
  - **有效优化 2（2026-12-04，`CDE2734C`，纯用户态免重启）**：
    1. 将 `SurfaceOut` 读回（App）与片上 VRAM 零拷贝 detile（WindowServer）直接融合至主 `CommandBuffer` 尾部（在单次 `nvmtl_wit_record` + `vkQueueSubmit` 内完成，Ring0 提交与 `nvmtl_keep_verdict` 精确减半 `126 → 63`，并消除持有 `@synchronized` 跨 GPU 等待的锁阻塞）；
    2. 读回 staging 改用 7G100 `HOST_CACHED`（`type[3]`，实测 `16.15 GB/s` vs `type[1]` `12.14 GB/s`，`+33%`）16 槽并发池；
    3. 非共享显存模式（`!nvmtl_vk_surface_share_on()`）直接跳过 `nvmtl_vram_gen()` 的 `IOSurfaceCopyValue()` 内核 IPC。
    4. 实机 A/B 实测：60 帧 2560×1440 IOSurface 渲染读回 `189.9 → 272.9 FPS (+43.7%)`，4 项布局/并发/CPU 写压测全 bit-exact PASS（支持 `NVMTL_NO_FUSE_SURFOUT=1` / `NVMTL_NO_CACHED_READ=1` 一键回退对比）。
  - **架构升级 3（2026-12-04，`LsDRM 1.3.9` + `LsAccel 1.1.7` + `NVMTLDriver 76B45CD4` 实机满贯验通！）**：
    - 全栈实现 **App → WindowServer 跨进程 IOSurface 高 VRAM 零拷贝 + 内核 `IOSurface` 生命周期钉住（`4096` 槽）+ 按需硬件 DMA `pageoff`**；
    - **`1.3.9 / 1.1.7` 实机满贯实测**（`debug.lsdrm_surfshare=1`）：`test_surfshare_2proc` 2560×1440 双进程 Producer→Consumer **`34.8 → 651.0 FPS (+1771% / 18.7×)`**（4096/4096 GPU 采样 & 3,686,400/3,686,400 CPU `pageoff` 0 误差）、**2560×38 菜单栏瞬态 `MTLTexture` 释放保活回归 PASS**（Producer 退出后双轮重开 8192/8192 + 零纹理期 `pageoff` 97,280/97,280 0 误差）、`stage2_metal_test --ws-preflight` 9/9 PASS 且 `[WS-5]` **`290.5 → 984.8 FPS (+239% / 3.4×)`**、`pins(545) - unpins(498) == shared_surfs(47)` 精确零泄漏、桌面顶部菜单栏彻底清晰。
  - **无撕裂显示同步（2026-12-04，`LsGopFB 1.2.3` + `LsAccel 1.1.8`，已冷启验通！）**：
    - 依据 Linux 驱动 `SR_register.h` / `disp_crtc.c` / `PLNS_register.h` / `gf_kms.c` 补齐 `Reg_Sr_2f.Epl0_Vsync_On_Flip=1`、`LsGopFBWaitFlip`（实机 `763` 次拦截 `0` 超时）与 `Rback_Vcounter` 锁相 VBL（双屏 `120.23 Hz`），快速拖动窗口锯齿彻底消除。安装脚本：[install-lsgopfb-1.2.3-vsync.sh](ls-gopfb/install-lsgopfb-1.2.3-vsync.sh)。
  - **60 FPS 帧率与低延迟冲刺（2026-12-04，`LsDRM 1.3.10` 负结果 + `LsDRM 1.3.11` 单变量二分）**：
    - **负结果记录（2026-12-04，`LsDRM 1.3.10` `82752FD0`）**：
      - 14:02 首测（`LsDRM 1.3.10` + `NVMTLDriver 6749EB7D`）与 15:42 隔离测试（仅回退 `NVMTLDriver` 至稳定版 `76B45CD4` / `IMPORT_CACHE=0`，保留 `LsDRM 1.3.10`）均在登录界面正常 20+ 秒（`WindowServer` 2,354 提交 + 8/8 `pageoff` ~1.6 ms/次），但输入密码回车后 ~1.5 s 必现卡死：`ControlCenter` 第 3 次打开 `IOAccelLsDRMClient` 后 0.60–0.61 s 时，其 submit #2 与 `WindowServer`（#993/#2355）在 2–9 ms 内同时发生“fence 落地但 `vkCmdFillBuffer(g_wit)` 为 0”（1000 ms 后 `nvmtl_keep_verdict` 报 witness missing），随后陷入 `11,390 wakes/s` 死等。
      - 反汇编 `libvulkan_gf.so` `os_wait_from_cpu`（`0x1796c0`）证实其仅用 `clock()`（CPU 时间）+ `usleep(2)` 轮询且从不调用 `LS_GF_SYNC_WAIT`，导致挂死后无法触发 `LsDRM` 的 `sync_wait_timeout` 自动软复位。
      - 15:42 对照实验 100% 排除 `NVMTLDriver` / `NVMTL_SURF_IMPORT_CACHE=1`，锁定根因在 `LsDRM 1.3.10`；头号嫌疑为 `gSurfShareEnabled=1` 开机默认开启（此前 `1.3.9` 从未在开机登录阶段启用 `surfshare=1`）。
    - **单变量二分验通（`LsDRM 1.3.11` `B7B5CF7E`，已冷启验通！）**：仅将 `lsdrm.cpp:220` `gSurfShareEnabled` 默认回调为 `0`，完整保留 `1.3.10` 的 `fastwait`（实测 `wait_us=6550` / `wait_ms=11`，99.83% 在 200 µs 亚毫秒段命中）、`umaps`/`syncs`/`shared_surfs` O(1) 哈希（实测 `umaps=34329`）与 Ring0 `stack_buf[1024]`；7G100 一次冷启正常登录进桌面（`zc_blits=6545`, `reset_count=0`），100% 实锤 `1.3.10` 登录卡死唯一触发因素为开机默认 `surfshare=1`（登录期 `ControlCenter` submit #2），同时证实其余 4 项性能优化全部健康。安装脚本：[install-lsdrm-1.3.11-surfshare-default-off.sh](ls-drm/install-lsdrm-1.3.11-surfshare-default-off.sh)。
    - **后续专项排查（不阻塞日常使用）**：① 查明为何 `ControlCenter` 在 `surfshare=1` 下第 2 次提交会触发 3D 管线挂死（先只读检查 `ControlCenter` IOSurface 格式/尺寸/对齐，再可控复现）；② ~~修复 `libvulkan_gf.so` `os_wait_from_cpu` (`0x1796c0`)~~ **已于 2026-12-07 在 `libvulkan_lisuan.dylib`（`4F6545BE`）通过虚表槽 17 hook 完成修补**（改用 `CLOCK_MONOTONIC` 墙钟并在 ≥ 5 s / `UINT64_MAX` 时升级调用内核 `LS_GF_SYNC_WAIT`，8/8 单测 + 实机 `--ws-preflight` 9/9 PASS）。
  - **负结果记录（2026-12-02）**：尝试跳过 `nvmtl_wit_record()` / `nvmtl_keep_verdict()` 虽通过 `--ws-preflight`，但导致 `WindowServer` 注销与重启登录卡死（已回滚）。证明 witness barrier 不可绕过。
- [ ] **整机 S3 睡眠 / 唤醒 + GPU Hang 软复位（`LsDRM 1.3.0` `0AE6F67A`：GPU 软复位已实机验通，S3 睡眠唤醒待测）**
  - 已移植并逐 MMIO 验证 `ls_gf_reset_hw`（`misc.dis:0x1240..0x15ab`，92 MMIO ops 一致）、修复 `ls_render_recover_gpu` 4 处 MMU bypass / MHB / Ring0 恢复参数（`da478fb`）、补齐 MCU 邮箱 `0x22e004==0` 防毛刺与缓存（`0e66d29`）。
  - **已实机验通**：`sudo sysctl -w debug.lsdrm_gpu_reset=1` 触发 `GPU soft-reset #1 complete (reason=sysctl)`，`debug.lsdrm_reset_count=1`，复位后桌面零卡死零花屏，`debug.lsdrm_zc_blits` 从 `7156` 平滑继续增至 `11097`。
  - **待测项**：整机 S3 睡眠 / 唤醒（`pmset sleepnow` 后核对 `debug.lsdrm_wake_count`）。
- [ ] **切换 Dell 显示器分辨率时出现闪烁（显示管线稳定性排查）**
  - 现象：在 Dell 显示器切换分辨率 / 缩放模式时画面闪烁（及偶发黑屏）。
  - 排查方向：检查 `LsGopFB` DDM 模式切换（`ddm_modeset` / `PLNS` / `Sw_Flip_En` / `DP` 链路重训练时序）与 `LsAccel` `displayModeWillChange` / `displayModeDidChange` / 双缓冲 Flip 偏移重置是否未先静音扫描或未等 vblank 对齐。
- [x] **WebGL 渲染异常：`https://realskyrin.github.io/fps3ademo-saltline/` 画面大面积呈白色（2026-12-04，`libnvmtl_translate FF0EEC74` 已实机验通！）**
  - **根因**：Three.js 单平行光阴影声明 `directionalShadowMap[1]`，ANGLE 生成 `array<sampler, 1>`，Metal 编译为 `ptr byval([1 x ptr addrspace(2)])` 但 `!air.location_index` count 为 `1`；`metal2vulkan` 的 `meta/mod.rs:1266` 与 `stage_input/mod.rs:950` 仅对 `count > 1` 启用 `ParamBinding::SamplerArray`，导致采样器 GEP+load 未降级，触发 `CreateMslShader:1620` 报错（`sampler operand is a pointer whose exact sampler state was not recovered`）→ Chrome GPU 进程崩溃（`exit_code=8704`）→ `CONTEXT_LOST_WEBGL` 画布呈白。
  - **修复**：修补 `stage_input/mod.rs` 对 `OpTypeArray` 点类型的单元素采样器数组启用 `ParamBinding::SamplerArray`，补 2 条回归单测并导出 [translator-single-element-sampler-array.patch](patches/translator-single-element-sampler-array.patch) 接入 `tools/ci-build-release.sh`；`64/64` 单测 + 实抓 Saltline `retry.ll` 端到端 `spirv-val --target-env vulkan1.2` PASS，替换 `libnvmtl_translate.dylib`（`FF0EEC74`）后 Chrome 实机正常显示 3D 画面。
- [x] **重负载 3D 稳定性与同步根治 + WindowServer 高优调度与 40s Watchdog 根治（`LsDRM 1.3.15 → 1.3.21` + `libvulkan_lisuan 6ED78880`，2026-12-04/05 已冷启验通！）**
  - **`LsDRM 1.3.15` (`5E00B4AC`) + `libvulkan_lisuan` (`434F9B1A`)**：根治 4 处源码缺陷（Ring0 `mmio_head` 防套圈、64 KiB `kcmd` 2048 槽回收、非强抢无锁 `procid` 驱逐、真实 DRM `syncobj` 表与 `LS_GF_CS signal_objects`），`stage2_metal_test --ws-preflight` 从 `wit 1:41:0:0` 改善为 **`wit 71:0:0:0`**（彻底消除 `usleep(50)` 兜底），100% GPU Saltline 压测下 `761,725+` 提交 / `370,765+` syncobj waits 全程 **0 超时、0 复位、0 死机重启**，CPU 空闲 `92.5%`。安装脚本：[install-lsdrm-1.3.15-syncobj-ringguard.sh](ls-drm/install-lsdrm-1.3.15-syncobj-ringguard.sh)。
  - **`LsDRM 1.3.16` (`74A3BD6A`)**：对照 Linux `lisuan_ring.c:110` / `lisuan_sched_main.c:84-118,608-648` 实现 WindowServer/Blit/Pageoff 高优直通、`HighPrioGuard` 让路门禁与 Ring0 `hw_limit=2` 防独占（离线 `verify_hw_primitives` 30/30 + `CHECK A–K` 全通）；实机冷启验通 `[WS-5]` **`174.0 FPS`**，跑 Saltline 时 `WindowServer` GPU 配额从 `104.9` 提升至 **`223.4 ms/s`**（`sched_throttles` / `sched_ws_yields` 生效，桌面不再卡死）。安装脚本：[install-lsdrm-1.3.16-ws-prio.sh](ls-drm/install-lsdrm-1.3.16-ws-prio.sh)。
  - **`LsDRM 1.3.21` (`A8181AEB`) WindowServer 40s Watchdog 根治（2026-12-05 已冷启验通）**：将 `LS_MAX_DMA_PER_CS` 由 `64` 提至 `1000`（单包 `<= 32,320 B < LS_RING_SIZE/2` 数学防回绕死锁）、`LS_MAX_CS_SYNCOBJS` 由 `64` 提至 `256`、`>16` 改堆分配使内核栈降至 `< 2 KiB`；`LS_GF_CS`（`dma_count==0`）仅在 `sig_cnt==0 && rb_index ∈ {3..6}` 时派发 VPU 杜绝误劫持 GFX 空 DMA 围栏；新增 `LS_GF_CS` 限频错误日志与 `WAIT_SUBMIT >5s` 二进制 syncobj 排空兜底；离线 `verify_hw_primitives` `40/40 PASS`、`test_render_core_offline` `CHECK A~O` 0 failures，实机 `reset_count=0`、`syncobj_timeouts=0`、`--ws-preflight 9/9 PASS`。安装脚本：[install-lsdrm-1.3.21-cf-gap-fix.sh](ls-drm/install-lsdrm-1.3.21-cf-gap-fix.sh)。
- [ ] **Saltline / 重度 WebGL 画面水平断裂（屏幕上下不一致 / Tearing 排查与修复，2026-12-04 新增）**
  - **现象**：`LsDRM 1.3.16` + `LsGopFB 1.2.6` + `LsAccel 1.1.10` 下 Saltline 正常出画，但画面经常出现水平断裂，上半屏与下半屏内容不一致。
  - **同期实机状态**：底层扫描输出处于 `debug.lsgopfb_vsync_flip=1`、`debug.lsaccel_flips=24849`、`debug.lsaccel_hwblits=24849`、`debug.lsgopfb_flip_waits=181`（`timeouts=0`），跨进程共享关闭（`debug.lsdrm_surfshare=0`、`debug.lsdrm_zerocopy=0`）。
  - **排查方向**：
    1. **Chrome → WindowServer `IOSurface` 读写竞争（头号嫌疑）**：`surfshare=0` 下 Chrome 每帧经 `nvmtlSurfaceOutFusedReadback -> _platform_memmove`（~3–5 ms 逐行 CPU 写回）更新 `IOSurface`，若 WindowServer 正在合成读取同一 `IOSurface` 时被 Chrome 并发覆写（或 `MTLSharedEvent` / `IOSurface` 同步释放偏早），即使 `LsGopFB` 启用双缓冲 VSync 翻页也会导致画布自身上半新帧/下半旧帧断裂；优先实测热开 `debug.lsdrm_surfshare=1` 是否消除断裂，并审计 `NVMTLDriver` 的 `surface_out` 与 `MTLSharedEvent` 信号时序；
    2. **`LsGopFB 1.2.6` / `LsAccel 1.1.10` VSync 翻页同步边界**：核查 4K@120Hz + 2K@60Hz 混刷双屏下 `LsGopFBWaitFlip`（`181` 次拦截 vs `24,849` 次翻转）是否存在未等到硬件完成切页即向同一缓冲发起下一帧 `LsDRMBlitSurface` 覆写的情况（与上文「Safari 视频播放横线撕裂」合并排查）。
- [x] **Saltline / 重度 3D 游戏卡顿与整体 GPU 性能提升（纯用户态阶段 1 + 硬件 DCC/CF 压缩池 + 64 KiB 大页 + `hw_limit=4` + MCU Boost Lock 已于 `LsDRM 1.3.26–1.3.28` 全部验通！）**
  - **阶段 1（2026-12-05，`NVMTLDriver F6EBF9E8` + `libvulkan_lisuan 6ED78880`，纯用户态免重启已验通！）**：
    1. **解锁 `ahead` 异步提交（`NVMTLEventSync.m`）**：新增 `nvmtlSubmitAheadUnlocked` 与 `nvmtl_gsub_ahead_pass_unlocked()`（`nvmtl_ahead_pass_lock` 串行化、`aheadSubmitting` 排空保护，`NVMTL_AHEAD_LOCKED=1` 回退），在 `nvmtl_prepare_submission_copies` / `sync_in` / `fuse_surface_outs` / `vkQueueSubmit` 期间释放 `@synchronized([NVMTLCommandBuffer class])`，彻底消除内核反压时的类锁阻塞：`CrGpuMain` `__ulock_wait2` 由 `69.3%` 降至 **`0.0%`**、`sched_throttles -61.3%`、GPU 利用率 `70.8% → 92%`；
    2. **7G100 `<= 256 KiB` / `48 MiB` BAR0 硬件一致直通 GDDR6 VRAM 默认开启（`nvmtl_vk.c`）**：修复原版 `heap > 256 MiB ? heap - 256 MiB : 0` 在 7G100 `128 MiB` BAR0 上算成 `0 MiB` 导致 `98.5%` Shared 缓冲 / `91.9%` 索引绘制全走 PCIe 系统内存的问题；对 `0x4c54` 开箱启用 `Type 2` BAR0（`DEVICE_LOCAL|HOST_VISIBLE|HOST_COHERENT`，每进程 `48 MiB` 上限、`2 MiB` pool block、`<= 256 KiB` 缓冲，100% 符合 Metal 一致性语义，`NVMTL_BAR1_BUDGET_MB=0` 可关闭），并修复池化 BAR1 释放时 `g_bar1_bytes` 扣减下溢；实测 Saltline 索引绘制 GDDR6 VRAM 命中率由 `8.1%` 升至 **`99.7%`（`4,546/4,559`）**、主 Pass 硬件耗时下降 `-8.4%`、4 轮压测后 `debug.lsdrm_vram_mb` 精确归位（`87 → 87 MiB`，零泄漏）；
    3. **可选 `NVMTL_SHARED_VRAM_RO=1/2` 12 GiB VRAM 加速（`NVMTLObjects.{h,m}`）**：跟踪 Compute `setBuffer:` 与 Blit 目标写脏（`_swcGpuWritten`）及 `contents` 写代次（`_swcCpuGen`/`_swcSyncedGen`，加 `gSwcLock` 保护），将 `>= 256 KiB` 只读大缓冲放入 12 GiB `Type 0` GDDR6 VRAM 且零无效回拷/零重复哈希（因 Metal 允许跨帧缓存 `contents` 指针，保持 opt-in）；
    4. **同口稳态 A/B 验收（Saltline `1600×813 quality=low dpr=1`，10 秒稳态，后台同时运行 Antigravity）**：
       - 优化前基线（锁态 `ahead` + 无 BAR0）：`31.40 ms avg / 32.50 ms med => 32.0 fps`
       - `FINAL_OFF`（仅解锁 `ahead`，`NVMTL_BAR1_BUDGET_MB=0`）：`26.25 ms avg / 17.95 ms med => 38.1 fps`（中位 `55.7 fps`）
       - `FINAL_DEFAULT`（**零环境变量开箱默认**：解锁 `ahead` + `<=256 KiB` BAR0）：`25.32 ms avg / 17.40 ms med => 39.5 fps`（中位 `57.5 fps`，**`+23.4%`** vs 基线，零 stderr 噪音）
       - `FINAL_RO2`（可选 `NVMTL_SHARED_VRAM=1 NVMTL_SHARED_VRAM_RO=2 NVMTL_SHARED_VRAM_MIN=262144`）：**`22.35 ms avg / 16.90 ms med => 44.7 fps`**（中位 **`59.2 fps`** 贴满 60 Hz，**`+39.7%`** vs 基线，画面经截图逐像素验真零瑕疵）
    5. **已验证负结果（避免重复尝试）**：`NVMTL_NO_CB_TIMING=1`、`NVMTL_HAZARD=1`、`NVMTL_IMAGE_LAYOUT_GENERAL=1`、`NVMTL_NO_ORDER_BARRIER=1`、`NVMTL_NO_FBFETCH=1`、`NVMTL_NO_ROBUST=1`、`NVMTL_TABLE_SSBO=1`、`NVMTL_UNIFORM_CBUF=0`、`NVMTL_GSUB_HOSTPTR_LIFT=1` 均在 `±1–3%` 误差内；`libvulkan_gf.so` `LS_VK_INI_STR` 全开反而变慢（`flush_inv_gl2_in_end_idb=0` 严重退化 `28.7 → 46.3 ms`）；`NVMTL_SHARED_VRAM=1` 默认无条件回拷降至 `2.9 fps`、`RO=1` 全量哈希因每帧扫 135 MB 降至 `27.0 fps`；`ANGLE` 多成员 UBO 结构体不被 `libnvmtl_translate` `_nvmtl_promote_gl_uniform` 接受。
  - **阶段 2（内核与硬件级整体提速，惠及所有 3D / Metal / Vulkan / 计算负载）**：
    1. **7G100 固件 1-bit Boost 超频开关（`LsDRM` + `LisuanMonitor`）**：Engine `1836 → 1998 MHz (+8.8%)`、GL2 `738 → 864 MHz (+17.1%)`，算力 `+10.8%` 且温升仅 `+1.1–1.5 °C`（`umd_kmd_share.h:514-516` `util_set_boost_status`）；
    2. **7G100 硬件 DCC/CF 显存压缩池（已于 `LsDRM 1.3.24 → 1.3.25` `B6278F32` 彻底修通并开机默认启用，2026-12-06 冷启验通！）**：
       - **根因定位与物理映射公式破译（`LsDRM 1.3.22/1.3.23` 只读探针 + 全 12 GiB 三态扫描）**：① 证伪 4 个错误假说（`MHB[1..5]` 未广播、`Cl_illegal`/PF 陷阱、`GOP_0x0` 回退、`0x2E4800000` 物理存放）；② 通过三态翻转（Ring1 `auto_clear` `0xBB` → 3D `GRAD1` `0x22` → 3D `HASH` `0xFF`）在全 12 GiB 中唯一锁定 `1.3.23`（`cl_base=0x17240`）的真实 CL 落点位于 `0x01f08d5b6`（`496.55 MiB`，步长 `268.15 B/cell`），正与 `invis_vram`（`[256..11,848 MiB)`）业务纹理双向踩踏；③ 核查 Linux 源码发现 `lisuan_gem.c:1710` 的 `lisuan_gem_alloc_oneshot` 硬编码 `direction=0`（`DRM_MM_INSERT_LOW`），覆盖了 `lisuan_vm.c:713` 未读的 `flag.direction=1`，故官方 Linux `gf.ko` 永远将 CF 表置于 `dom_invisual_vram` 底部 `0x10000000`（`cl_base=0x00800`、`MMIO 0x18034=0x04000800`）；④ 在 `1.3.24` 实测精确定标出 6-MHB 线性映射律 $\text{PA}_{\text{linear}}(\text{cf\_off},\text{cell}) = (\text{cf\_off}+\text{cell}\times 256)\times\frac{22}{21}$（`cell=0` 理论 `0x010c30c30` vs 实测 `0x010c30940`，误差 `-752 B / 0.00026%`；262,144 cells 全表占 `[268.19..335.24 MiB)`）。
       - **历史负结果归档**：`1.3.20`（`0x2FB800000` 落入顶部 373 MiB 死区）；`1.3.21/1.3.23`（`0x2E4800000`, `11,848 MiB × 22/21 = 12,412 MiB > 12 GiB` 越界回绕落入 `496.55 MiB` 与活 BO 互相踩踏）。
       - **`LsDRM 1.3.25` (`B6278F32`) 收官验收**：底部基址 `cf_off=0x10000000`（`0x18034=0x04000800`），按 `22/21` 上界 8 MiB 对齐预留完整 `80 MiB`（`[0x10000000..0x15000000)`，`invis_vram` 起点 `0x15000000`），**开机默认 `debug.lsdrm_cf_enable=1`**（保留 `-lscfoff` 启动锁关与实时 `sysctl` 开关）；冷启首帧即启用，实机 `test_cf_profile`（`TINY/C0/C1G/C3G/C6G`）20/20 + `test_cf_decode3` 7/7 + `stage2_metal_test --ws-preflight` 9/9 全 `0/0` 零错像素，实时 4K 桌面累计 `27,291` 次分配 `fails=0`、`reset_count=0`、6 路 MHB `cl_ill=0`。安装脚本：[install-lsdrm-1.3.25-cf-default-on.sh](ls-drm/install-lsdrm-1.3.25-cf-default-on.sh)。
    3. **独立硬件拷贝环 Ring1（已于 `LsDRM 1.3.19` 解决！）**：扫描输出零拷贝 Blit 已迁至独立硬件拷贝环 Ring1（`RB_INDEX_GCE`）与 3D `RB_INDEX_GFX` 并行执行（`WindowServer` Ring0 GPU 占用 `-59.6%`）。
    4. **64 KiB GPU 显存大页（`MEM_TYPE_64KB`）+ 默认 `hw_limit = 4`（已于 `LsDRM 1.3.26` `CC78F9B7` 冷启验通，2026-12-06！）**：对齐 Linux `lisuan_drv.c:310` / `lisuan_vm_cpu.c:61,195-219`，4K/64K 虚拟地址池硬隔离（零 L1 PDE 冲突）、仅 `>= 64 KiB` VRAM BO 启用大页（`< 64 KiB` 保持 4 KiB 保护 256 MiB BAR0，`vram_mb = 87 MiB` 零膨胀）、`ls_render_walk_pt_owner()` 与 `CF_TRACE` 同步适配 L1 bit 5 64K 物理地址还原，并默认 `debug.lsdrm_hw_limit = 4`（普通应用双在途）。实机冷启 `pt_l2_64k = 696`、`huge_bos = 34,359`、4K 64 MiB RT 写带宽在 DCC 之上再提 **`+9.8% ~ +15.6%`**（未压缩 `197 → 220.9–227.8 GB/s`、DCC `376.6 → 413.6–418.9 GB/s`），`test_cf_profile` 20/20 + `test_cf_decode3` 7/7 + `--ws-preflight` 9/9 + VC9000E/D 4/4 全 PASS、`reset_count = 0`。安装脚本：[install-lsdrm-1.3.26-hugepage-hwlimit4.sh](ls-drm/install-lsdrm-1.3.26-hugepage-hwlimit4.sh)。
- [x] **为 `https://github.com/vfishv/LisuanMacOSx86Driver` 接入 GitHub Actions 自动编译产物（已完成）**
  - 已在 GitHub 仓库部署 `.github/workflows/release.yml` + `tools/ci-build-release.sh`（支持 `v*` tag 自动发布与 `workflow_dispatch` 手动触发），在 `macos-15` runner 上全栈交叉编译 9 个 `x86_64` Mach-O 产物并校验零 Homebrew 链接 / 零闭源 `.so` 泄漏（已首通 `v1.3.6`，同步升级至 `v1.3.14`）。
- [x] **DP / HDMI 原生硬件音频输出与按需热插拔发布（PCI `4c54:5010`，`LsAudio 1.0.0 → 1.0.1` `2C304118` + `LsGopFB 1.2.15 → 1.2.16` `5E0E8225`，2026-12-07 实机验通！）**
  - 新增独立原生 `IOAudioDevice` + `IOAudioEngine` 驱动 `ls-audio/`（仅链接 Apple 公开 `IOAudioFamily` / `IOPCIFamily`，零 Lilu、零 `AppleALC`、零 `AppleHDA` 补丁，与板载 Realtek `AppleHDAController` 完全共存）；
  - `LsGopFB 1.2.15` 接入官方 DDM `disp_codec_hw_init()` + `display_codec_dpms()`（写 ELD FIFO `7+port`、PinSense、DIP/HAU 使能、`HAU_REG65+port*10 = 0x01010101`）与 DP 编码器音频寄存器（`Reg_Dpt_Reg0/0b/0c/0d`）；
  - `LsAudio 1.0.0` 首启即一次出声；**`LsAudio 1.0.1` (`2C304118`)** 进一步对齐 `AppleGFXHDAEngineOutputDP` 与 `IOAudioFamily`（反汇编核对 `0x148cbca8` / `0x148cd0ca` / `0x148cd1ec` / `0x148cf0f4`），改为按 `GET_PIN_SENSE (PD && ELDV)` **动态热插拔按需发布/撤销引擎**（先 `stopAudioEngine()` 再异步 `terminate(0)` 杜绝 `IOWorkLoop` 死锁），覆写 `getGlobalUniqueID()` 为稳定端口 ID（`LsAudio:4c54:5010:DP_A..D`），直接使用 ELD 显示器型号命名（仅同名双屏时追加 `(DP X)`），支持 `-lsaudioallpins` 强开全 4 口与 `-lsaudiooff` 急停；
  - 实机冷启验收：`debug.lsaudio_pins=4`、`debug.lsaudio_eld_mask=9 == debug.lsaudio_published=9 == debug.lsgopfb_audio_mask=9`、`debug.lsaudio_msi=1`、`debug.lsaudio_irq_cnt=575`、`debug.lsaudio_timer_cnt=0`，`system_profiler SPAudioDataType` 与 `ioreg` 仅呈现已接显示器 **`HD270 DP`** 与 **`DELL U2725QE`**（默认系统输出，空 DP 口彻底隐藏）；联合安装脚本：[install-lsaudio-1.0.1-lsgopfb-1.2.16.sh](ls-audio/install-lsaudio-1.0.1-lsgopfb-1.2.16.sh)。
- [x] **DELL U2725QE 画面发白 / 黑位偏灰根治（DP VESA Full Range + 恒等 Gamma 10-bit 旁路，`LsGopFB 1.2.16` `5E0E8225`，2026-12-07 实机验通！）**
  - **根因（源码 + AMD RX 6600 同屏 A/B 实锤）**：`disp_pipe.c:751-795` 像素管线始终输出 `RGB_FULL`（0–255 / 0–1023，`pcsc->range=0`），但 `disp_dp_encoder.c:2090,95` 默认将 `dp_policy->range_type` 设为 `DISP_RANGE_TYPE_CEA`，把 `Reg_Dpt_Reg21.Misc0[3]` 写成 `1`（CEA Limited 16–235），导致严格遵循 DP MSA MISC0 的 DELL U2725QE 黑位被抬高发灰；同时 `disp_pipe.c:732-735` 启用 `Gam_En=1` 时采用 256 项 8-bit 索引（`Gam_Interp=DISABLE`），会截断 10-bit 渐变；
  - **修复与实机验收**：`ls_ddm_create()` 将全部 4 路 DP 编码器默认 `range_type` 覆写为 `DISP_RANGE_TYPE_VESA`（`MSA MISC0[3]=0`），SDR/HDR 态均保持 Full Range，并新增零灭屏热切换 `debug.lsgopfb_dp_range`（`0=VESA` / `1=CEA`）及纯线性恒等 LUT 自动旁路 `Gam_En=0`；冷启实机 `debug.lsgopfb_dp_range=0`，DELL U2725QE 发白问题彻底消除。

### P2 — 完备性与进阶打磨
- [x] **白名单零排除（`/Library/GPUBundles/nvmtl-allow.txt` 全部 3 个排除项已清零，`NVMTLDriver 77C6A8A1`，2026-12-07 冷启验通！）**
  - `-SecurityAgent`（`08c8979` + `8c57d35`）：不支持 stage-in 布局返回安全空 compute pipeline，根治 `loginwindow` `SIGFPE` 注销并恢复启用；
  - `-VTDecoderXPCService` / `-WallpaperVideoExtension`（`77C6A8A1`）：新增只读共享系统着色器缓存回退（`nvmtl_cf_read_ro` → `/Library/GPUBundles/nvmtl/{aircache,spvcache}`，支持 `NVMTL_NO_RO_CACHE=1` 开关）与 `prewarm_vt_cache` 预热工具，实机冷启 `VTDecoderXPCService` 与 `WallpaperVideoExtension` 正常加载 `NVMTLDriver` 运行 0 崩溃。
- [x] **DP VRR（48–120 Hz 孪生模式）+ 原生硬件光标 + 单屏冷启热插副屏 + 副屏黑屏根治（`LsGopFB 1.2.8 → 1.2.13`，2026-12-06/07 冷启验通！）**
  - `1.2.8`（`fa6ddd4`）：7G100 原生硬件光标平面（`DISP_CURSOR_PLANE`，`debug.lsgopfb_hwcursor=1`）；
  - `1.2.9–1.2.12`（`d5cb043`）：息屏 HPD 唤醒、单屏预留空闲 Head 1 随时热插第二屏、DP Adaptive-Sync / FreeSync VRR 孪生模式（系统设置同时呈现「可变 48–120 赫兹」与固定 120/60/50 Hz 且零闪烁快切）；
  - `1.2.13`（`764f566`）：修复单屏冷启热插副屏有信号全黑（预留 Head 1 几何同步 + 15s 全黑重连 Gamma LUT 拦截 + `Gam_Sw_Flip_Trig` 锁存 + `debug.lsgopfb_gamma` 实时开关）。
- [x] **PCIe MSI Phb 围栏中断唤醒 + A1 硬件时钟门控默认启用（`LsDRM 1.3.29 → 1.3.31`，2026-12-07 冷启验通！）**
  - `1.3.29–1.3.30`（`8c57d35` / `abac798`）：接入 PCIe MSI 围栏硬件中断默认开启（`debug.lsdrm_irq_wait=1`，10 ms 兜底，145 万+ 次实机中断 0 误触发/0 风暴/0 复位）；
  - `1.3.31`（`17dce9c`）：默认开启 A1 硬件时钟门控（`debug.lsdrm_cg=1`，`-lscgoff` 急停）。
- [x] **DP HDR10 静态元数据输出与系统设置 HDR 开关（`LsGopFB 1.2.14` → `1.2.15`，2026-12-07 实机验通！）**
  - 已实现 EDID CTA-861 Ext `0x06`（ST 2084 + 亮度码）解析、BT.2020/BT.2100 10 bpc VSC SDP + VESA Full Range + DRM InfoFrame SDP（`0x87` v1.3）、双缓冲 SDP FIFO 零闪烁热更新、`kIOFBHDRMetaDataAttribute`、HDR 态自动旁路 Gamma LUT 与 `debug.lsgopfb_hdr*` sysctl（`-lshdroff` 开关）；
  - 实机在 DELL U2725QE OSD 开启 Smart HDR 后，显示器 EDID 动态切换为 `0x4363`（含 CTA Ext `0x05` BT.2020 + Ext `0x06` ST 2084 ~630 nits），`LsGopFB` 免重启热更新 `IOFBTimingRange` 与 53 档 HDR10 孪生模式，macOS 系统设置原生出现 **「高动态范围（HDR）」** 开关；`1.2.15` 进一步升级 `debug.lsgopfb_hdr*` 支持多屏聚合观测与目标头切换。
- [x] **MSI 杂项向量（Vector 1：MHB 故障 / 热告警 / 可选显示 IRQ，`LsDRM 1.3.32` `5E721F97`）+ `libvulkan_gf.so` `os_wait_from_cpu` 挂死盲区修补（`libvulkan_lisuan.dylib` `4F6545BE`，2026-12-07 冷启验通！）**
  - **`LsDRM 1.3.32` (`5E721F97`)**：调用 `IOPCIDevice::configureInterrupts(kIOInterruptTypePCIMessaged, 2, 2)` 取 `IOInterruptSpecifiers` 末尾 2 槽（实机 `ioreg` 确认连续双向量 `0x0a/0x0b`，`debug.lsdrm_msi_vecs=2`）；Vector 0 走 `ls_gf_clear_fence_irq()` 围栏快路径（实机 `165,556+` 次 0 伪中断/0 风暴）；Vector 1 移植并对照 `gf_hw_misc.o` 逐 MMIO 验通 `ls_gf_handle_mhb_irq()`（全故障路径 34 MMIO ops 0 差异）与 `ls_gf_clear_mail_box_irq_flag()`，默认启用 `Mhu_PageError | MailBox`、强制屏蔽 VPU VCMD `0x3c000000`、DPE `0x40` 支持 `debug.lsdrm_irq_dpe_en=0/1` 热切（W1C 清 `0xad2c`），配独立风暴熔断与 `-lsnomiscirq` 急停；`verify_hw_primitives` 55/55 PASS、`test_render_core_offline` CHECK A~T 0 failures、KPI `393/393 (MISSING=0)`、sysctl `90/90` 对称。
  - **`libvulkan_lisuan.dylib` (`4F6545BE`)**：加载 `libvulkan_gf.so` 后自动替换 `_ZTVN3pil17device_icdlinux_cE` 槽 17（`os_wait_from_cpu` @ `0x1796c0`），采用三阶段策略（0 阶段无锁瞬时检查 → 1 阶段 ≤ 200 µs `CLOCK_MONOTONIC` 墙钟让出 → 2 阶段 ≥ 5 s / `UINT64_MAX` 升级内核 `LS_GF_SYNC_WAIT`，触发 MSI 硬件中断等待与 5 s 自动软复位/Guilty VM 隔离，`EIO`/`ETIMEDOUT` 立即返回 `4`，支持 `LS_NO_SYNC_WAIT_HOOK=1` 回退）；离线单测 `test_os_wait_hook` 8/8 PASS，实机 `LS_VK_TRACE=1 stage2_metal_test --ws-preflight` 命中 `vtable slot 17` 且 9/9 PASS（`[WS-5] 211.3 FPS`）。联合安装脚本：[install-lsdrm-1.3.32-msi-vec1-vkwait.sh](ls-drm/install-lsdrm-1.3.32-msi-vec1-vkwait.sh)。
- [x] **硬件视频解码（VideoToolbox / 7G100 VC9000D — H.264 + HEVC 8/10-bit + AV1 8/10-bit 全线真卡 bit-exact 验通！）**：
  - `LsDRM 1.3.6` VCMD 引擎 + `ls-vpu` 统一 `liblsvt_h264.dylib`（共享 `gf_drv_video.so` + `IOAccelLsDRMClient` 单例）+ `NVMTLDriver.bundle` 自动注册；
  - 实测 H.264 1080p `149.3 FPS`、HEVC 8/10-bit `228.9/176.9 FPS`（4K Main10 `40.5 FPS`）、AV1 8/10-bit `290.7/185.9 FPS`（4K 10-bit `48.7 FPS`），全线 `max_diff=0`；
  - **Chrome 多标签页 AV1 死锁根治（2026-12-04，`A6000B43`，已实机验通）**：反汇编 `gf_drv_video.so` 证实首帧 AV1 解码（`0x60583..0x605c1`）会将全局 `hw_codec_info->w_align` 从 `256`（`0x2871c`）覆写为 `16`，导致后续新建会话（如 YouTube 暂停后在其它标签页打开 `640×360`/`854×480`）分配的 BO 小于 256B shaper PP 需求（`0x4b1d6`），在 `hantro_decoder_ensure_pp_data`（`0x4a5ce -> 0x4a6b7`）对已持有的 `surface->lock` 重复加锁造成永久自死锁，阻塞 Chrome 共享解码线程（`hantro_SyncSurface 0x1f68d`）。将 AV1/H.264/HEVC 的 `coded_w` 统一按 256 像素对齐（`ls_va_av1.c` / `ls_va_h264.c` / `ls_va_hevc.c`），补齐 AV1 superres `upscaled_width` 与动态分辨率 `CVPixelBuffer` 创建（`ls_vt_av1.c`），并将 `ls_drm_hash` 升级为带互斥锁的无限容量链式哈希；离线 10/10 多分辨率双会话矩阵与 Chrome YouTube（`kHf74treCBk` `av01 opus`）实机验通（`debug.lsdrm_vpu_dec_jobs` 顺滑增至 `1845`）。
- [x] **硬件视频编码（VideoToolbox / 7G100 VC9000E — H.264 & HEVC 全线验通并打包进 `liblsvt_h264.dylib`！）**：
  - **Phase 1–3**：纯用户态镜像 `reg_virt_addr + 0x800` + 拦截 `open("/dev/dri/*")` 解锁 VC9000E VA-API；实现 `ls-vpu/ls_va_enc.{h,c}` + `ls_vt_enc.{h,c}` + `cm_spi.h` `VTVideoEncoder` SPI，支持 H.264 (`avc1`) 与 HEVC (`hvc1`) 硬件编码（NV12 & BGRA 录屏输入）；实测 `UsingHardwareAcceleratedVideoEncoder=TRUE`，H.264 720p BGRA `135.0 FPS`、HEVC 1080p NV12 `92.9 FPS`、HEVC 720p BGRA `146.9 FPS` 全链路编解码闭环零错误（官方 `gf_drv_video.so` AV1 编码为 5–7B 空 stub）。
  - **Phase 4**：已打包进 `ls-vpu/liblsvt_h264.dylib`（UUID `D86FB498`），`LsVTH264_Register()` 自动经 `dlsym(RTLD_SELF)` 注册 H.264 + HEVC 编码器（带 `LS_NO_VPU_ENC=1` 一键回退开关，不改 `NVMTLDriver.bundle`、不碰 `WindowServer`）。
- [x] **跨进程 `IOSurface` 共享显存阶段 1（智能门控 + 弱缓存）+ 阶段 2A（2D Tiled 共享 + Ring1 GCE 硬件 2D 宏块/子块解块 `pageoff`，`LsDRM 1.3.34` `7D9B81EC` + `libvulkan_lisuan 87906735` + `NVMTLDriver 44255B11`，2026-12-07 冷启验通！）**
  - **架构突破（消除旧版 4K 强制 `LINEAR` 退化与 WindowServer 污染）**：
    1. **阶段 1 智能门控（`NVMTLDriver`）**：`WindowServer` 扫描输出槽（`nvmtl_ls_scanout_has_slot`）直接跳过 surfshare，继续独享 `OPTIMAL+DCC + zerocopy + Ring1 GCE`；`WindowServer` 其余面仅发 `LS_SURF_OPEN_IN_EXISTING_ONLY`（内核零 pin ~1 µs 判空）；默认 `<256 KiB` 小尺寸门控（`NVMTL_SURF_SHARE_MIN_KB`）；启用 `_vramOn` 弱 `NSMapTable` 复用并优化冷表面免 `IOSurfaceCopyValue` IPC；
    2. **阶段 2A 2D Tiled + Ring1 GCE 2D 解块（`LsDRM 1.3.33 → 1.3.34` + `ls-vk-bridge` + `NVMTLDriver`）**：新增 `LS_DRM_IOCTL_SURF_OPEN_V2`（`0x3a`），Producer/Consumer 统一创建 `VK_IMAGE_TILING_OPTIMAL`（双端强制 `COLOR_ATTACHMENT`/`STORAGE` 防止 `is_2d_texture_linear_opt` `0x1928a0` 降级线性；先查 `mr.size` 再按 64 KiB 开 BO；命中 `NVMTLVramAt` 置 `VK_IMAGE_LAYOUT_GENERAL`）；内核移植 `init_layout_tiled_planes`（`0x191ac0..0x191fe0`）宏块 + 小尺寸方形子块对齐（`1.3.34` 修复 `2560×38` 菜单栏 `64×64` 子块解块），通过 Ring1 GCE 发射 112 B 硬件 2D 解块 + 188 B GL2 flush/drain，离线对照 `libvulkan_gf.so` **170/170 组 112 B 0 字节差异**、`verify_hw_primitives` **64/64 PASS**、`test_render_core_offline` **CHECK A~U 0 failures**；
  - **实机冷启 A/B 验收（`debug.lsdrm_surfshare=1`, `debug.lsdrm_surfshare_tiled=1`）**：
    - `test_surfshare_2proc` **6/6 ALL PASS**：`2560×1440` BGRA8 双进程 60 帧 **`75.2 → 487.8 FPS (2.05 ms/frame，6.49×)`**；`2560×1440`（3,686,400 px）、`777×555`（431,235 px）、`512×256 RGBA16F`（131,072 px）、`2560×38` 菜单栏方形子块（97,280 px）CPU `IOSurfaceLock` Ring1 GCE 2D 解块全像素 0 误差；`1008×512` 与 `128×128` 干净回退；
    - `stage2_metal_test --ws-preflight` **9/9 ALL PASS**（`[WS-5]` **`1020.6 FPS`**）；`pageoffs(7) == pageoffs_tiled(7) == pageoff_ok(7) == pins(7) == unpins(7) == drm_unpins(7)`、`shared_surfs == 0`、`reset_count == 0`、`mhb_pf == 0`。
  - **后续观察**：`row % 32` 已在 `LsDRM 1.3.35` 全 7 组 `dst_sub256` 硅片验通，**`LsDRM 1.3.36` 已正式将 `debug.lsdrm_surfshare` 开机默认置 `1`**（见下文），后续可推进阶段 2B（2D Tiled+DCC 压缩共享）。安装脚本：[install-lsdrm-1.3.33-surfshare-2d-tiled.sh](ls-drm/install-lsdrm-1.3.33-surfshare-2d-tiled.sh) + [install-lsdrm-1.3.34-gce-subtile.sh](ls-drm/install-lsdrm-1.3.34-gce-subtile.sh) + [install-lsdrm-1.3.35-surfshare32-pubcache.sh](ls-drm/install-lsdrm-1.3.35-surfshare32-pubcache.sh) + [install-lsdrm-1.3.36-surfshare-default-on.sh](ls-drm/install-lsdrm-1.3.36-surfshare-default-on.sh)。
- [x] **WebGL / 高 Draw-Call 性能突破三波联发：分级精简 `VkDescriptorSetLayout` + SPIR-V 紧凑 Binding 重映射 + 分 Set 增量绑定 + 零时钟 trace + 零 ARC / `last_p == p` / `UBO_ONLY` 尾区跳过 + VB/VF 安全修正（`NVMTLDriver 76955217 → AF92E485 → 60ACE3FD`，纯用户态免重启，2026-12-07 实机验通！）**
  - **第一波（`76955217`）**：定位 10 FPS 根因（`gf_bind_descriptor_sets_internal` 遍历 32 `STORAGE_BUFFER` + 128 `STORAGE_IMAGE` 触发每 draw 320 次 `pil_cs_add_buffer` / 640 次 `LOCK` 原子锁，吃掉 ~60% CPU）→ 落地 6 档分级 `VkDescriptorSetLayout`（`UBO_ONLY`/`TEX16`/`FULL` + per-tier `dcache[6][32]`）+ 分 Set 增量 `vkCmdBindDescriptorSets` + `nvk_buffer.bda` / `tex_used_hi` / `_embState` / `_vertFn/_fragFn` / `_lastRetainedPs`；Chrome Aquarium 10,000 鱼 `10 → 30 FPS (3.0×)`，Metal 10k-draw `12.4 → 63.1–67.0 FPS`。
  - **第二波（`AF92E485`）**：对 30 FPS 现场二次采样发现剩余热点为 `gf_bind_descriptor_sets_internal` 641 次前缀和循环（16.6%，因 `binding=640`）与 `nvmtl_trace_on()` 每 draw 5–7 次 `clock_gettime_nsec_np`（~7.5%）→ ① 新增 `nvmtl_spirv_remap_bindings()` 将 `UBO_ONLY` 压至 `binding 0/1`、`TEX16` 压至 `0..33`（不触碰 set 2/3）；② `nvmtl_trace_refresh()` 移至 `commandBuffer` 创建时刷新，热路径零时钟调用；③ `_lastRetainedIb` + `nvmtlBindBytes` 同对象跳过 ARC retain/release + `nvmtl_bytes_ring` 溢出块 256 KiB；Chrome Aquarium 10,000 鱼提至 **`40 FPS (4.0×)`**。
  - **第三波 + 第二波安全修正（`60ACE3FD`）**：① `nvmtlBindSamplerPipeline` 内联零 ARC `_embState == 1` 快路径 + `nvmtlBindBytes:` 原始指针 `nvmtl_bytes_ring_ptr()` 零 ARC + `nvmtl_trace_on()` 分支预测；② `nvmtl_snapshot_set_c()` 同管线（`last_p == p`）双超快路径（clean stage 与同页仅 buffer 变更，校验 `c->sets[last_idx].set`）+ `UBO_ONLY` 跳过 1 KiB 纹理尺寸尾区（严格由 `!p->uses_heap[which]` set 2 检测门控）；③ 对照 `libvulkan_gf.so` 反汇编移除不安全的 VB/IB/Topology 去重（保留 `__builtin_ctz`）：静态 stride 管线将 `gf_initialize_vertexstride_command`（`0xcad15`）烘焙进管线状态且 `gf_CmdBindVertexBuffers` 通过 `cmd->0x2300 |= 0x100`（`0x9227c`）触发 VF 缓存刷新（`0x9ea1f`），而 `gf_CmdSetPrimitiveTopologyEXT`（`0x925e0`）与 `gf_CmdBindIndexBuffer`（`0xa1160`）底层已原生去重。
  - **实机演进与回归验收（`60ACE3FD`，`surfshare=0`，`reset_count=0`，`mhb_pf=0`）**：
    - **Chrome WebGL Aquarium 10,000 条鱼**：**`10 FPS → 30 FPS → 40 FPS (4.0×)`**，Chrome GPU 内 `libvulkan_gf.so` 占比从 **66.1% 压至 < 2.5%**；桌面 + 10,000 鱼实机均正常；
    - **7G100 直连 Metal A/B（`44255B11 → 60ACE3FD`）**：10,000 draws 编码 **`71.26 → 5.25 ms`（`13.6×`）**，总帧 **`12.6 → 97.3 FPS (7.7×)`**；2,000 Three.js 多材质切换编码 **`22.25 → 3.33 ms`（`6.7×`）**，总帧 **`34.1 → 107.7 FPS (3.16×)`**；
    - **回归全通**：`stage2_metal_test --ws-preflight` **9/9 PASS**、混合 Tier+重映射（`UBO → TEX16 → FULL → UBO → STEX`）**5/5 逐像素 PASS**、动态↔静态顶点 stride 切换回归（`test_dyn_stride_switch`：`AF92E485 FAIL → 60ACE3FD PASS`）。
  - **后续进阶路线（实采排除 `VkPipelineCache` 空 stub）**：`LsDRM 1.3.35` 两项已冷启验通（见下方条目）；下一步为全桌面 `debug.lsdrm_surfshare=1` 长压评估默认开启（`LsDRM 1.3.36`）及阶段 2B（2D Tiled+DCC）。
- [x] **`LsDRM 1.3.35` (`DD71D1D3`) + `NVMTLDriver` (`8CB74899`)：2D Tiled `surfshare` 放宽 `row % 32`（全 7 组 `dst_sub256` 硅片验通）+ `SURF_PUBLISH` VA 区间精准失效修复 `pub_cache_hits`（2026-12-07 冷启验通！）**
  - **改动与依据**：
    1. **2D Tiled `surfshare` `row % 32`**：依据 `libvulkan_gf.so` `hw_gce_copy`（`0x1977e0..0x19781d` 写 3-bit `dst_sub256 = ((row_pitch >> 5) & 7) << 7`）+ `init_layout_common`/`init_desc2d`（`0x19105f..0x191081`, `0x195b90..0x195b9b`），将 `ls_render_surf_open_ex` 与 `NVMTLDevice.m` / `nvmtl_vk.c` 的 2D Tiled 行步长门控从 `row % 256` 放宽至 `row % 32`（覆盖任意宽度 Electron/浏览器窗口 `IOSurface`），同时保持 Lisuan Linear 回退路径严格 `row % 256`；
    2. **`SURF_PUBLISH` VA 区间精准失效**：新增 `ls_render_set_va_inv_cb()` 在 `pt_map_bo_range()`（`MAP_VA`/`FREE_VA`/`GEM_CLOSE`）、`ls_render_release_owner()`、`ls_render_recover_gpu_ex()`（含软复位与 S3 唤醒）触发精确区间重叠失效，取代按整 VM `va_unmap_gen++` 误清扫描输出双槽乒乓 PT 缓存；新增 RO sysctl `debug.lsdrm_pub_cache_misses` 与 `debug.lsdrm_pub_cache_invs`（94/94 对称）。
  - **离线与真机冷启验收**：
    - 离线门禁：`verify_hw_primitives` **66/66 PASS**，`test_render_core_offline` **CHECK A~V 0 failures**，外部符号 `393`（`NEW_EXT_SYMS=0`），sysctl `94/94` 对称；
    - **`pub_cache_hits` 实机跃升**：由 1.3.34 的 **`1.81%`**（`2,871/158,591`）跃升至 **`99.75%`**（`debug.lsdrm_pub_cache_hits = 12,456`、`misses = 31`、`invs = 0`，稳态连续 +8,489 次发布 0 miss）；
    - **7G100 硅片 7 组 `dst_sub256` 全部 0 误差**：`debug.lsdrm_surfshare=1` 下 `test_surfshare_2proc` **13/13 ALL PASS**（`+32/+64/+96/+128/+160/+192/+224 B` 全部 7 组非零余数共 **2,134,016 像素** Ring1 GCE 硬件 2D 解块 0 误差、`2560×1440` 60 帧 **525.2 FPS / 1.90 ms**、`row=4016` 非 32B 干净回退），`--ws-preflight` **9/9 PASS**（`[WS-5]` **`153.6 → 861.0 FPS / 5.6×`**），`pins(14) == unpins(14) == pageoffs_tiled(14)`、`shared_surfs=0`、`reset_count=0`、`mhb_pf=0`。安装脚本：[install-lsdrm-1.3.35-surfshare32-pubcache.sh](ls-drm/install-lsdrm-1.3.35-surfshare32-pubcache.sh)。
- [x] **`LsDRM 1.3.36` (`D35EC15E`) + Wave 4 `NVMTLDriver` (`D3E34CAC`)：全桌面默认开启 `debug.lsdrm_surfshare=1` + 高 Draw-Call Wave 4 深度榨干（2026-12-07 冷启验通！）**
  - **`LsDRM 1.3.36` (`D35EC15E`)**：将 `gSurfShareEnabled` 开机默认置 `1`（保留 `-lssurfshareoff` 启动锁关与 `sysctl` 热切，零新硬件写入、393 外部符号 `NEW_EXT_SYMS=0`、94/94 sysctl 对称）；实机冷启一次进桌面稳定运行，真实桌面累计 **`6,047` 次 2D Tiled 跨进程零拷贝提交**、`51/51` 次 GCE 解块 `pageoff_fail=0`、`pub_cache_hits = 46,436/46,494`（**`99.88%`**）、`test_surfshare_2proc` **13/13 ALL PASS（`2560×1440` 60 帧 `554.3 FPS / 1.80 ms` 新纪录）**、`--ws-preflight` **9/9 PASS（`[WS-5]` `743.5 FPS`）**、`reset_count=0`、`mhb_pf=0`。安装脚本：[install-lsdrm-1.3.36-surfshare-default-on.sh](ls-drm/install-lsdrm-1.3.36-surfshare-default-on.sh)。
  - **Wave 4 `NVMTLDriver` (`D3E34CAC`)**：依据 30,000 鱼实采热点实施 5 项纯用户态优化：① `buf_addr[2][32]` 连续影子 256 B `memcpy` 取代 32 槽结构体跳表扫描 + `TEX16`（`!uses_heap`）只清 `0..15` 纹理尺寸槽（省 896 B/draw `bzero`）；② `NVMTL_TABLES_PER_PAGE 256 → 1024`（切页与全量描述符重建降 4×，`NVMTL_KEEP_PAGES=64` 保持 96 MiB 上限不变）；③ `nvmtl_vk_cmd_vertex_inputs` 合并连续顶点缓冲为单次 `vkCmdBindVertexBuffers[2]`（保留 VF 刷新与动态 stride 语义）；④ `supportsFamily:` `dispatch_once` + relaxed 负载去 `atomic_fetch_or` 锁开销；⑤ `nvmtl_bind_graphics_sets` 2-offset 专化快路径 + 绑定/绘制热路径 `__unsafe_unretained` 零 ARC 与同缓冲跳过 `ResSet` 查表；实机 10k-draw 编码压至 **`3.67 ms`（`132.2 FPS`，累计 `19.4×`）**、2k Three.js 压至 **`2.82 ms`（累计 `7.9×`）**，`test_tier_switch` 5/5 PASS、`test_dyn_stride_switch` PASS。
- [x] **沙箱进程 2D Tiled `surfshare` `EPERM` 静默回退根治 + Safari `/dev/null` 回退（`libvulkan_lisuan 41EDA54E` + `NVMTLDriver AF0F45D8`，纯用户态免重启，2026-12-07 实机验通！）**
  - **实采定位**：对 `LsDRM 1.3.36` 桌面实时采样发现 `Antigravity Helper`（Electron GPU 进程，65.6% CPU）约 70% 活跃 CPU（358 样本）仍在跑 `nvmtlSurfaceOutFusedReadback → _platform_memmove`；核实 Chrome / Electron / Safari（`com.apple.WebKit.GPUProcess.sb`）的 GPU 沙箱仅放行 `hw.*` / `kern.*` `sysctl-read` 白名单，`sysctlbyname("debug.lsdrm_surfshare")` 一律返回 `EPERM` 导致三大浏览器/IDE 引擎全部被静默关掉 `surfshare=1`，且 Safari 沙箱同时未放行 `/dev/null`；
  - **零重启修复**：① `ls-vk-bridge/drm_backend.c` 导出 `ls_nvk_surfshare_caps()`，经沙箱放行的 `IOAccelLsDRMClient` 发起零副作用 `LS_DRM_IOCTL_SURF_OPEN_V2`（`surface_id=0` + `EXISTING_ONLY`，跳过 `surf_pin`、`ENOTSUP` vs `EINVAL` 精确判态）；② `nvmtl_vk.c` 新增 `nvmtl_ls_surfshare_poll()` 在 `sysctlbyname` 遇 `EPERM` 时回退走该探针（1 秒缓存，保留 `sysctl` 热切与 `-lssurfshareoff`），并为 `nvmtl_vk_surface_vram_ex()` 补齐 `open("/dev/null")` → `pipe()` 占位 fd 回退；③ `install-nvmtl-o2.sh` 补齐 `libvulkan_lisuan.dylib` 覆盖前 `rm -f` 防在线解链覆写；
  - **实机验收**：双重禁止沙箱（同时禁 `debug.*` sysctl 与 `/dev/null`）下 `test_surfshare_2proc` **13/13 ALL PASS**，2560×1440 双进程吞吐由 **`79.2 → 336.6 FPS`（`+4.25×`）**、外部内核确认 `pageoffs_tiled +11/11`（`pageoff_fail=0`）；非沙箱 `--ws-preflight` **9/9 PASS（`[WS-5]` `1050.1 FPS`）**；Chrome 重开跑 **30,000 条鱼 WebGL Aquarium 实机达 `25–26 FPS`**（GPU 进程 `nvmtlSurfaceOutFusedReadback` `memmove` 归零、Wave 4 四个热点函数全部退出热点榜、`WindowServer` CPU `58.7% → 49.6%`、`pub_cache_hits = 99.95%`、`reset_count = 0`、`mhb_pf = 0`）。
- [ ] **全栈内核日志静默**：为 `LsAccel` 与 `LsDRM` 补齐 `-lsverbose` 启动开关，日常运行零多余内核日志。
- [x] **超频模式开关（MCU Boost Lock：1836 → 1998 MHz，`LsDRM 1.3.28` + `LisuanMonitor`，2026-12-06 已验通！）**：已接入 7G100 MCU 邮箱 Boost Lock 与 Guilty VM 故障隔离（`64e0688`），并在 `LisuanMonitor.app` 集成交互开关。

---

## 4. 常用验收命令速查

```bash
# 核对已加载 kext 版本与 UUID
kmutil showloaded --list-only | grep -E 'LsDRM|LsAccel|LsGopFB|LsAudio'

# 查看硬件呈现、逐进程统计与实时 GPU 利用率计数器
sysctl debug.lsaccel_frames_ok debug.lsaccel_hwblits debug.lsaccel_flips \
       debug.lsaccel_gpu_util debug.lsaccel_proc_submitters

# 查看 LsDRM 1.3.36 时钟门控、双向量 MSI 中断、2D Tiled 跨进程共享、64K 大页、Ring1 GCE、CF/DCC、调度、syncobj 与资源池实时水位
sysctl debug.lsdrm_cg debug.lsdrm_msi_vecs debug.lsdrm_irq_active debug.lsdrm_irq_wait \
       debug.lsdrm_irq_phb debug.lsdrm_irq_storm debug.lsdrm_irq_misc debug.lsdrm_irq_misc_storm \
       debug.lsdrm_mhb_pf debug.lsdrm_mhb_cl_ill debug.lsdrm_irq_therm debug.lsdrm_irq_dpe debug.lsdrm_irq_dpe_en \
       debug.lsdrm_huge_page debug.lsdrm_pt_l2_64k debug.lsdrm_huge_bos debug.lsdrm_huge_active \
       debug.lsdrm_gce_blit debug.lsdrm_gce_blits debug.lsdrm_zerocopy debug.lsdrm_zc_blits \
       debug.lsdrm_pub_cache_hits debug.lsdrm_pub_cache_misses debug.lsdrm_pub_cache_invs \
       debug.lsdrm_cf_enable debug.lsdrm_cf_allocs debug.lsdrm_cf_clears debug.lsdrm_cf_fails \
       debug.lsdrm_sched_prio debug.lsdrm_hw_limit debug.lsdrm_sched_throttles debug.lsdrm_sched_ws_yields \
       debug.lsdrm_syncobj_wait debug.lsdrm_syncobj_waits debug.lsdrm_syncobj_timeouts debug.lsdrm_syncobjs \
       debug.lsdrm_surfshare debug.lsdrm_surfshare_tiled debug.lsdrm_shared_surfs debug.lsdrm_pageoffs debug.lsdrm_pageoffs_tiled debug.lsdrm_fastwait \
       debug.lsdrm_bos debug.lsdrm_vms debug.lsdrm_pt_l2 debug.lsdrm_pt_free \
       debug.lsdrm_vram_mb debug.lsdrm_invis_mb debug.lsdrm_invis_spans debug.lsdrm_umaps \
       debug.lsdrm_reset_count

# 查看 LsGopFB 1.2.16 VRR / DP Range / Gamma / HDR10 / HAU 音频诊断状态
sysctl debug.lsgopfb_vrr debug.lsgopfb_vrr_cap debug.lsgopfb_dp_range debug.lsgopfb_gamma \
       debug.lsgopfb_hdr debug.lsgopfb_hdr_cap debug.lsgopfb_hdr_eotf \
       debug.lsgopfb_hdr_edid_nits debug.lsgopfb_hdr_active debug.lsgopfb_hdr_meta_cnt \
       debug.lsgopfb_audio_mask

# 查看 LsAudio 1.0.1 DP/HDMI 硬件音频控制器、Codec、热插拔发布与 MSI 中断状态
sysctl debug.lsaudio_gcap debug.lsaudio_statests debug.lsaudio_codec_id \
       debug.lsaudio_pins debug.lsaudio_eld_mask debug.lsaudio_published debug.lsaudio_active \
       debug.lsaudio_msi debug.lsaudio_irq_cnt debug.lsaudio_timer_cnt \
       debug.lsaudio_starts debug.lsaudio_lpib

# 运行 Metal 3 合成回归测试
./ls-metal-plugin/stage2_metal_test --ws-preflight
```

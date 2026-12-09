# Lisuan LX 7G100 创始版 — macOS 15 (x86_64) GPU Driver Stack

**中文** | [English](README_EN.md)

> 面向 **砺算科技（Lisuan Tech）LX 7G100 创始版（Founders Edition）**（PCI `4c54:5006`，48 CU / 12 GiB GDDR6，固件 `v2.7.2_80a8b7`）的 macOS 15 Sequoia x86_64 全栈开源显卡驱动、Metal 3 / Vulkan 1.3 渲染管线、VideoToolbox 硬件视频解码与原生硬件监控应用。
>
> **交流群（QQ）**：`1125744009`

---

# 目前的问题

- 调整显示器分辨率可能导致黑屏或闪烁（如切换 Dell 显示器分辨率时出现闪烁）
- 高负载 3D / WebGL 游戏（如 Saltline / Aquarium）与双屏 4K@120Hz 桌面在 `LsDRM 1.3.50` + `LsGopFB 1.2.21` + `LsAccel 1.1.14` + `LsAudio 1.0.4` + `NVMTLDriver DF7753D7` + `libvulkan_lisuan C41CDE64` + `liblsvt_h264 4805B8D2` 下已实现零死机/零 watchdog、**`LsDRM 1.3.50` + `liblsvt_h264 4805B8D2` VPU 硬件稳定性根治（64 KiB SysMem BO 对齐消除 720p 等参考帧 MHB L2 Page Fault 风暴 + VC9000D/E 12-bank MHB flush `get_addr_2k` 与操作码级精确修补消除 `BAR0[0x0]` 越界写 + VCMD 异常自动复位 `debug.lsdrm_vpu_err_resets=0`）**、**`LsDRM 1.3.49` 无锁 tiled 扫描输出与 WindowServer 活跃期 Ring0 限流（`debug.lsdrm_ws_app_cap=1`）**、**`WindowServer` 中间合成表面零拷贝（消除 4K/2K `5.2 GB` 无用 CPU 回读 `memcpy -99.3%` + Ring1 GCE 2D Tiled 直扫 BAR0 兜底 + `debug.lsdrm_irq_spin_us=20` 缩短 MSI 忙等，桌面输出 `62.4 → 146.4 fps (2.35×)`、单帧 CPU `-64%`、单帧 GPU `-85%`、主线程空闲余量 `4% → 53.3%`）**、**VPU 拆锁脱离全局 `gLock`（VC9000D + VC9000E + Ring0 3D + Ring1 GCE 四路真正硬件并行）+ 200 µs 亚毫秒 VCMD 等待**、硬件 DCC/CF 压缩池 + 64 KiB 大页 + 双向量 MSI（Vector 0 围栏快路径 + Vector 1 MHB 故障/热告警/可选显示中断）+ A1 硬件时钟门控 + MCU Boost（`1836 → 1998 MHz`）+ Guilty VM 隔离 + `os_wait_from_cpu` 挂死盲区修补、**2D Tiled 跨进程 `IOSurface` 共享显存开机默认启用（`debug.lsdrm_surfshare=1`，`row % 32` 全 7 组 `dst_sub256` 32B 步长硅片验通，含沙箱 `ls_nvk_surfshare_caps` 探测与 `pipe()` 占位 fd 回退让 Chrome/Electron/Safari 全命中）+ Ring1 GCE 硬件 2D 宏块/子块解块 `pageoff` + `SURF_PUBLISH` VA 区间精准失效（`pub_cache_hits` 命中率 `1.81% → 99.95%`）**、**四波高 Draw-Call 优化 + `IOSurfaceCopyValue`/`CFSTR`/无锁 `_surfMonitor` 热路径瘦身（Chrome WebGL Aquarium 10,000 条鱼 `10 → 60 FPS` / `6.0×`、30,000 条鱼实机达 `25–26 FPS`，10k-draw 编码 `19.4×` / `132.2 FPS`，IOSurface 绑定 `2.70×`）**、DP VESA Full Range 全范围显色、按需热插拔 DP/HDMI 硬件音频与白名单零排除（`*`）；`NVMTLDriver` 已合入跨进程单平面 `IOSurface` 同步发布顺序加固与 PCIe `maxTransferRate` 带宽回退，剩余待办详见下方功能列表与 [Lisuan-待办与优化清单.md](Lisuan-待办与优化清单.md)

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
| ✅ | 显示 | 纯单卡混刷双屏（4K@120Hz + 2K@60Hz）、DP VRR（48–120Hz）、VESA Full Range 全范围、硬件光标、10-bit 与 HAU 音频桥接（`LsGopFB 1.2.16`） | 拔掉副卡独立启动，支持混刷双屏（4K@120Hz HBR3+DSC+1C4P PLL + 2K@60Hz）、**DP Adaptive-Sync / FreeSync VRR 孪生模式**（系统设置同时列出「可变 48–120 赫兹」与固定 120/60/50 Hz 且支持零闪烁快切，`-lsvrroff` 急停）、**原生硬件光标平面**（`DISP_CURSOR_PLANE`，`debug.lsgopfb_hwcursor=1`）、10-bit 硬件扫描（`DISP_FB_FMT_X2R10G10B10` / `kIO30BitDirectPixels` + ABI v4 `scanout_30bit`）、**`1.2.16` DP VESA Full Range（0–255 / 0–1023，`MSA MISC0[3]=0` 根治 DELL U2725QE 画面发白，支持 `debug.lsgopfb_dp_range=0/1` 零灭屏实时切换）+ 恒等 Gamma LUT 10-bit 无损旁路**、256×30-bit 硬件 CRTC Gamma LUT（含热插拔 15s 全黑 LUT 防护与 `debug.lsgopfb_gamma` 开关）、VSync 边沿硬 Flip、`Rback_Vcounter` 锁相 VBL，以及 GPU 侧 HAU/ELD 音频与多屏 HDR sysctl 聚合 |
| ✅ | 显示 | DP 单屏冷启热插副屏、息屏 HPD 唤醒 & DPMS 休眠唤醒（`LsGopFB 1.2.13`） | 单屏开机预留空闲 Head 1（64 MiB）随时热插拔第二台 DP 显示器即刻点亮（`1.2.13` 修复几何同步与热插拔全黑 Gamma LUT 黑屏）；支持息屏期间热插拔经 `IODisplayWrangler` 唤醒桌面与 DPMS 休眠恢复 |
| ✅ | 显示 | 7G100 硬件 DMA Blit + 双缓冲 VSync 原子硬 Flip | 100% 硬件呈现，Blit 前确认上一帧翻页已锁存，消除拖动撕裂锯齿 |
| ✅ | 渲染 | Metal 3 / Vulkan 1.3 / OpenCL 硬件加速（`NVMTLDriver AF0F45D8` + `libnvmtl_translate v3.2` + `libvulkan_lisuan 41EDA54E`） | `NVMTLDriver.bundle`（同步 NullMoth 3.2 稳定性、跨进程单平面 `IOSurface` 同步加固、PCIe `maxTransferRate` 带宽回退、阶段 1+2A 2D Tiled 跨进程共享门控与 `row % 32` 32B 步长放宽 + 沙箱 `ls_nvk_surfshare_caps`/`pipe()` 回退，以及四波高 Draw-Call 分级精简 `VkDescriptorSetLayout` / SPIR-V 紧凑 Binding 重映射 / 分 Set 增量绑定 / 零 ARC / Wave 4 地址表影子与批量顶点绑定热路径优化）+ `libnvmtl_translate` v3.2 + `libvulkan_lisuan.dylib`（含 `libSC.so` `MVT::i8` 移位 DAGCombiner 死循环修复、`libvulkan_gf.so` `os_wait_from_cpu` 挂死盲区三阶段单调墙钟 + `LS_GF_SYNC_WAIT` 升级修补、`SURF_OPEN_V2` 与沙箱 `ls_nvk_surfshare_caps`）；Geekbench 7 Metal `12010` / OpenCL 全通 |
| ✅ | 渲染 | 全应用沙箱直连与日志限速（`LsAccel 1.1.13`） | `IOAccelerator` 沙箱代理，WindowServer / Safari / Chrome / 微信 / IDE 等 0 崩溃；支持实时 `PerformanceStatistics` GPU 遥测、逐进程 `IOAccelSubmitter2`（活动监视器 `% GPU` / `GPU 时间`）、跨进程共享 VRAM 生命周期钉住、反向 DMA `pageoff`、翻页前 VSync 等待、`IOSurface::getLockSeed()` ABI v2 零拷贝一致性传递、10-bit `X2R10G10B10` 扫描适配（`l10r` 零拷贝 DMA Blit + `BGRA`/`RGhA` 8↔10-bit 无色偏转换）、`start()` 预缓存 9 个高频 `OSSymbol *`，以及 `1.1.13` 200/s 内核日志限速 |
| ✅ | 显存 | 完整 12 GiB GDDR6 显存与零泄漏资源管理 | 128 并发 VM、每进程动态 65,536 BO 表、Free-only 区间分配器、262K O(1) Umap、退出/注销 100% 零泄漏 |
| ✅ | 性能 | 独立硬件拷贝环 Ring1（`RB_INDEX_GCE`）+ 片上 VRAM → BAR0 零拷贝扫描输出与精准 VA 区间 PT 缓存（`LsDRM 1.3.36` + `LsAccel 1.1.12` + `NVMTLDriver AF0F45D8`） | 启用 7G100 独立硬件拷贝环 **Ring1（`RB_INDEX_GCE`, BAR2 `0x10010..0x1001c`）** 走 `procid=0` + Bypass 窗口与 3D/Compute Ring0 硬件并行承接 4K@120Hz 零拷贝扫描输出 Blit（支持 `debug.lsdrm_gce_blit=0/1` 热切与 `-lsgceoff` 急停）；叠加 **`1.3.35+` `SURF_PUBLISH` VA 区间精准失效双槽乒乓 PT 缓存**（无关瞬态 BO 卸载零误伤，实机 `debug.lsdrm_pub_cache_hits` 命中率由 `1.81%` 跃升至 **`99.95%`（`198,170/198,268`）**，新增 `pub_cache_misses`/`pub_cache_invs` sysctl）、16 槽双缓冲乒乓 + 片上 GDDR6 局部脏区恢复 + `UNPUBLISH` + `IOSurface::getLockSeed()` 校验，实机 `gce_blits/zc_blits = 13,073/13,073（100%）`、`WindowServer` Ring0 GPU 占用 **`297.9 → 120.2 ms/s（-59.6%）`**、Ring0 `submits/s` **`-28.9%`**、双屏无花屏无撕裂无闪烁（开机默认 `zerocopy=1` / `gce_blit=1`） |
| ✅ | 性能 | App → WindowServer 2D Tiled 跨进程 IOSurface VRAM 共享默认启用（`row % 32` + 沙箱全通）与 Ring1 GCE 2D 硬件解块（`LsDRM 1.3.36` + `NVMTLDriver AF0F45D8` + `libvulkan_lisuan 41EDA54E`） | 打破此前 4K 强制 `LINEAR` 退化瓶颈：**阶段 1**（WindowServer 扫描输出直跳过保留 `OPTIMAL+DCC+zerocopy+GCE`、`EXISTING_ONLY` 零污染快速探测、`<256 KiB` 小尺寸门控、弱 `NSMapTable` 缓存）+ **阶段 2A**（`SURF_OPEN_V2` 2D Tiled 共享显存 + Ring1 `RB_INDEX_GCE` 112 B 硬件 2D 宏块/方形子块解块 `pageoff`，离线 170/170 逐字节复现 `libvulkan_gf.so`，`1.3.35` 放宽 2D Tiled 行步长至 `row % 32` 覆盖任意宽度窗口而 Linear 回退严格保 `row % 256`）+ **`1.3.36` 开机默认 `debug.lsdrm_surfshare=1`**（保留 `-lssurfshareoff` 启动锁关与 `sysctl` 热切）+ **沙箱 `EPERM` 根治**（`libvulkan_lisuan 41EDA54E` 新增零副作用 `ls_nvk_surfshare_caps()` 经 `IOAccelLsDRMClient` 探测 + `NVMTLDriver AF0F45D8` `/dev/null`→`pipe()` 回退，令 Chrome/Electron/Safari 严格 GPU 沙箱全数直通 2D Tiled 零拷贝，双重禁止沙箱下吞吐 `79.2 → 336.6 FPS / +4.25×`、`pageoffs_tiled +11/11`）；全桌面实机：`32,252+` 次真实 App 零拷贝 2D Tiled 提交、`103/103` GCE 解块 `pageoff_fail=0`、`2560×1440` 双进程 **`75.2 → 554.3 FPS (7.37×，1.80 ms/帧)`**、`[WS-5]` **`1050.1 FPS`**、`test_surfshare_2proc` **13/13 全像素 0 误差**（含全部 7 组非零 `dst_sub256` `+32..+224 B` 共 2,134,016 像素、`777×555`、`512×256 RGBA16F`、`2560×38` 菜单栏方形子块及 `row=4016` 非 32B 干净回退）、`--ws-preflight` 9/9 PASS、`reset_count=0`、`mhb_pf=0` |
| ✅ | 性能 | 7G100 硬件 DCC / CF 显存压缩池 + 64 KiB 显存大页默认启用（`LsDRM 1.3.26`） | ① **硬件 DCC/CF 压缩池**：对齐 Linux `lisuan_gem.c:1710` 将 CF 表置于 `dom_invisual_vram` 底部 `0x10000000`（`cl_base=0x00800`、`MMIO 0x18034=0x04000800`、`DMC=0x89240492`），按实测 6-MHB `22/21` 线性映射律预留完整 `80 MiB`（`[0x10000000..0x15000000)`）与顶部 `373 MiB gap_size`，开机默认 `debug.lsdrm_cf_enable=1`（`-lscfoff` 急停）；② **64 KiB 显存大页（`MEM_TYPE_64KB`）**：对齐 Linux `lisuan_drv.c:310` / `lisuan_vm_cpu.c:61,195-219`，4K/64K 虚拟地址池硬隔离（零冲突）、仅 `>= 64 KiB` VRAM BO 启用大页（`< 64 KiB` 保持 4 KiB 零 BAR0 膨胀），开机默认 `debug.lsdrm_huge_page=1`（`-lsnohugepage` 急停），4K 64 MiB RT 写带宽在 DCC 之上再提 **`+9.8% ~ +15.6%`**（未压缩 `197 → 221–228 GB/s`、DCC `377 → 414–419 GB/s`），全套回归（`test_cf_profile` 20/20、`test_cf_decode3` 7/7、`--ws-preflight` 9/9、VC9000E/D 硬编硬解 4/4）全部零错、`reset_count=0` |
| ✅ | 性能 | `NVMTLDriver` `-O2` + 四波高 Draw-Call 优化（分级精简描述符/SPIR-V重映射/增量绑定/零 ARC/Wave 4 地址表与顶点批绑）+ 解锁异步提交 + 默认 BAR0 GDDR6 + Compute PSO 缓存 + 异步上传池 + 融合 `SurfaceOut`（`AF0F45D8`） | **高 Draw-Call 四波优化（`76955217 → AF92E485 → 60ACE3FD → D3E34CAC → AF0F45D8`）**：`UBO_ONLY`(binding `0`/`1`) / `TEX16`(binding `0..33`, 0 SSBO/STEX) / `FULL`(321) 分级 `VkDescriptorSetLayout` + SPIR-V 紧凑 Binding 重映射（`NVMTL_COMPACT_DESC_LAYOUT=0` 回退）+ 分 Set 增量 `vkCmdBindDescriptorSets`（`NVMTL_NO_INCR_BIND=1` 回退）+ `nvmtl_trace_on()` 零时钟快路径 + 零 ARC `_embState`/`nvmtl_bytes_ring_ptr`/`__unsafe_unretained` 绑定热路径 + `nvmtl_snapshot_set_c` `last_p == p` 双超快路径 + **Wave 4**：`buf_addr[2][32]` 连续影子 256 B `memcpy`、`TEX16` 16 槽裁剪（省 896 B/draw `bzero`）、`NVMTL_TABLES_PER_PAGE 256 → 1024`（切页降 4×，池上限稳持 96 MiB）、连续顶点缓冲合并单次 `vkCmdBindVertexBuffers[2]`、`supportsFamily:` `dispatch_once` + relaxed 负载 O(1) 缓存与 `nvmtl_bind_graphics_sets` 2-offset 专化快路径；将 `libvulkan_gf.so` 在 Chrome GPU 的占比由 **66.1% 压至 < 2.5%**：实机 **Chrome WebGL Aquarium 10,000 条鱼 `10 → 60 FPS (6.0×)`、30,000 条鱼叠加沙箱零拷贝达 `25–26 FPS`（`WindowServer` CPU `58.7% → 49.6%`）**、Metal 10k-draw 基准 **`12.6 → 132.2 FPS (10.5×，编码 71.26 → 3.67 ms / 19.4×)`**、2k Three.js 多材质切换 **`34.1 → 117.9 FPS (3.46×，编码 22.25 → 2.82 ms / 7.9×)`**；叠加解锁 `nvmtlSubmitAheadUnlocked` 异步提交（`CrGpuMain` 类锁阻塞 `69.3% → 0.0%`）、7G100 默认 `<= 256 KiB` / `48 MiB` BAR0 GDDR6 VRAM（索引绘制 VRAM 命中 `8.1% → 99.7%`）、SHA-256 Compute PSO LRU 缓存（`6.9×`）、16 槽 `HOST_CACHED` 异步上传池（`2.71×`）与融合 `SurfaceOut`（`+43.7%`） |
| ✅ | 稳定性 | GPU Hang 硬件软复位、Guilty VM 故障隔离 & VPU 恢复（`LsDRM 1.3.28`） | 完整移植 `gf_reset_hw`（92 步 MMIO 逐位校验），软复位后自动重建 VC9000D/E VCMD；`1.3.28` 新增 **Guilty VM 故障隔离**（失控进程断路保护桌面不连坐）与 `LsDRMGetTelemetry` 遥测接口 |
| ✅ | 中断/节能 | 双向量 PCIe MSI（Vector 0 围栏快路径 + Vector 1 杂项故障/热告警）+ A1 硬件时钟门控（`LsDRM 1.3.32`） | `1.3.29–1.3.31` 接入 PCIe MSI 围栏中断默认开启（`debug.lsdrm_irq_wait=1`）与 A1 硬件时钟门控（`debug.lsdrm_cg=1`，`-lscgoff`）；**`1.3.32` 启用 2-Vector MSI**（`configureInterrupts(2,2)` 取末尾 2 槽，实机 `debug.lsdrm_msi_vecs=2`）：Vector 0 走 `ls_gf_clear_fence_irq()` 围栏快路径，Vector 1 接管 MHB 页错误/`Cl_illegal`（`debug.lsdrm_mhb_{pf,cl_ill}`）、MCU 高温告警（`debug.lsdrm_irq_therm`）与可选 DPE 显示中断（`debug.lsdrm_irq_dpe_en=0/1`），VPU VCMD `0x3c000000` 强制屏蔽，双向量独立风暴熔断，`-lsnomiscirq` 急停 |
| ✅ | 监控 | 活动监视器整卡 + 逐进程 GPU 统计 & `LisuanMonitor.app`（`LsDRM 1.3.16` + `LsAccel 1.1.10`） | 系统活动监视器 GPU 标签页 / `⌘4` 历史曲线支持整卡占用率、温度、风扇、VRAM 与**逐进程 `% GPU` / `GPU 时间`**（经 `LsVkProcSubmitter : IOAccelSubmitter2` 实时发布，实机 11 进程验通，支持 `-lsprocstatsoff`）；`LisuanMonitor.app`（`1.0.1` 金色 7G 图标）提供 6 路片上温度、功耗、电压、7 路频率与 25 Hz 占用率 |
| ✅ | 电源 | 整机 S3 睡眠 / 唤醒全栈支持（`LsDRM 1.3.47` + `LsGopFB 1.2.21` + `LsAudio 1.0.4`） | 完整支持真机 ACPI S3 睡眠与唤醒：休眠前由 Ring1 GCE DMA 保存 80 MiB 硬件 CF/CL 压缩表 + 全部活跃 Invisible VRAM 并 CPU 保存 PT Arena + BAR0 显存；唤醒时先静音 `HDAU@0,1` 恢复 7G100 `ExtCap 0x15` ReBAR（`0x940→0x840`）与 `BAR0..5`（DMC 0 ms 就绪），14–21 ms 写回 PT+BAR0、Ring1 GCE DMA 写回全部 CF/CL 与显存并立即释放临时内存（支持 `debug.lsdrm_s3_invis=0/1` 热开关与 OOM 安全回退）；**`LsDRM 1.3.47` 默认开启可换页压缩模式（`debug.lsdrm_s3_pageable=1`）**：使用瞬态 `<=16 MiB` wired 中转（休眠期归零）+ 4 MiB `IOMallocPageable` 可换页压缩内存（2,301 MiB `pg=2301MiB wired=0MiB` 唤醒 **`702 ms`** / 总计 **`724 ms`**，满载自动回退 `IOMallocAligned`、唤醒流式逐块释放，开箱适配 16/32/64 GiB 全机型），大内存可通过 `-lss3wired` / `lss3pageable=0` / `debug.lsdrm_s3_pageable=0` 切回 16 MiB wired 零拷贝直写（2,161 MiB 唤醒 **`408 ms`** / 总计 **`423 ms`**）；`LsGopFB 1.2.21` 经 `LsDRMS3WaitReady` 屏障执行 `display_device_hw_init`（4 ms）+ 双屏 S3 modeset（4K@120Hz + 2K@60Hz 零花屏）+ `familyDidWake` + 光标恢复；`LsAudio 1.0.4` 异步恢复 HDA 控制器、AFG D0 与 PCIe MSI（73 ms 零重试、`eld_mask=9`/`published=9`、纯 MSI 播放零掉线），全程 `mhb_pf=0`、`mhb_cl_ill=0`、`reset_count=0` |
| ✅ | 性能 | 4K@120Hz 桌面提交与 `WindowServer` 合成开销优化（P1-A + P1-B + P3） | 已完成 Compute PSO 缓存（`6.9×`）、异步上传池与查询缓存（`2.71×`）、独立硬件拷贝环 Ring1（`RB_INDEX_GCE`，`WindowServer` Ring0 GPU **`-59.6%`**）、内核 `pa0`/`OSSymbol` 预缓存及 2D Tiled 跨进程共享显存 + GCE 硬件 2D 解块（`debug.lsdrm_surfshare=1` 可热开） |
| ✅ | 音频 | DP / HDMI 原生硬件音频输出与按需热插拔发布（PCI `4c54:5010`，`LsAudio 1.0.1` + `LsGopFB 1.2.16`） | 独立原生 `IOAudioFamily` 驱动（零 Lilu / 零 AppleALC / 零 AppleHDA 补丁，与板载 Realtek 声卡完全共存），直驱 7G100 HDA 控制器（`GCAP=0x4001` 4 路 OSS / 64OK、Codec `0x4c545020` @ CAD 1）与 GPU HAU ELD FIFO；`1.0.1` 支持**按需热插拔动态发布**（仅在声音设置显示已接显示器 `DELL U2725QE` / `HD270 DP`，未接空 DP 口自动隐藏，按端口分配稳定 `GlobalUniqueID`，`-lsaudioallpins` 可强制显示全 4 口），支持 44.1/48/96/192 kHz × 16/24-bit 立体声 LPCM、纯整数无 SSE 裁剪器（0 LSB 误差）+ 原生系统音量滑块/静音、纯 MSI 硬件中断（`msi=1`、`timer_cnt=0`），支持 `-lsaudiooff` 急停 |
| ✅ | 媒体 | 硬件视频解码引擎（VC9000D VCMD + `gf_drv_video.so`） | 已在 macOS 15 真机跑通 22 个硬件 Profile，H.264 128×128 首帧硬件解码 NV12 像素与 FFmpeg 软解 **0 误差（`max_diff=0`）** |
| ✅ | 媒体 | VideoToolbox 硬件视频解码插件（`liblsvt_h264.dylib 4805B8D2` + `LsDRM 1.3.50`） | 已接入 `NVMTLDriver.bundle` 自动注册，结合 **`LsDRM 1.3.50` VPU 独立双锁 + `hw_pid_vpu_pins` + 200 µs 亚毫秒 VCMD 等待 + 12-bank MHB flush (`get_addr_2k`) + 64 KiB SysMem BO 对齐 + VCMD 异常自动复位** 与运行时 CPUID 4 路 AVX2/SSE2 非时态拷贝 + 解码 SysMem 分域路由，支持 **H.264**（720p/1080×1080/1920×800/1080p `188.9 FPS` / **4K `60.4 FPS`**，`mhb_pf=0`）、**HEVC 8/10-bit**（720p `228.9/176.9 FPS` / **4K Main10 `75.7 FPS`**）与 **AV1 8/10-bit**（720p `290.7/230.3 FPS` / **4K 10-bit `53.7 FPS`**，已修复 Chrome 多标签页暂停切换与动态切分辨率死锁），4K10 帧拷贝 `4.25 → 1.64 ms / 2.6×`、NV12/P010 输出与 FFmpeg 软解 **0 误差（`max_diff=0`）** |
| ✅ | 媒体 | VideoToolbox 硬件视频编码引擎（VC9000E，H.264 / HEVC，`LsDRM 1.3.50`） | 已打包进 `liblsvt_h264.dylib`（自动注册，支持 `LS_NO_VPU_ENC=1` / `LS_VPU_NO_SIMD=1` 开关），`VTCompressionSession` 原生命中硬件（`UsingHardwareAcceleratedVideoEncoder=TRUE`）；叠加 **`LsDRM 1.3.50` 独立 `gVpuEncLock` + 200 µs 亚毫秒等待 + 12-bank MHB flush + 尾部 RREG/JMP 精确修补（保护 `reg_pool[0..1]` 跨进程快照）** 与单遍 16 像素 AVX2 BT.709 `BGRA→NV12`（9× 提速、0 字节误差）/ 4 路 AVX2 非时态 BAR0 上传，实测 **H.264**（1080p BGRA 录屏 **`224.6 FPS`**）与 **HEVC**（1080p BGRA **`241.1 FPS`** / **4K NV12 `86.7 FPS`** / **4K BGRA 录屏 `77.9 FPS`**）编解码闭环零错误；**4K10 硬解（`52–53 FPS`）+ 4K 硬编（`41.1 FPS`，vs `1.3.36` `16.7 FPS` / `2.46×`）+ 3D 合成（`316–445 FPS`）三路并发零卡顿**（`debug.lsdrm_vpu_parallel=137`，`mhb_pf=0`、`vpu_err_resets=0`、`reset_count=0`；注：官方 `gf_drv_video.so` 未开放 AV1 编码） |
| ✅ | 兼容 | 白名单零排除（`nvmtl-allow.txt` 仅 `*`，`NVMTLDriver 77C6A8A1`） | 修复 `-SecurityAgent`（不支持 stage-in 安全空 compute pipeline，根治 `SIGFPE` 注销），并通过只读共享着色器缓存回退（`/Library/GPUBundles/nvmtl/{aircache,spvcache}`）+ `prewarm_vt_cache` 预热清零 `-VTDecoderXPCService` 与 `-WallpaperVideoExtension`；冷启实测两项服务正常加载 `NVMTLDriver` 0 崩溃 |
| ✅ | 显示 | DP HDR10 静态元数据输出（`LsGopFB 1.2.14` → `1.2.15`） | 实现 EDID CTA-861 Ext `0x06`（ST 2084）解析、BT.2020/BT.2100 10 bpc VSC SDP + VESA Full Range + DRM InfoFrame SDP（`0x87` v1.3）+ 双缓冲零闪烁热更新 + `kIOFBHDRMetaDataAttribute` + HDR 态 Gamma LUT 自动旁路（`-lshdroff` 开关）；在 DELL U2725QE 开启 Smart HDR 后免重启热更新 `IOFBTimingRange` 与 53 档 HDR10 孪生模式，macOS 系统设置原生出现「高动态范围（HDR）」开关，`1.2.15` 进一步支持多屏 `debug.lsgopfb_hdr*` 聚合观测与控制 |
| ✅ | 渲染 | WebGL 单元素采样器数组兼容（`fps3ademo-saltline` 白屏修复，`libnvmtl_translate FF0EEC74`） | 补丁 [translator-single-element-sampler-array.patch](patches/translator-single-element-sampler-array.patch) 修复 `metal2vulkan` 对 Three.js/ANGLE `array<sampler, 1>`（`byval([1 x ptr addrspace(2)])`）翻译拒收导致的 GPU 进程崩溃与 WebGL 白屏，已接入 CI 自动编译并实机验通 |
| ✅ | 稳定性 | `LsDRM` Ring0 流控 / `kcmd` 防覆写 / 真 `drm_syncobj` / 高 DMA 上限与 WindowServer 40s Watchdog 根治（`LsDRM 1.3.26` + `libvulkan_lisuan 6ED78880`） | 补齐 Ring0 `mmio_head` 空间校验、64 KiB `kcmd`（2048 槽）退休保护、非强抢无锁 `procid` 驱逐、真实 `LS_GF_CS` `signal_objects` + `DRM_IOCTL_SYNCOBJ_WAIT`、WindowServer/Blit 高优直通与 `hw_limit=4`（普通应用双在途防串行限流）；`1.3.21+` 进一步将 `LS_MAX_DMA_PER_CS` 提至 `1000`、`LS_MAX_CS_SYNCOBJS` 提至 `256`（`>16` 堆路径降栈）、保护 VPU `dma_count==0` 分发不误劫持 GFX 围栏、新增 `LS_GF_CS` 错误日志与 `WAIT_SUBMIT >5s` 二进制 syncobj 排空兜底，实机 `reset_count=0`、`syncobj_timeouts=0`、`--ws-preflight 9/9 PASS` |
| ✅ | 进阶 | 超频模式与自动动态 MCU Boost 开关（1836 ↔ 1998 MHz，`LsDRM 1.3.51` + `LisuanMonitor 1.0.3`） | 支持手动常驻 Boost Lock（`debug.lsdrm_boost`）与独立专用 workloop 滞回自动动态 Boost（`debug.lsdrm_auto_boost`，默认 `0` 关闭，开启后负载 `>=50%` 持续 `200 ms` 自动升频、空闲 `<25%` 持续 `2.5 s` 自动回落，支持 `lsautoboost=1` / `-lsnoautoboost` / `-lsboostoff`），并在 `LisuanMonitor.app` 顶部与菜单栏提供双独立交互开关及实时加速状态显示 |
| ✅ | 中断 | MSI 杂项向量（Vector 1：MHB 故障 / 热告警 / 可选显示 IRQ，`LsDRM 1.3.32`） | 已冷启实机验通（`debug.lsdrm_msi_vecs=2`，`ioreg` 连续双向量 `0x0a/0x0b`，`verify_hw_primitives` 55/55 逐 MMIO 一致，`spurious=0`/`storm=0`/`mhb_pf=0`/`reset_count=0`） |
| ✅ | 体验 | 全栈内核日志默认静默（`-lsverbose` 启动参数 + 运行期 RW `sysctl`，`LsDRM 1.3.38+` / `LsAccel 1.1.14` / `LsGopFB 1.2.17+` / `LsAudio 1.0.2+`） | 日常运行零多余内核日志，故障/告警/复位始终保留，支持 `-lsverbose` 与运行期 `debug.ls*_verbose=0/1` 热切 |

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
|   LsAccel.kext (1.1.14)         |   LsAudio.kext (1.0.4)          |
|   IOAccelerator 代理/遥测/限速  |   按需热插拔 + S3 恢复 DP 音频  |
+----------------+----------------+----------------+----------------+
| LsGopFB.kext   |         LsDRM.kext (1.3.51)                      |
| (1.2.21)       |  MMU/PT(64K) · DCC/CF · Ring0+Ring1(GCE 2D) · MSI2|
| VRR/HDR/HAU/S3 |  Clock Gating · Boost · Guilty VM · VPU并锁 · S3  |
+----------------+--------------------------------------------------+
|     Lisuan LX 7G100 创始版 Hardware (PCI 4c54:5006 & 4c54:5010)   |
+-------------------------------------------------------------------+
```

---

## 目录结构

| 目录 / 文件 | 说明 |
|---|---|
| `ls-drm/` | `LsDRM.kext` 内核渲染驱动、硬件原语校验（`verify_hw_primitives.c`）与离线回归（`test_render_core_offline.c`） |
| `ls-gopfb/` | `LsGopFB.kext`（含 `LsAmdGopFB` 单卡 WSAA 子类、DDM 显示/VRR/HDR10/HAU ELD 音频/热插拔/DPMS/硬 Flip） |
| `ls-audio/` | `LsAudio.kext`（独立原生 `IOAudioFamily` DP/HDMI 硬件音频驱动，直驱 PCI `4c54:5010`、零 Lilu/AppleALC） |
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
  - 本项目自研的 `ls-drm/`、`ls-gopfb/`、`ls-audio/`、`ls-accel/`、`ls-vk-bridge/`、`ls-gpu-monitor/` 源码在不违反上述第三方条款的前提下亦遵循本项目协议。
- 官方闭源用户态二进制（`libvulkan_gf.so`、`libSC.so`）**不包含在本仓库中**，请用户自行从砺算官方渠道下载并遵守砺算科技软件许可协议。

---

## 免责声明（Disclaimer）

1. **非官方社区项目**：本项目为个人技术研究与社区实验性质，与 **砺算科技（Lisuan Tech）** 及 **Apple Inc.** 无任何官方关联、背书或技术支持关系。相关商标与专利归各自权利人所有。
2. **无担保（AS-IS）**：本软件及文档按“现状（AS IS）”提供，不附带任何明示或默示的适销性、特定用途适用性或不侵权担保。
3. **内核与硬件风险**：本项目包含运行于 macOS 内核态（Ring 0）的第三方 `.kext` 驱动，可能导致系统崩溃（Kernel Panic）、黑屏无法启动、数据丢失或极端情况下的硬件异常。**请务必在非生产测试机上使用，并在操作前完整备份重要数据与 EFI 引导。**
4. **系统安全降级提示**：加载未签名内核扩展及第三方 Metal 驱动需要关闭 SIP 并配置 `amfi=0x80 amfi_get_out_of_my_way=0x1`，这会显著降低 macOS 的代码签名与库校验防护等级。请充分了解相关安全风险后自行决定是否使用，一切后果由使用者自行承担。

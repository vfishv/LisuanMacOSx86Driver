# Lisuan 7G100 macOS 15 驱动 — 待办与优化清单

> **最后更新**：2026-12-04 13:59  
> **当前分支 / 提交**：`main`（已冷启验通 `LsGopFB 1.2.3` + `LsAccel 1.1.8` 硬件 VSync 边沿翻页无撕裂与 `LsDRM 1.3.9` 跨进程零拷贝；磁盘最新构建 `LsDRM 1.3.10` + `NVMTLDriver 6749EB7D` 低延迟亚毫秒围栏 + O(1) 哈希 + 默认 `surfshare=1` + 默认导入缓存，待冷启验收）  
> **关联文档**：[Lisuan-路线图与进度总览.md](~/WorkBuddy/2026-11-05-06-55-24/Lisuan-路线图与进度总览.md) · [Lisuan-新路线-实测与审批索引.md](~/WorkBuddy/2026-11-05-06-55-24/Lisuan-新路线-实测与审批索引.md)

---

## 1. 当前基线快照

| 模块 | 当前已装机版本 | 当前磁盘最新构建 | 状态 |
|---|---|---|---|
| `LsDRM.kext` | **`1.3.9`** (`73A4E7C6`) | **`1.3.10`** (`82752FD0`) | 🔄 `1.3.10` 默认开启 `debug.lsdrm_surfshare=1`（保留 `-lssurfshareoff`）、三段自适应亚毫秒围栏等待（`debug.lsdrm_fastwait=1`，消除 `IOSleep(1)` 2.6–3.4 ms 尾部悬崖）、`umaps`/`syncs`/`shared_surfs` O(1) 哈希索引与 Ring0 栈缓冲（3 套离线测试全通，待冷启验收） |
| `LsGopFB.kext` | **`1.2.3`** (`602FB78D`) | **`1.2.3`** (`602FB78D`) | ✅ 已冷启验通！`Reg_Sr_2f.Epl0_Vsync_On_Flip=1`（`sr2f_boot=15`）、`LsGopFBWaitFlip`（`763` 次命中 `0` 超时）与 `Rback_Vcounter` 硬件锁相 VBL（双屏 `120.23 Hz`），快速拖动窗口锯齿彻底消除 |
| `LsAccel.kext` | **`1.1.8`** (`9260CAC4`) | **`1.1.8`** (`9260CAC4`) | ✅ 已冷启验通！双缓冲 `performTransaction()` Blit 前调用 `LsGopFBWaitFlip` 防覆写扫描槽，`LsAccelSurfPin` / `LsVkResource::free()` 精确零泄漏（`pins(4716) - unpins(4662) == shared_surfs(54)`） |
| `libvulkan_lisuan.dylib` | **`ED166216`** | **`ED166216`** | ✅ 已加载，导出 `ls_nvk_stage_import` / `ls_nvk_surface_dirty`，实现 `b_drmPrimeFDToHandle` + `b_lseek64` + 失败路径防重复 `close(imp.fd)` |
| `liblsvt_h264.dylib` | **`6CF38819`** | **`6CF38819`** | ✅ VC9000D 硬解（H.264 / HEVC / AV1）+ VC9000E 硬编（H.264 / HEVC，`ffmpeg` 1080p H.264 `4.73x` / HEVC `2.37x`）统一 VideoToolbox 插件，带 `LS_NO_VPU_ENC=1` 开关 |
| `NVMTLDriver.bundle` | **`76B45CD4`** | **`6749EB7D`** | 🔄 `6749EB7D` 对 `0x4c54` 默认开启 `NVMTL_SURF_IMPORT_CACHE`（实测 `1024×768` IOSurface 封装 `1.427 → 0.007 ms`，204× 加速，`[WS-5]` `1036.1 FPS`；保留 `=0` 覆盖，随 `LsDRM 1.3.10` 一并部署） |
| `LisuanMonitor.app` | **`1.0.1`** | **`1.0.1`** | ✅ 原生菜单栏 + 暗色仪表盘 + `--once` CLI + 金色 `7G` Dock 图标（`CFBundleVersion=2` + 启动显式设置图标） |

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
- [ ] **进一步压低 `WindowServer` 合成 CPU（已从 `79–91%` 降至 `~66%`，`CDE2734C` 纯用户态融合提交已就绪，后续可进一步做跨进程 VRAM 零拷贝）**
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
  - **60 FPS 帧率与低延迟冲刺（2026-12-04，`LsDRM 1.3.10` + `NVMTLDriver 6749EB7D`，已构建待冷启验收）**：
    - 基于实机微基准与 XNU 15.7.9 内核反汇编，一次性修复 4 项实测瓶颈：① `LsDRM` 开机默认 `debug.lsdrm_surfshare=1`（保留 `-lssurfshareoff` 与运行时开关）；② 三段自适应亚毫秒围栏等待（`debug.lsdrm_fastwait=1`，`clock_delay_until(+200 us)` 替代 1 ms `IOSleep(1)` 消除 `2.6–3.4 ms` 尾部毛刺）；③ `umaps`（16384 桶双键哈希 + 空闲链表）、`syncs[]` / `shared_surfs[]`（4096 桶 O(1) 哈希）与 Ring0 栈缓冲消除 `gLock` 线性扫描；④ `NVMTLDriver` 对 `0x4c54` 默认启用 `NVMTL_SURF_IMPORT_CACHE`（`1024×768` IOSurface 封装 `1.427 → 0.007 ms`，204× 加速）。安装脚本：[install-lsdrm-1.3.10-perf.sh](ls-drm/install-lsdrm-1.3.10-perf.sh)。
  - **负结果记录（2026-12-02）**：尝试跳过 `nvmtl_wit_record()` / `nvmtl_keep_verdict()` 虽通过 `--ws-preflight`，但导致 `WindowServer` 注销与重启登录卡死（已回滚）。证明 witness barrier 不可绕过。
- [ ] **整机 S3 睡眠 / 唤醒 + GPU Hang 软复位（`LsDRM 1.3.0` `0AE6F67A`：GPU 软复位已实机验通，S3 睡眠唤醒待测）**
  - 已移植并逐 MMIO 验证 `ls_gf_reset_hw`（`misc.dis:0x1240..0x15ab`，92 MMIO ops 一致）、修复 `ls_render_recover_gpu` 4 处 MMU bypass / MHB / Ring0 恢复参数（`da478fb`）、补齐 MCU 邮箱 `0x22e004==0` 防毛刺与缓存（`0e66d29`）。
  - **已实机验通**：`sudo sysctl -w debug.lsdrm_gpu_reset=1` 触发 `GPU soft-reset #1 complete (reason=sysctl)`，`debug.lsdrm_reset_count=1`，复位后桌面零卡死零花屏，`debug.lsdrm_zc_blits` 从 `7156` 平滑继续增至 `11097`。
  - **待测项**：整机 S3 睡眠 / 唤醒（`pmset sleepnow` 后核对 `debug.lsdrm_wake_count`）。
- [ ] **切换 Dell 显示器分辨率时出现闪烁（显示管线稳定性排查）**
  - 现象：在 Dell 显示器切换分辨率 / 缩放模式时画面闪烁（及偶发黑屏）。
  - 排查方向：检查 `LsGopFB` DDM 模式切换（`ddm_modeset` / `PLNS` / `Sw_Flip_En` / `DP` 链路重训练时序）与 `LsAccel` `displayModeWillChange` / `displayModeDidChange` / 双缓冲 Flip 偏移重置是否未先静音扫描或未等 vblank 对齐。
- [ ] **WebGL 渲染异常：`https://realskyrin.github.io/fps3ademo-saltline/` 画面基本呈白色**
  - 现象：浏览器打开该 WebGL 3D FPS Demo 时画面大面积呈纯白。
  - 排查方向：通过 `NVMTL_VERBOSE=1` / Chrome DevTools 抓取 ANGLE Metal 后端报错、SPIR-V 翻译告警（`libnvmtl_translate.dylib`）、depth/sRGB/blend/HDR tone-mapping 或 MSAA resolve / `clear` / float render-target 格式支持情况。
- [ ] **为 `https://github.com/vfishv/LisuanMacOSx86Driver` 接入 GitHub Actions 自动编译产物**
  - 可行性：**完全可行**。`LsDRM.kext` / `LsGopFB.kext` / `LsAccel.kext` / `libvulkan_lisuan.dylib` / `NVMTLDriver.bundle` / `liblsvt_h264.dylib` / `LisuanMonitor.app` 均仅依赖 Xcode macOS SDK（`-arch x86_64`，无需 KDK 即可在 GitHub `macos-15` runner 交叉编译）。
  - 需补齐的 CI 依赖：在 workflow 中拉取 `NullMoth/nvidia-macos-driver`（供 `LsAccel` 头文件与 `libnvmtl_translate.dylib` Rust 构建）、`brew install vulkan-headers`，打包并上传 Artifacts / GitHub Release（注意按许可协议不包含官方闭源 `libvulkan_gf.so` / `libSC.so` / `gf_drv_video.so`）。
- [ ] **DP / HDMI 音频输出（PCI `4c54:5010`）**
  - 目标：让 7G100 自带的 HDMI/DP 音频控制器在 macOS 音频输出设备中可用。

### P2 — 完备性与进阶打磨
- [ ] **白名单零排除（清理 `/Library/GPUBundles/nvmtl-allow.txt` 剩余 3 个排除项）**
  - `-SecurityAgent`：修复 `libnvmtl_translate.dylib` 对 SceneKit `SCNMTLMorphDeformer` compute stage-in 的翻译 `SIGFPE`；
  - `-VTDecoderXPCService` / `-WallpaperVideoExtension`：优化 101 KB `VTMTSComputeFunction` 首次 SPIR-V 编译耗时（当前 6.2s）及磁盘缓存复用。
- [ ] **双屏 4K@60Hz HiDPI / 10-bit HDR (`RGhA`) / 高刷新率（120Hz+）长期验收**
- [x] **硬件视频解码（VideoToolbox / 7G100 VC9000D — H.264 + HEVC 8/10-bit + AV1 8/10-bit 全线真卡 bit-exact 验通！）**：
  - `LsDRM 1.3.6` VCMD 引擎 + `ls-vpu` 统一 `liblsvt_h264.dylib`（共享 `gf_drv_video.so` + `IOAccelLsDRMClient` 单例）+ `NVMTLDriver.bundle` 自动注册；
  - 实测 H.264 1080p `149.3 FPS`、HEVC 8/10-bit `228.9/176.9 FPS`（4K Main10 `40.5 FPS`）、AV1 8/10-bit `290.7/185.9 FPS`（4K 10-bit `48.7 FPS`），已修复 Chrome AV1 动态分辨率切换死锁，全线 `max_diff=0`。
- [x] **硬件视频编码（VideoToolbox / 7G100 VC9000E — H.264 & HEVC 全线验通并打包进 `liblsvt_h264.dylib`！）**：
  - **Phase 1–3**：纯用户态镜像 `reg_virt_addr + 0x800` + 拦截 `open("/dev/dri/*")` 解锁 VC9000E VA-API；实现 `ls-vpu/ls_va_enc.{h,c}` + `ls_vt_enc.{h,c}` + `cm_spi.h` `VTVideoEncoder` SPI，支持 H.264 (`avc1`) 与 HEVC (`hvc1`) 硬件编码（NV12 & BGRA 录屏输入）；实测 `UsingHardwareAcceleratedVideoEncoder=TRUE`，H.264 720p BGRA `135.0 FPS`、HEVC 1080p NV12 `92.9 FPS`、HEVC 720p BGRA `146.9 FPS` 全链路编解码闭环零错误（官方 `gf_drv_video.so` AV1 编码为 5–7B 空 stub）。
  - **Phase 4**：已打包进 `ls-vpu/liblsvt_h264.dylib`（UUID `D86FB498`），`LsVTH264_Register()` 自动经 `dlsym(RTLD_SELF)` 注册 H.264 + HEVC 编码器（带 `LS_NO_VPU_ENC=1` 一键回退开关，不改 `NVMTLDriver.bundle`、不碰 `WindowServer`）。
- [ ] **全栈内核日志静默**：为 `LsAccel` 与 `LsDRM` 补齐 `-lsverbose` 启动开关，日常运行零多余内核日志。
- [ ] **超频模式开关（Boost Mode：1836 → 1998 MHz，+10.8% 算力）**：待从 Windows 拷取砺算内核驱动 `.sys`（`DriverStore\FileRepository\ls_universial64.inf_*\*.sys`）反汇编提取 `util_set_boost_status` / `util_get_boost_status` 对应的 MCU 邮箱命令号后，接入 `LsDRM` 与 `LisuanMonitor.app`（并在 boost 态自动标注功耗字段异常防误读；参考 [砺算G100-超频模式实测.md](~/Downloads/Lisuan/LisuanBench/砺算G100-超频模式实测.md)）。

---

## 4. 常用验收命令速查

```bash
# 核对已加载 kext 版本与 UUID
kmutil showloaded --list-only | grep -E 'LsDRM|LsAccel|LsGopFB'

# 查看硬件呈现与实时 GPU 利用率计数器
sysctl debug.lsaccel_frames_ok debug.lsaccel_hwblits debug.lsaccel_flips debug.lsaccel_gpu_util

# 查看 LsDRM 1.2.7 资源池实时水位
sysctl debug.lsdrm_bos debug.lsdrm_vms debug.lsdrm_pt_l2 debug.lsdrm_pt_free \
       debug.lsdrm_vram_mb debug.lsdrm_invis_mb debug.lsdrm_invis_spans debug.lsdrm_umaps

# 运行 Metal 3 合成回归测试
~/WorkBuddy/2026-11-05-06-55-24/ls-metal-plugin/stage2_metal_test --ws-preflight
```

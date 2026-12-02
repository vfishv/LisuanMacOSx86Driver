# Lisuan 7G100 macOS 15 驱动 — 待办与优化清单

> **最后更新**：2026-12-02 16:46  
> **当前分支 / 提交**：`main`（`LsDRM 1.3.6` + `LsGopFB 1.2.2` + `LsAccel 1.1.4` + VC9000D 全通 + VC9000E Phase 1 跑通）  
> **关联文档**：[Lisuan-路线图与进度总览.md](~/WorkBuddy/2026-11-05-06-55-24/Lisuan-路线图与进度总览.md) · [Lisuan-新路线-实测与审批索引.md](~/WorkBuddy/2026-11-05-06-55-24/Lisuan-新路线-实测与审批索引.md)

---

## 1. 当前基线快照

| 模块 | 当前已装机版本 | 当前磁盘最新构建 | 状态 |
|---|---|---|---|
| `LsDRM.kext` | **`1.3.6`** (`EA55941D`) | **`1.3.6`** (`EA55941D`) | ✅ GPU 软复位 + MCU 邮箱传感器 + VC9000D/VC9000E VCMD；`1.3.6` 将 Blit 超时放宽至 2000ms 并在软复位后自动恢复 VPU VCMD |
| `LsGopFB.kext` | **`1.2.2`** (`C3F4910B`) | **`1.2.2`** (`C3F4910B`) | ✅ 单卡双屏 `LsAmdGopFB` + 每头 256×30-bit 硬件 CRTC Gamma LUT 已冷启加载 |
| `LsAccel.kext` | `1.1.4` (`CC990149`) | `1.1.4` (`CC990149`) | ✅ 沙箱代理 + 100% 硬件 DMA Blit/Flip 已验通 |
| `libvulkan_lisuan.dylib` | **`9FCD87EA`** | **`9FCD87EA`** | ✅ 全进程优先 `IOAccelLsDRMClient`，退出/注销 100% 零泄漏已实证 |
| `liblsvt_h264.dylib` | **`5452F39E`** | **`5452F39E`** | ✅ H.264 + HEVC 8/10-bit + AV1 8/10-bit（含 4K 10-bit 与 Chrome 动态切分辨率修复）VideoToolbox 硬解全通 |
| `NVMTLDriver.bundle` | **`653C329D`** | **`653C329D`** | ✅ `-O2` + 32 槽 `VkFence` 池 + 零拷贝扫描发布 + 自动注册 H.264/HEVC/AV1 VideoToolbox 硬解器 |
| `LisuanMonitor.app` | **`1.0.0`** | **`1.0.0`** | ✅ 原生菜单栏 + 暗色仪表盘 + `--once` CLI 已实测全传感器正常 |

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
- [ ] **进一步压低 `WindowServer` 合成 CPU（热点已定位：`nvmtl_keep_verdict` 38% + `surface-in/out` 47%）**
  - **负结果记录（2026-12-02）**：尝试在 7G100 上跳过 `nvmtl_wit_record()` / `nvmtl_keep_verdict()` 虽通过 `stage2_metal_test --ws-preflight`，但导致 `WindowServer` 注销与重启登录卡死（已回滚至 `653C329D`）。证明 7G100 上 `vkWaitForFences` 返回早于管线完全排空，witness barrier 不可绕过；后续应改为将 `nvmtl_keep_verdict` 的 `sched_yield()` 忙等替换为短暂休眠，或排查 `vkWaitForFences` 提前返回根因。
- [ ] **整机 S3 睡眠 / 唤醒 + GPU Hang 软复位（`LsDRM 1.3.0` `0AE6F67A`：GPU 软复位已实机验通，S3 睡眠唤醒待测）**
  - 已移植并逐 MMIO 验证 `ls_gf_reset_hw`（`misc.dis:0x1240..0x15ab`，92 MMIO ops 一致）、修复 `ls_render_recover_gpu` 4 处 MMU bypass / MHB / Ring0 恢复参数（`da478fb`）、补齐 MCU 邮箱 `0x22e004==0` 防毛刺与缓存（`0e66d29`）。
  - **已实机验通**：`sudo sysctl -w debug.lsdrm_gpu_reset=1` 触发 `GPU soft-reset #1 complete (reason=sysctl)`，`debug.lsdrm_reset_count=1`，复位后桌面零卡死零花屏，`debug.lsdrm_zc_blits` 从 `7156` 平滑继续增至 `11097`。
  - **待测项**：整机 S3 睡眠 / 唤醒（`pmset sleepnow` 后核对 `debug.lsdrm_wake_count`）。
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
- [ ] **硬件视频编码（VideoToolbox / 7G100 VC9000E — Phase 1–3 已全线验通，剩 Phase 4 打包部署）**：
  - **Phase 1（已完成）**：纯用户态镜像 `reg_virt_addr + 0x800` 寄存器布局 + 拦截 `open("/dev/dri/*")` 解锁 VC9000E VA-API（H.264 Baseline/Main/High、HEVC Main/Main10）；`ls-vpu/test_enc_h264` 实测 **640×360 `268.3 FPS`**、**1080p `127.1 FPS`**，VC9000D 回环解码 `30/30` 通过。
  - **Phase 2 & 3（已完成）**：实现 `ls-vpu/ls_vt_enc.{h,c}` 与 `cm_spi.h` `VTVideoEncoder` SPI，支持 **H.264 (`avc1`)** 与 **HEVC (`hvc1`)** 硬件编码（NV12 & BGRA 录屏输入）；`ls-vpu/test_vt_enc` 实测 4 组全通（`UsingHardwareAcceleratedVideoEncoder=TRUE`）：H.264 1080p NV12 `30/30`、720p BGRA `20/20` (`94.4 FPS`)；HEVC 1080p NV12 `30/30` (`79.2 FPS`)、720p BGRA `20/20` (`92.8 FPS`)，全部实时 `VTDecompressionSession` 闭环零错误。另核实 `gf_drv_video.so` 中 `hantro_encoder_av1_*` 为 5–7B 空 stub，7G100 官方驱动未开放 AV1 编码。
  - **Phase 4（待做）**：集成进 `liblsvt_h264.dylib`（带 `LS_NO_VPU_ENC=1` 开关，不动 `NVMTLDriver.bundle`）并实测 `ffmpeg -c:v h264_videotoolbox` / `hevc_videotoolbox` / 录屏。
- [ ] **全栈内核日志静默**：为 `LsAccel` 与 `LsDRM` 补齐 `-lsverbose` 启动开关，日常运行零多余内核日志。
- [ ] **超频模式开关（Boost Mode：1836 → 1998 MHz，+10.8% 算力）**：待从 Windows 拷取砺算内核驱动 `.sys`（`DriverStore\FileRepository\ls_universial64.inf_*\*.sys`）反汇编提取 `util_set_boost_status` / `util_get_boost_status` 对应的 MCU 邮箱命令号后，接入 `LsDRM` 与 `LisuanMonitor.app`（并在 boost 态自动标注功耗字段异常防误读；参考 [砺算G100-超频模式实测.md](~/Downloads/Lisuan/LisuanBench/砺算G100-超频模式实测.md)）。

---

## 4. 常用验收命令速查

```bash
# 核对已加载 kext 版本与 UUID
kmutil showloaded --list-only | grep -E 'LsDRM|LsAccel|LsGopFB'

# 查看硬件呈现计数器
sysctl debug.lsaccel_frames_ok debug.lsaccel_hwblits debug.lsaccel_flips

# 查看 LsDRM 1.2.7 资源池实时水位
sysctl debug.lsdrm_bos debug.lsdrm_vms debug.lsdrm_pt_l2 debug.lsdrm_pt_free \
       debug.lsdrm_vram_mb debug.lsdrm_invis_mb debug.lsdrm_invis_spans debug.lsdrm_umaps

# 运行 Metal 3 合成回归测试
~/WorkBuddy/2026-11-05-06-55-24/ls-metal-plugin/stage2_metal_test --ws-preflight
```

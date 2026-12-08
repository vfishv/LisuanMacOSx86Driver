# Lisuan LX 7G100 — macOS 26 (Tahoe) 优化与待办清单

> **创建日期**：2026-12-08  
> **实机验证环境**：**macOS 26.5.2 Tahoe**（Build `25F84`，Darwin `25.5.0`，`xnu-12377.121.10~1/RELEASE_X86_64`）· **Xcode 26.3 (`17C529`)** · **`MacOSX26.2.sdk`** · **`KDK_26.5.2_25F84.kdk`**  
> **基准提交**：`c1306a1`（`main`）  
> **关联文档**：[Lisuan-待办与优化清单.md](Lisuan-待办与优化清单.md) · [README.md](README.md) · [how2Build.md](how2Build.md)

---

## 1. 当前 macOS 26.5.2（`25F84`）已验通基线快照

### 1.1 内核 ABI 与 AuxKC 兼容核查（已通过 ✅）
- **`KDK_26.5.2_25F84.kdk` 离线反汇编核对**：
  - `ls-accel/lsaccel.cpp:265-273` 引用的 6 个 `IOAcceleratorFamily2`（`487.4.3`）/ `IOSurface`（`393.5.7`）私有 C++ 符号 **6/6 全部存在且签名一致**；
  - `lsFamLock` / `lsFamUnlock`（`ls-accel/lsaccel.cpp:1716-1736`）硬编码的 `IOGraphicsAccelerator2` 锁偏移 **`+0x88`（`IOLock *`）** 与 **`+0x90`（waiter count）** 逐指令吻合；
  - 全部 15 个 `IOAcceleratorFamily2` 父类 `OSMetaClass` 实例大小与 `LsAccel.kext` 100% 兼容，4 个 kext 经 `kmutil libraries` 校验 **0 缺失符号**。
- **macOS 26 `kmutil` 重建 AuxKC 专属适配（已合入 `64a4e12` / `c1306a1`）**：
  - `ls-drm/install-kexts.sh` 与 `tools/release-install.sh` 对 `Darwin >= 25` 自动追加 `--elide-identifier com.apple.driver.AppleCentauriManager --elide-identifier com.apple.driver.AppleSunrise`，避免被 KDK/系统中 Apple Silicon 遗留 kext 阻断 AuxKC 联编；
  - `.github/workflows/release.yml` 与 `tools/ci-build-release.sh` 已升级为 `macos-15` + `macos-26` 双 Runner 矩阵分别构建并合并发布。

### 1.2 实机冷启动与回归验收结果（一次点亮，零故障 ✅）

| 组件 / 验收项 | 版本 / UUID / 实测数据 | 状态 |
|---|---|---|
| `LsDRM.kext` | `1.3.51` (`C9813140-269C-301D-933D-8476B97E4E69`) | ✅ 加载正常 |
| `LsAccel.kext` | `1.1.14` (`99E871A6-0065-31F2-8447-797DF343E1C9`) | ✅ 加载正常 |
| `LsGopFB.kext` | `1.2.21` (`F2DB2657-62F7-3DA9-9840-6BF3E009BC7A`) | ✅ 加载正常 |
| `LsAudio.kext` | `1.0.4` (`C3F83F72-BA84-392C-B2FB-3774478536C4`) | ✅ 加载正常 |
| 显卡与双屏显示 | `Lisuan 7G100` (`4c54:5006` · 12 GB · **`Metal Support: Metal 4`**)，`DELL U2725QE`（4K 30-Bit `ARGB2101010` 主屏）+ `HD270 DP`（2K 副屏）一次点亮 | ✅ 通过 |
| DP 原生硬件音频 | `DELL U2725QE` + `HD270 DP`（`Lisuan Tech` · 48 kHz · DisplayPort）双路自动上线 | ✅ 通过 |
| Metal / WS 预检 | `stage2_metal_test --ws-preflight` **9/9 ALL PASS (`failures=0`)**，`[WS-5]` **`1957.9 FPS`** | ✅ 通过 |
| VPU 硬件解码（VC9000D） | H.264 720p (`285.3 FPS`) · HEVC Main10 720p (`203.9 FPS`) · AV1 8-bit (`685.4 FPS`)，vs FFmpeg 软解 **Y/UV `max_diff=0`** | ✅ 通过 |
| VPU 硬件编解码闭环（VC9000E+D） | `test_vt_enc` **10/10 ALL PASS**（H.264 / HEVC Main / HEVC Main10 720p/1080p/4K / `l10r` / BGRA，Y-PSNR `58.27–60.74 dB`） | ✅ 通过 |
| 内核健康计数器 | `vpu_dec_jobs=270` · `vpu_enc_jobs=225` · **`vpu_err_resets=0`** · **`mhb_pf=0`** · **`mhb_cl_ill=0`** · **`reset_count=0`** · `msi_vecs=2` · `pub_cache_hits=6129/6143 (99.77%)` | ✅ 零错误 |

---

## 2. P0 — macOS 26 兼容性补齐与全场景基线验收

- [x] **补齐 Xcode 26 SDK 编译告警暴露的 7 项 macOS 26.0–26.4 新协议属性（纯用户态，防 `unrecognized selector` 闪退，`NVMTLDriver 3C9D90D6` 已三 SDK 零告警编译并真机验通！）**
  - **根因与修复**：原 `NVMTLDevice.m:928` 与 `NVMTLObjects.m:1042,3317,6054,6078` 漏写双下划线（误用 `MAC_OS_X_VERSION_MAX_ALLOWED` 且仅写无方法体的 `@dynamic`），真机实测旧版调用 `device.supportsPlacementSparse` 直接触发 `NSInvalidArgumentException: unrecognized selector`（`exit 134`）。
  - **实现（Sequoia 15.x 零影响）**：统一改为 `#if defined(__MAC_OS_X_VERSION_MAX_ALLOWED) && __MAC_OS_X_VERSION_MAX_ALLOWED >= 260000` 保护并补齐安全方法体：`NVMTLDevice.supportsPlacementSparse -> NO`、`NVMTLBuffer.sparseBufferTier -> MTLBufferSparseTierNone`、`NVMTLDepthStencilState.gpuResourceID -> {0}`、`NVMTLRenderPipelineState` / `NVMTLComputePipelineState` 的 `reflection -> nil` 与 `allocatedSize -> 0`（`MTLAllocation` 为 macOS 15.0 协议，15/26 通用）。
  - **验收**：`MacOSX15.4.sdk`、`MacOSX26.2.sdk`、`MacOSX26.5.sdk` **三 SDK 均 0 告警 0 错误**；热装 `NVMTLDriver`（UUID `3C9D90D6-5F15-302F-8105-EB5A0165DE72`）后 7 项协议属性实机 **`ALL 7 PASS (failures=0)`**，`stage2_metal_test --ws-preflight` **9/9 ALL PASS (`[WS-5] 3205.5 FPS`)**。

- [ ] **完成 macOS 26.5.2 剩余 3 项真机全场景验收（高优先级）**
  1. **4K@120Hz + DP VRR（48–120Hz）+ HDR10**：当前 `DELL U2725QE` 刚开机为 `60.00Hz`，在系统设置切换 120Hz / 可变刷新率与 HDR，确认 Tahoe 下 `LsGopFB 1.2.21` 零黑屏、零闪烁且 `debug.lsgopfb_hdr_active` / VRR 正常。
  2. **macOS 26.5.2 真实 S3 睡眠 / 唤醒**：验证 `LsDRM 1.3.51`（默认 `debug.lsdrm_s3_pageable=1`）+ `LsGopFB 1.2.21` + `LsAudio 1.0.4` 在 26.5.2 下 ReBAR 恢复、VRAM 写回、双屏亮屏与 DP 音频恢复同样零花屏、`mhb_pf=0`、`reset_count=0`。
  3. **纯单卡 7G100（拔掉备用 AMD RX 6600）冷启动验收**：确认 macOS 26.5.2 单卡开机进桌面、`WindowServer` 硬件合成、重启/注销全程无黑屏卡死。

- [ ] **排查并静默 CLI / 进程 stderr 中的 `fopen: No such file or directory` 杂音**
  - **现象**：在 macOS 26.5.2 上运行 `LisuanMonitor --once`、`stage2_metal_test`、`test_vt_enc`、`test_vt_h264` 等加载 7G100 驱动的进程时，stderr 均会打印一行 `fopen: No such file or directory`。
  - **排查方向**：定位触发 `perror("fopen")` 的调用栈（大概率来自 `libvulkan_gf.so` / `gf_drv_video.so` 启动读取 Linux `/etc/...` 或配置文件经 `ls-vk-bridge/lnxlibc.c` 透传），确认无功能影响后做定向静默或路径映射。

- [ ] **首跑 GitHub Actions 双系统矩阵构建验收**
  - 在推送 `c1306a1` 后，手动触发 `.github/workflows/release.yml`（先不勾 `publish_release`），确认 `macos-15` 与 `macos-26` 两个 Runner 均能绿灯产出独立压缩包及 `BUILD_MANIFEST`。

---

## 3. P1 — Metal 4 深度性能优化与特性补全

> **现状诊断**：[ls-metal-plugin/src/NVMTLMetal4.m](ls-metal-plugin/src/NVMTLMetal4.m)（899 行）目前是包在 Metal 3 对象外的**薄兼容适配层**（`MTLGPUFamilyMetal4 = YES` 默认开启，支持 `NVMTL_METAL4=0` 急停）。它已能让 Metal 4 基础程序跑起来，但尚未释放 Metal 4 的性能红利，且包含多处未实现缺口。

- [ ] **Metal 4 热路径优化 A：消除 `NVMTL4ArgumentTable` 整表重推与全局锁查表**
  - **源码瓶颈**：
    - `nvmtl_m4_push_table()`（`NVMTLMetal4.m:209-266`）每次只要改了 1 个槽位（`_ver++`），就会重扫全部 buffer/texture/sampler 槽位并走 ObjC 消息转发到 Metal 3 编码器；
    - `nvmtl_m4_resolve()`（`NVMTLMetal4.m:114-129`）对每个 `MTLGPUAddress` 都要获取全局 `os_unfair_lock`（`nvmtl_m4_lock`）并在 `NSMutableArray<NVMTL4Range *>`（含 ARC retain/release）里做二分搜索反查 `id<MTLBuffer>`，多线程高 Draw-Call 下锁竞争显著。
  - **优化方案**（纯用户态，免重启，可分步 A/B）：
    1. 为 `NVMTL4ArgumentTable` 增加按类型/槽位的 `dirty` bitmask，仅推送实际改动的槽位，跳过未变槽位；
    2. 将 `nvmtl_m4_ranges` 替换为读多写少的无 ARC C 结构体表（或按地址高位分片 / 线程本地 16 槽最近命中缓存），大幅降低 `nvmtl_m4_lock` 争用；
    3. 结合 7G100 已启用的 `VK_KHR_buffer_device_address`（`nvmtl_vk.c:1305`）与 Metal 3 已落地的 Wave 4 连续 `buf_addr` 影子地址表，为纯 GPU 地址槽位提供直写快路径。

- [ ] **Metal 4 热路径优化 B：打破单条隐藏串行队列、消除空 CB 提交并复用 `MTL4CommandAllocator`**
  - **源码瓶颈**：
    - `nvmtl_m4_hidden_queue()`（`NVMTLMetal4.m:270-275`）让进程内所有 `MTL4CommandQueue` 挤在唯一一条隐藏串行 Metal 3 队列上；
    - `signalEvent:value:`、`waitForEvent:value:`、`signalDrawable:`（`NVMTLMetal4.m:613-625`）每次调用都要额外创建并提交一整个空的 Metal 3 `MTLCommandBuffer`，增加 `vkQueueSubmit` 和 Ring0 内核提交开销；
    - `NVMTL4Allocator`（`NVMTLMetal4.m:154-160`）的 `-reset` 为空操作，每次 `beginCommandBufferWithAllocator:` 都会重建底层 Metal 3 CommandBuffer；
    - `NVMTL4ComputeEncoder`（`NVMTLMetal4.m:333-349`）在 Compute 与 Blit 交替调用时每次都销毁/重建底层 Metal 3 编码器。
  - **优化方案**：
    1. 将队列级 `waitForEvent:` 暂存并合并到下一次真实 `commit:` 的头部等待信号量，将 `signalEvent:` 合并到前一次提交或批处理，省掉空 CB 提交；
    2. 让 `NVMTL4Allocator` 绑定可复用的 `VkCommandPool` / 预分配编码状态块，在 `-reset` 时批量复位；
    3. 配合下文「用户态 Ring1 GCE 独立拷贝环（`QF[1]`）」，将 Metal 4 统一 Compute/Blit 编码器中的纯拷贝操作下沉到独立传输队列，与 3D/Compute 硬件并行。

- [ ] **Metal 4 特性补全 C：接入 7G100 硬件光追（`buildAccelerationStructure:`）与光追端到端回归**
  - **依据**：7G100 官方 `libvulkan_gf.so` 实机已完整暴露 `VK_KHR_acceleration_structure` + `VK_KHR_ray_query` + `VK_KHR_ray_tracing_pipeline` + `VK_KHR_deferred_host_operations`，`NVMTLDriver` Metal 3 侧也已接线 `g_rt`；但 Metal 4 统一编码器的 `buildAccelerationStructure:descriptor:scratchBuffer:` 目前为空日志（`NVMTLMetal4.m:392`）。
  - **方案**：① 先在 macOS 26.5.2 上做一次 Metal 3 硬件光追（BLAS/TLAS 构建 + Ray Query）端到端功能与稳定性回归；② 将 `NVMTL4ComputeEncoder` 的光追加速结构构建/拷贝/压缩方法转发至已验通的 Metal 3 加速结构编码器。

- [ ] **Metal 4 特性补全 D：`Suspending / Resuming` Render Encoder、`MTL4Archive` 与原生 MetalFX 验证**
  - **多线程渲染 Pass**：评估并修补 `NVMTL4CommandBuffer` 对 `MTL4RenderEncoderOptionSuspending | MTL4RenderEncoderOptionResuming` 的处理（`NVMTLMetal4.m:528-531`），防止多线程并行录制同一 RenderPass 时误触发多次 `loadAction=Clear`。
  - **Metal 4 实机自研测试集**：新增 `ls-metal-plugin/test_metal4.m`（覆盖 `MTL4CommandQueue`、`MTL4CommandAllocator`、`MTL4CommandBuffer`、`MTL4ArgumentTable`、`MTL4Compiler`、`MTL4CounterHeap`、Render + Compute + Blit 混合编码及多线程录制），作为 macOS 26 专用回归门禁。
  - **Apple 原生 MetalFX（纯 Metal Compute 路径）实机验证**：测试 macOS 26.5.2 下 `MTLFXSpatialScaler` 与 `MTLFXTemporalScaler`（非 NVIDIA NGX DLSS 路径）在 7G100 上能否直接零错跑通并测出性能。

---

## 4. P1 — macOS 26 Tahoe「Liquid Glass」桌面合成专项优化

- [x] **Tahoe 液态玻璃（Liquid Glass）`WindowServer` 实机零拷贝审计与热点定位（2026-12-08 实测完成！）**
  - **好消息（大表面零拷贝 100% 命中，无 CPU 回读退化）**：
    - 12 秒哨兵报告（`/tmp/nvmtl_ws_diag` → `/tmp/nvmtl_ws_fused_report.txt`）：`vramOn_skip = 1,226`、`scanout_ok = 99`，仅有 3 次 `< 256 KiB` 小表面（`38×30`、`320×60`，合计 `0.1 MB` / `0.4 ms`）走 CPU 回读；
    - 5.02 秒实机差分：`zc_blits = +164/164 (100%)`（`zc_blits_tiled = +161` = `98.2%`），`pageoffs = +0`，`pub_cache_misses = 0`、`pub_cache_invs = 0`。Tahoe 的 4K/2K 液态玻璃中间 `DisplaySurface` 全部命中 `NVMTL_WS_RT_SHARE` 2D Tiled 共享显存。
  - **揪出的 Tahoe 头号真瓶颈（`WindowServer` CPU `54–65%` / RSS `1.56–2.38 GB` 的根因）**：
    - 在仅 `32.6 FPS`、整卡 GPU 利用率仅 `20%`（`WindowServer` GPU `65.7 ms/s`、`Android Studio` `101.0 ms/s`）的常规桌面下：
      - `debug.lsdrm_cf_allocs` / `cf_clears` 飙升 **`+186.1 ~ 192 次/秒`**（开机 ~30 分钟累计 **`394,778` 次**，活跃仅 `2,190` 个，净变化几乎为 0）；
      - `debug.lsdrm_gce_blits` = **`+218.8/s`**（其中 **85%** 耗在 CF `auto_clear`，扫描输出本身仅占 `32.6/s`）；
      - `debug.lsdrm_irq_phb` = **`+4,328.2/s`**，`debug.lsdrm_syncobj_waits` = **`+1,369.8/s`**，`debug.lsdrm_sched_throttles` = **`+40.4/s`**；
    - `debug.lsdrm_cf_probe` 实时 `CF_TRACE` **8/8 全部来自 `pid=223 (WindowServer)`**：`64 KiB`（×4）、`1.375–1.625 MiB`（×3）、`15.75 MiB`（×1）——正是 Tahoe Liquid Glass 每帧新建并立刻销毁约 **5.7 个**毛玻璃/高斯模糊/Backdrop 私有瞬态 `MTLTexture`。
    - **源码定位**：`NVMTLDevice.m:1530-1577`（`newTextureWithDescriptor:`）无任何纹理回收池，导致每个 1 帧即毁的瞬态纹理都要穿透走完整条 `vkCreateImage` + `vkAllocateMemory` + `LS_GF_GEM_CREATE`（`ls_render_core.c:2506-2524` 分配 VRAM/64K PTE/CF 槽 + Ring1 `auto_clear`）+ **`lsdrm.cpp:2245-2255` ioctl 返回前同步等死 `cfFence`**，帧末再整套销毁重来。
  - **附带发现**：`/Library/GPUBundles/nvmtl/{aircache,spvcache}` 当前为 `0 B`（未跑 `prewarm_vt_cache` 预热），`WindowServer` / `HydraRenderingService` 各自落盘到 `/private/var/folders/.../nvmtl/spvcache`，但严格只读沙箱进程（`VTDecoderXPCService` / `WallpaperVideoExtension`）共享回退为空。

- [ ] **Tahoe 头号落地优化：`NVMTLDriver` 私有瞬态 `MTLTexture` 回收池（纯用户态，免重启！）**
  - **目标**：消除 Tahoe Liquid Glass 每秒 `+186` 次的瞬态私有纹理创建/销毁风暴与内核 `LS_GF_GEM_CREATE` 同步 `cfFence` 等待。
  - **方案**：参照 `NVMTLHeap` 已验通的 `nvmtl_heap_unpark` 与 `g_up_pool`，在 `NVMTLDevice.m` 的 `newTextureWithDescriptor:` + `NVMTLTexture dealloc` 路径中为私有非-IOSurface 2D 普通纹理（无外部内存别名、单层/常见尺寸、可先门控或全进程开启，提供 `NVMTL_NO_TEX_POOL=1` 一键回退）增加按 `(w, h, vkf, bpp, a8, mips, wantStex, type, layers)` 精确匹配的 LRU 回收池（如 64 槽 / 128 MiB 上限，仅在 GPU 围栏退休后复用并重置 `layout = UNDEFINED`）。
  - **预期判据**：实机 A/B 对比 5 秒差分，`cf_allocs/s`（`+186/s`）与 `gce_blits/s`（`+218/s`）大幅回落，`WindowServer` CPU 显著下降，`--ws-preflight` 9/9 PASS，无残影/花屏。

- [ ] **补跑 `prewarm_vt_cache` 预热 `/Library/GPUBundles/nvmtl/{aircache,spvcache}`**
  - 编译并运行 `ls-metal-plugin/prewarm_vt_cache.m`，填充系统共享只读着色器缓存，消除严格只读沙箱进程冷启重复翻译。
  - （可选）执行一次 `sudo sample WindowServer 5 -file /tmp/ws-tahoe-sample.txt`，量化 `WindowServer` 54–65% CPU 中 `LS_GF_GEM_CREATE` / `vkCreateImage` 与其他热点的精确占比。

---

## 5. P2 — 跨 macOS 15 / 26 通用硬件引擎深度挖掘

> 以下项目继承自 [Lisuan-待办与优化清单.md](Lisuan-待办与优化清单.md#L249-L269)，在 macOS 26.5.2（Metal 4 + Tahoe）下收益更大，按价值排序推进：

- [ ] **用户态 Ring1 GCE 独立硬件拷贝环（`QF[1]`，`VK_QUEUE_TRANSFER_BIT`）**
  - 内核 `LsDRM` 在 `LS_GF_CS` 尊重用户态 `ctx->rb_index == RB_INDEX_GCE (1)` 并跨 Ring0/Ring1 维护 syncobj fence；`NVMTLDriver` 启用独立 `QF[1]` 承接大纹理异步上传与 Metal 3/4 Blit，实现 3D 渲染与数据搬运真正硬件并行。
- [ ] **MMU 稀疏显存（`LS_GF_UPDATE_GPUVA`）+ 显存满载自动换出（Ring1 GCE Eviction）**
  - 补实 `ls_render_core.c:2983` 中空桩的 `LS_GF_UPDATE_GPUVA` 动态 L2 PTE 绑定/解绑，同步解锁 Metal 3 `MTLSparseTexture`、Metal 4 队列级 `updateTextureMappings` / `updateBufferMappings`（`NVMTLMetal4.m:631-634`）以及 macOS 26.4 Placement Sparse；
  - 接入 Ring1 GCE 冷 BO 自动换出至系统内存，防止大型 3D / 剪辑 / 本地 AI 超出 11.31 GiB Invisible VRAM 后直接 `-ENOMEM` 闪退。
- [ ] **VPU ↔ GPU 零拷贝直通、VPU 真 MSI 中断唤醒与第 3 条硬件环 VEM（`RB_INDEX_VEM = 2`）**
  - 评估在 Vector 1 解除 VPU IRQ（`0x3c000000`）屏蔽并做风暴防护，替代 200 µs 轮询压低多路视频并发 CPU 开销；
  - 探索用 GPU Compute 或第 3 条环 VEM（硬件缩放 + YUV↔RGB CSC）消除 4K10 解码（`1.64 ms/f` CPU 拷贝）与 4K BGRA 录屏（`0.89 ms/f` CPU 转换）的 CPU/PCIe 瓶颈。
- [ ] **显示管线既有细项收口**（同 macOS 15 待办）：
  - 切换 Dell 显示器分辨率/缩放时的闪烁排查；
  - `zerocopy=1` 偶发轻微闪烁与重度 WebGL / Safari 视频横线撕裂定位。

---

## 6. 明确不建议主线推进 / 硬件与闭源 UMD 边界

以下特性已通过实机寄存器、反汇编与源码核实受限于 7G100 零售硅片或闭源 UMD，**不作为主线优化目标**：

- **Metal 4 Machine Learning（`MTL4MachineLearningCommandEncoder` / `MTLTensor`）**：7G100 `libvulkan_gf.so` 无 Cooperative Matrix / Tensor 核心扩展，`NVMTLMetal4.m:532,768` 为空实现，强行软模拟无实用价值。
- **Metal 4 Mesh Shader**：实机确认 `libvulkan_gf.so` 未暴露 `VK_EXT_mesh_shader` 与 `VK_KHR_fragment_shading_rate`。
- **NVIDIA NGX MetalFX DLSS / 帧生成**：`ls-metal-plugin/src/NVMTLMetalFXDLSS.m` 仅面向 NVIDIA NGX，7G100 不适用（应优先验证上文 Apple 原生 MetalFX Compute 路径）。
- **VP8 / VP9 硬件解码 & AV1 硬件编码**：实机 VC9000D 寄存器与 `gf_drv_video.so` 反汇编已证实硬件/UMD 均不支持，当前 `H.264 + HEVC (8/10-bit) + AV1` 解码与 `H.264 + HEVC (8/10-bit Main10)` 编码已覆盖全部硬件能力。
- **跨进程 `IOSurface` 2D Tiled + DCC（阶段 2B）**：已在 [Lisuan-待办与优化清单.md](Lisuan-待办与优化清单.md#L286-L294) 完成安全审计归档，存在 `libvulkan_gf.so` `__assert_fail` 杀 `WindowServer` 与静默花屏风险，主线不启用。

---

## 7. macOS 26.5.2 专属验收与诊断命令速查

```bash
# 1) 核对 KDK 与 4 份 kext 加载版本/UUID
ls -la /Library/Developer/KDKs/
kmutil showloaded --list-only | grep -E 'LsDRM|LsAccel|LsGopFB|LsAudio'

# 2) 核对显卡（确认 Metal 4）、双屏刷新率/色深与 DP 音频
system_profiler SPDisplaysDataType
system_profiler SPAudioDataType | grep -E 'Lisuan|DELL|HD270|SampleRate|Transport'

# 3) 传感器、显存水位与内核零错误计数器
/Applications/LisuanMonitor.app/Contents/MacOS/LisuanMonitor --once
sysctl debug.lsaccel_frames_ok debug.lsaccel_hwblits debug.lsaccel_flips \
       debug.lsdrm_gce_blits debug.lsdrm_zc_blits debug.lsdrm_surfshare debug.lsdrm_pageoffs_tiled \
       debug.lsdrm_pub_cache_hits debug.lsdrm_pub_cache_misses \
       debug.lsdrm_msi_vecs debug.lsdrm_vpu_dec_jobs debug.lsdrm_vpu_enc_jobs \
       debug.lsdrm_vpu_err_resets debug.lsdrm_mhb_pf debug.lsdrm_mhb_cl_ill debug.lsdrm_reset_count

# 4) Metal / WindowServer 回归测试（必要时对比 NVMTL_METAL4=0 / 1）
ls-metal-plugin/stage2_metal_test --ws-preflight

# 5) Tahoe Liquid Glass 桌面 WindowServer 5 秒 CPU 采样（按需执行）
sudo sample WindowServer 5 -file /tmp/ws-tahoe-sample.txt

# 6) macOS 26 手动更新 kext 与重建 AuxKC（已内置 AppleCentauriManager/AppleSunrise 排除）
sudo bash ls-drm/install-kexts.sh
```

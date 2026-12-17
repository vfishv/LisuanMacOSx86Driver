# Lisuan LX 7G100 — macOS 26 (Tahoe) 优化与待办清单

> **创建日期**：2026-12-08（最近更新：2026-12-15）  
> **实机验证环境**：**macOS 26.7.3 Tahoe**（Build `25G342`，Darwin `25.6.0`，`xnu-12377.161.15.701.48~2/RELEASE_X86_64`，由 `26.5.2 / 25F84` 在线升级直通，APFS `Sealed: Yes`）· **Xcode 26.6 (`17F113`)** · **`MacOSX26.5.sdk` (`25F70`)** · **Apple Clang `21.0.0`** · **`KDK_26.7.3_25G342.kdk`**  
> **基准提交**：`390b872`（`main`）  
> **关联文档**：[Lisuan-7G100-性能总览.md](Lisuan-7G100-性能总览.md) · [Lisuan-CUDA-kudacc-验证报告.md](Lisuan-CUDA-kudacc-验证报告.md) · [Lisuan-待办与优化清单.md](Lisuan-待办与优化清单.md) · [Lisuan-显卡与显存原理科普.md](Lisuan-显卡与显存原理科普.md) · [README.md](README.md) · [how2Build.md](how2Build.md)

---

## 1. 当前 macOS 26.5.2（`25F84`）→ 26.7.3（`25G342`）已验通基线快照

### 1.1 内核 ABI 与 AuxKC 兼容核查（已通过 ✅）
- **`KDK_26.5.2_25F84.kdk` & `KDK_26.7.3_25G342.kdk` 双版本离线反汇编核对**：
  - `ls-accel/lsaccel.cpp:265-273` 引用的 6 个 `IOAcceleratorFamily2`（`25F84: 487.4.3` → `25G342: 487.4.4`）/ `IOSurface`（`25F84: 393.5.7` → `25G342: 393.5.11`）私有 C++ 符号 **6/6 全部存在且签名一致**；
  - `lsFamLock` / `lsFamUnlock`（`ls-accel/lsaccel.cpp:1716-1736`）硬编码的 `IOGraphicsAccelerator2` 锁偏移 **`+0x88`（`IOLock *`）** 与 **`+0x90`（waiter count）**、`lock_busy`/`unlock_busy`（`+0x158`）及解锁 vtable 槽（`+0x858`）均逐指令吻合；
  - 全部 15 个 `IOAcceleratorFamily2` 父类 + 第 16 个父类 `AppleGraphicsDeviceControl`（`0x110`）的 `OSMetaClass` 实例大小与 `LsAccel.kext` 逐字节兼容（8 个零新增成员子类 `delta=+0x0`）；4 个 kext 针对 `25G342` KDK 经 `kmutil libraries` 校验 **4/4 零缺失符号**。
- **macOS 26 `kmutil` 重建 AuxKC 专属适配（已合入 `64a4e12` / `c1306a1`）**：
  - `ls-drm/install-kexts.sh` 与 `tools/release-install.sh` 对 `Darwin >= 25`（覆盖 `26.5.2` Darwin `25.5.0` 与 `26.7.3` Darwin `25.6.0`）自动追加 `--elide-identifier com.apple.driver.AppleCentauriManager --elide-identifier com.apple.driver.AppleSunrise`，避免被 KDK/系统中 Apple Silicon 遗留 kext 阻断 AuxKC 联编；
  - `.github/workflows/release.yml` 与 `tools/ci-build-release.sh` 已升级为 `macos-15` + `macos-26` 双 Runner 矩阵分别构建并合并发布（且自动应用全部 `patches/*.patch`）。

### 1.2 实机验收结果（`26.5.2` 首次点亮 + `26.7.3` OTA 在线升级无缝直通，零故障 ✅）

| 组件 / 验收项 | 版本 / UUID / 实测数据 | 状态 |
|---|---|---|
| 系统与 SSV 密封 | `macOS 26.7.3 (25G342)`（Darwin `25.6.0`），在线 OTA 升级自动带着 4 份 kext 重建 AuxKC 并恢复 APFS **`Sealed: Yes`** | ✅ 通过 |
| `LsDRM.kext` | `1.3.60` (`A76210D6-A5EE-3C84-8242-5050C4482ACA`)（含 64 MiB 页表池 + 双卡软停用 + 内核故障熔断 + 共享 `IOSurface` 孤立显存回收 + O(1) 无扫描统计快路径 + 硬件 Boost 能力只读探针 `debug.lsdrm_boost_cap=1`） | ✅ 加载正常 |
| `LsAccel.kext` | `1.1.22` (`3BE5A5A0-9FF3-322F-99AE-0C386E2EDA6E`)（动态显存探测 + 孤立显存回收位掩码 `deallocPhysical(1) / pageoff(2) / setPurgeable(4)`，冷启默认 `0`，实机 `=7` 全通） | ✅ 加载正常 |
| `LsGopFB.kext` | `1.2.27` (`7514BE20-3295-314F-B553-B1E34226961C`)（动态显存探测 + 硬件光标保护 + DHI Underflow 探针 + 息屏 DPMS 与系统 S3 分离及 IRQ_HPD 边沿门控，双路径实机验通） | ✅ 实机通过 |
| `LsAudio.kext` | `1.0.5` (`427C5282-7BB4-31E5-8C55-6192D150C83F`) | ✅ 加载正常 |
| `NVMTLDriver.bundle` | `BAD7A694-176B-3F2B-B8D3-99D9877BB745` + `libvulkan_lisuan 81568325`（桌面进程 32 MiB CB 池省 224 MiB + 跨页预触碰免疫 XNU `_fpnoextflt` + ELF 加载加速 + 两轮高 Draw-Call 热路径优化 + 阶段 0 `SURF_OPEN newly_created` 防旧 `NVMTLVramAt` 假命中护栏） | ✅ 加载正常 |
| 显卡与显示输出 | `Lisuan 7G100` (`4c54:5006` · 12 GB · **`Metal Support: Metal 4`**)，`26.5.2` 双屏 4K+2K 一次点亮；`26.7.3` 主屏 `DELL U2725QE` **`4K @ 120.00Hz`** 直出稳定 | ✅ 通过 |
| DP 原生硬件音频 | `DELL U2725QE`（`Lisuan Tech` · 48 kHz · DisplayPort）自动上线 | ✅ 通过 |
| Metal / WS 预检 | `26.7.3` 下 `stage2_metal_test --ws-preflight` 连续 3 轮 **9/9 ALL PASS (`failures=0`)**，`[WS-5]` 峰值 **`2823.8 FPS`**（`Boost=OFF`）；5s 桌面合成 `zc_blits_tiled = 307/307 (100%)`、`pageoffs=0` | ✅ 通过 |
| VPU 硬件解码（VC9000D） | `26.7.3` 实测 H.264 720p (**`499.5 FPS`**) · HEVC Main10 720p (**`536.2 FPS`**) · AV1 8-bit (**`539.2 FPS`**)，`IOSurface 90/90` 全通 | ✅ 通过 |
| VPU 硬件编解码闭环（VC9000E+D） | `26.7.3` 实测 `test_vt_enc` **10/10 ALL PASS**（全命中 `VC9000E`，H.264 / HEVC Main / HEVC Main10 720p/1080p/4K / `l10r` / BGRA，Y-PSNR `58.27–60.74 dB`） | ✅ 通过 |
| 内核健康计数器 | `26.7.3` 全套压测后 `vpu_dec_jobs=495` · `vpu_enc_jobs=225` · `vpu_err_resets=0` · `msi_vecs=2` · **`mhb_pf=0`** · **`mhb_cl_ill=0`** · **`reset_count=0`**（`LisuanMonitor` `41 °C` / `58 W` / `1352 RPM`） | ✅ 零错误 |

### 1.3 2026-12-10 双卡压力测试、性能分析与三档故障注入验收（7G100 + AMD RX 6600，全通 ✅）

> 工具：[tools/ls_gpu_stress.sh](tools/ls_gpu_stress.sh) + [tools/ls_metal_burn.m](tools/ls_metal_burn.m)（纯用户态 Metal，严格绑定 Lisuan 7G100，内置 1 Hz 内核遥测看门狗与零泄漏对账）。

#### A. 性能基准与硬件/调度特征（`--quick` + 逐秒算力探针）
| 压测项 | 实测指标 | 校验与内核健康 |
|---|---|---|
| **FP32 满载算力（FMA）** | 峰值 **`14.174 TFLOPS`**（`1809 MHz`）→ 稳态 **`6.96 TFLOPS`**（硬件降半频 `904 MHz`） | 与 CPU 参考值 **`diff = 0.00e+00`**，0 NaN/Inf |
| **GDDR6 显存带宽 & 完整性** | STREAM Copy **`227.3 GB/s`** · Triad **`236.9 GB/s`**（54.8% 理论 `432 GB/s`） | 常驻 `4096 MiB` 滚动校验 **`772.00 GiB` → `0` 错码** |
| **4K 离屏 3D 重片元渲染** | **`591.4 ~ 792.6 FPS`**（`4.91 ~ 6.57 GPix/s`，`p50 = 1.87 ~ 3.40 ms`） | `0` 错误，桌面翻页 `+4,019` 流畅 |
| **高 Draw-Call（2,000 Draw/帧）** | **`908.6 FPS`（`1,817.1 kDraws/s`）** | `0` 错误 |
| **双进程 BO / 纹理 / L2 页表搅动** | **`969.2 alloc+touch+free/s`（`3.63 GiB/s`，11,660 对象）** | 退出 3s 后 `VMs=+0, L2_PT=-8`，**0 泄漏** |
| **温控与功耗余量** | 连续烤机 + 5 连死循环后最高片上热点仅 **`74 °C`**（`Max: 65/59/55/73/74/70`），风扇自动拉起至 `1901 RPM` 后回落 `39 °C / 57 W / 1236 RPM` | 散热余量充足（安全线 `88 °C`） |

- **硬件与调度观察**：
  1. **持续满载硬件降半频**：持续重负载 3–6 秒后，7G100 硬件 DPM 会将 GPC 精确降至半频（`Boost OFF`: `1809 → 904 MHz`；`Auto Boost ON`: `1998 → 999 MHz`）；但在满载与半频两档下，同条件 `Auto Boost` 实测均保持 **`+8.8% ~ +10.5%`** 更高吞吐与 `+17.1%` 更高 GL2 频率（`864` vs `738 MHz`）。
  2. **前台游戏防卡顿调度实证**：前台运行小游戏时 `debug.lsdrm_ws_app_cap=1` 自动触发后台流控（`sched_throttles +4,641`），后台压测带宽相应让出 ~20% 以确保前台游戏与桌面流畅；做精确基准对比时建议先暂停前台 3D/视频。

#### B. 双卡开关与三档故障注入验收（证明双卡下 7G100 崩溃不拖死系统）
| 验收项 | 故障 / 操作场景 | 实测结果 |
|---|---|---|
| **双卡一键软停用/启用** | `LisuanMonitor 1.0.4` 顶栏点击「停用 / 启用 7G100」（带防黑屏在线显示器校验） | `< 1 ms` 摘除 7G100 显示（`dp[3] dpms off`），桌面归并至 AMD；启用后 `23 ms` 重训通过（`LT Result: 3 PASS`）并恢复 `4K@120Hz` |
| **第 1 档：超 12 GiB 显存撞墙** | `bash tools/ls_gpu_stress.sh --stages oversub`（双进程各 `5.5 GiB` + 桌面，峰值 VRAM `9,558 MiB`） | 触发 **59 次 Ring1 GCE 换出（5,153 MiB）/ 45 次换入**，**`WindowServer` 零 `SIGABRT`**、`resets=0`、`mhb_pf=0`、退出零泄漏（注：双进程同时活跃 11 GiB 时出现 `evict_fails=2`，已记入下方微优化项） |
| **第 2 档：单次死循环 Hang** | 向 7G100 注入无限循环 Compute Shader（`pid=16286`） | **`2.36 秒`** 内自动完成 92 步硬件软复位（`reset_count: 0 → 1`），恶意任务干净报错退出（`cb.status=5`），桌面不断线，复位后立刻复检 **`12.174 TFLOPS` (0 错)** |
| **第 3 档：30 秒 5 连 Hang 风暴** | 5 个独立短命子进程连续提交 5 次死循环 Shader，触发 `>= 5 次 / 30s` 复位风暴 | 第 5 次 `< 1 ms` 触发 `LsDRM 1.3.56` 内核故障熔断（`faulted=1, reason=reset_storm`）→ 阻断全部 MMIO + `LsGopFB` **零 MMIO 摘除 7G100 显示** → 桌面无缝切到 **AMD RX 6600**、新 Metal 进程返回空设备自动走 AMD、**系统完全不死机不崩登录页**；点击 `LisuanMonitor`「↻ 恢复 7G100」免重启恢复 `10.464 TFLOPS` |

---

## 2. P0 — macOS 26 兼容性补齐与全场景基线验收

- [x] **补齐 Xcode 26 SDK 编译告警暴露的 7 项 macOS 26.0–26.4 新协议属性（纯用户态，防 `unrecognized selector` 闪退，`NVMTLDriver 3C9D90D6` 已三 SDK 零告警编译并真机验通！）**
  - **根因与修复**：原 `NVMTLDevice.m:928` 与 `NVMTLObjects.m:1042,3317,6054,6078` 漏写双下划线（误用 `MAC_OS_X_VERSION_MAX_ALLOWED` 且仅写无方法体的 `@dynamic`），真机实测旧版调用 `device.supportsPlacementSparse` 直接触发 `NSInvalidArgumentException: unrecognized selector`（`exit 134`）。
  - **实现（Sequoia 15.x 零影响）**：统一改为 `#if defined(__MAC_OS_X_VERSION_MAX_ALLOWED) && __MAC_OS_X_VERSION_MAX_ALLOWED >= 260000` 保护并补齐安全方法体：`NVMTLDevice.supportsPlacementSparse -> NO`、`NVMTLBuffer.sparseBufferTier -> MTLBufferSparseTierNone`、`NVMTLDepthStencilState.gpuResourceID -> {0}`、`NVMTLRenderPipelineState` / `NVMTLComputePipelineState` 的 `reflection -> nil` 与 `allocatedSize -> 0`（`MTLAllocation` 为 macOS 15.0 协议，15/26 通用）。
  - **验收**：`MacOSX15.4.sdk`、`MacOSX26.2.sdk`、`MacOSX26.5.sdk` **三 SDK 均 0 告警 0 错误**；热装 `NVMTLDriver`（UUID `3C9D90D6-5F15-302F-8105-EB5A0165DE72`）后 7 项协议属性实机 **`ALL 7 PASS (failures=0)`**，`stage2_metal_test --ws-preflight` **9/9 ALL PASS (`[WS-5] 3205.5 FPS`)**。

- [x] **根治 7G100 纹理单元非 2 的幂 `NEAREST` 边界 1 ULP 截断导致的 Android Studio / JBR Metal 2× HiDPI 按钮白块（纯用户态，`NVMTLDriver 93C93B4F` 已三 SDK 零告警编译并真机 A/B 验通！）**
  - **根因**：反汇编 `libawt_lwawt.dylib`（`_MTLVertexCache_AddMaskQuad` `0xa121b–0xa1402`）+ `libvulkan_gf.so`（`gf_create_sampler_descriptor` `0x175e20` & `REG_TU_FS_BLOCK/reg_s_reg0..7`）+ 7G100 实机扫描证实：7G100 TU 硬件在 `NEAREST` 寻址前将归一化 UV 截断为 `0.23` 无符号定点（`floor(v × 2²³)/2²³`），导致非 2 的幂尺寸在精确整数边界 `k/N` 向下越界落到 `k - 1`（实测 12 档高度 `24,189` 个边界错 `15,453` 个）；JBR Metal 在 `2× HiDPI` 渲染 `54 px > 32 px` 圆角按钮时对 `256×160` `A8Unorm` 掩码缓存以精确边界 `(224/256, 128/160)` 采样 1×1 全不透明纹素 `(224, 128)`，被截断采到上一行普通瓦片 `(224, 127)`，随机露出对话框底色白块。
  - **实现**：新增 [nvmtl_7g100_uv_bias.h](ls-metal-plugin/src/nvmtl_7g100_uv_bias.h) 并在 [nvmtl_vk.c](ls-metal-plugin/src/nvmtl_vk.c) 的 `vkCreateShaderModule` 封装中对 `vendor == 0x4c54`（7G100 专用，含 `NVMTL_NO_7G100_UV_BIAS=1` 急停开关）自动改写 1D/2D/3D `OpImageSample*` / `OpImageGather*`，对严格位于 `(0.0f, 0.999999f)` 的 UV 分量无分支加 `+2⁻²³`（不动 `0.0`、负数、`≥ 1.0`、数组层索引及 CubeMap）。
  - **验收**：离线遍历本机全部 `1,398` 份缓存 SPIR-V 改写 `455` 份通过 7G100 `vkCreateShaderModule`（`struct_fail=0, vk_fail=0`）；三 SDK（`15.4 / 26.2 / 26.5`）零告警；热装 `NVMTLDriver 93C93B4F` 后实机验证：JBR `TestMaskFill` 由缺块（`blue=466, gray=388`）恢复为与 OpenGL 逐像素一致的 **`blue=850, gray=4`**（关开关立刻复现 `blue=466, gray=388`），`TestJBRSwing` 3/3 全清，12 档非 2 的幂 `24,189` 个边界错误由 `15,453` 降至 **`0/24,189 PASS`**，`2DArray` 3/3 层号与 UV 全通，`--ws-preflight` **9/9 PASS (`[WS-5] 1875.1 FPS`)**，`mhb_pf=0 / mhb_cl_ill=0 / resets=0`。

- [x] **根治 7G100 `libvulkan_gf.so` 动态光栅/拓扑切换重发 `pipeinit` 清零硬件混合与深度/模板状态导致的 Godot 4 字体黑块（纯用户态，`NVMTLDriver 54211573` 已三 SDK 零告警编译并真机 A/B 验通！）**
  - **根因**：对 `Godot 4.7.2 --project-manager --rendering-driver opengl3` 抓帧与 ObjC 编码器追踪 + 反汇编 `/Library/GPUBundles/nvmtl/linux/libvulkan_gf.so`（SHA256 `58ef9b54...`）实锤：`AppleMetalOpenGLRenderer` 在 `glScissor` 变化时会重刷 `setFrontFacingWinding:0` + `setCullMode:0`；`nvmtl_vk_cmd_set_cull` 调用 `vkCmdSetCullMode`，而 `gf_CmdSetCullModeEXT`（`0x925a0`）无去重直接置脏位 `0x400`，触发 `gf_populate_cmd_state`（`0x9f052`：`testq $0x1801400, 0x19e8(%rbp)`，涵盖 `cullMode 0x400 | primitiveTopology 0x1000 | patchControlPoints 0x800000 | rasterizerDiscard 0x1000000`）在 `0x9f31a` 置 `pipeline-dirty (0x2)` 重发整个静态 `gf_initialize_pipeinit_command`（`0x174680`），将混合寄存器 `0x1401a482`（8 路 RT `blend_en`）/ `0x1480f482` / `0x1401a882` / `0x14800401` 与深度模板寄存器 `0x1401b001` / `0x1401ac82` 全部写零；但随后的动态状态重发中，混合分支（`0x9faf5`，掩码 `0x24000010`）漏掉了 `0x400` 与 `0x1000`，深度/模板分支（`0x9fba7`，掩码 `0x13f05e0`）漏掉了 `0x1000`——致使 Pass 内调用 `vkCmdSetCullMode` 杀掉硬件 Alpha Blending（浅色主题纯黑文字 + alpha 渲染成整块纯黑字形外接框），Pass 内切换图元拓扑同时杀掉混合与深度/模板测试。
  - **实现**：[nvmtl_vk.h](ls-metal-plugin/src/nvmtl_vk.h) & [nvmtl_vk.c](ls-metal-plugin/src/nvmtl_vk.c) 在 `nvk_cmdbuf` 缓存当前 `blend_color[4]`、`gf_vk_topo` 及 `gf_cull_valid/mode`（`begin_pass`/`bind_pipeline` 复位 cull 有效位），仅对 7G100（`vendor == 0x4c54`，支持 `NVMTL_NO_7G100_PIPEINIT_REARM=1` A/B 开关）：① `nvmtl_vk_cmd_set_cull` 去重冗余 `vkCmdSetCullMode`（同步免去每次 scissor 引发的 `0x9f052` EU drain），真实发出后立即补发 `vkCmdSetBlendConstants`（`0x10`）重装混合状态；② `nvmtl_vk_cmd_set_topology` 与 `nvmtl_vk_cmd_draw_patches` 拓扑实际变化时立即补发 `vkCmdSetBlendConstants`（`0x10`）+ `vkCmdSetStencilReference`（`0x100`）同时重装混合与深度/模板状态。
  - **验收**：三 SDK（`MacOSX15.4` UUID `81510D88` / `MacOSX26.2` UUID `DD36DB45` / `MacOSX26.5` UUID `54211573`）**均 0 告警 0 错误**；热装 `NVMTLDriver 54211573` 后实机 A/B：① Godot 4.7.2 Project Manager 纯黑字形像素由 **`50,449 → 0`**（开 `NVMTL_NO_7G100_PIPEINIT_REARM=1` 立即复现 `50,449`），用户目视确认字体完全恢复清晰；② 独立 Metal 回归（`cull+winding+MRT`、`constBlend after cull+topo`、`topo switch depth+stencil+blend`）**ALL PASS (`fails=0`)**（关开关 `FAILED fails=3`）；③ `stage2_metal_test --ws-preflight` **9/9 ALL PASS (`[WS-5] 1393.4 FPS`)**。

- [x] **根治 MoltenVK 1.4.1 Metal Argument Buffers 下 `libnvmtl_translate.dylib` 两处翻译缺陷导致的 Godot 4.7.2 Mobile 编辑器全灰与 3D 场景纯黑（纯用户态，`libnvmtl_translate 57D1E629`，零环境变量全彩零错验通！）**
  - **根因（双缺陷叠加）**：
    1. **Bug 1（编辑器全灰，[translator-raw-buffers-bda.patch](patches/translator-raw-buffers-bda.patch)）**：MoltenVK 的 `spvDescriptorSet0` 参数缓冲区同时承载 sampler 与 64 位 UBO 指针（`constant CanvasData*`），首次翻译触发 `sampler operand is not a sampler` 后走 `with_argument_buffer_samplers` 重试（同时开启 `RAW_BUFFERS_FIRST=true`）；`translator/src/lib.rs:958` 在 `raw_buffers_first_on()` 时无条件丢弃已成功的 BDA `primary` 结果、改用无 BDA 的 `rc.construct_raw()`，剥离 `PhysicalStorageBufferAddresses` 并将全部 64 位 UBO 读取退化为 `OpConstantNull`（`vec4(0)`），整屏只剩清屏灰 `RGB(77,77,77)`；
    2. **Bug 2（3D PBR 网格全黑，[translator-cloned-opaque-handles.patch](patches/translator-cloned-opaque-handles.patch)）**：`translator/src/native/emitter/functions.rs:421-426` 在结构化 CFG 规划/跨分支克隆（`structured_plan` / `clone_crossarm`）**之前**计算 `opaque_resource_pointers` 和 `opaque_sampler_pointers`；Godot 4.7.2 Mobile 的 2 个特化 3D PBR 片元着色器（`9a644e270b462a4b`、`0957ed830a707be4`）克隆带 `depth2d` + `sampler` 阴影采样的块并重命名 SSA 值后，克隆体漏出上述集合，导致 `depth2d` 误入 BDA 指针加载（`OpSampledImage` 引用未定义 ID `%2633` / `%2703` → 回退到无 BDA `construct_raw()` → 材质/光照 UBO 全零、3D 网格纯黑），且克隆的 `sampler` 句柄被误当 64 位地址 `OpConvertUToPtr + OpLoad`。
  - **实现**：① `lib.rs` 仅在 `raw_buffers_first_on() && !primary_used_bda` 时才走无 BDA `construct_raw()`，保护已启用 `PhysicalStorageBufferAddresses` 的主路径结果；② `emitter/mod.rs` + `emitter/functions.rs` 改为在克隆完成后基于最终 `tir` 派生 `opaque_resource_pointers` 与 `opaque_sampler_pointers`；③ 补齐两项独立单测（`argument_buffer_sampler_retry_preserves_primary_bda_ubo_loads`、`native_cloned_cfg_block_keeps_opaque_texture_and_sampler_lowering`），全部 5 份 `patches/translator-*.patch` 在 `nvidia-macos-driver v3.2` 上单独及组合 `git apply --check` 全通。
  - **验收**：buffer/texture/retry 单元测试 **452/452 PASS**；本机缓存 **124/124** 个 MoltenVK 着色器零环境变量全部通过（`fail=0`，`9a644e27` `bda=True utoptr=158`、`0957ed83` `bda=True utoptr=160`）；零警告构建 `minos 15.0`（macOS 15/26 通用）`libnvmtl_translate.dylib`（UUID **`57D1E629-67BC-3008-A36C-17D1FD8E06A8`**）并热装后零环境变量实机验证：① `Godot9Rings` 编辑器 `3840×2010` 由全灰 `nonGray=0` 恢复全彩 **`nonGray=205,817/482,880, uniqueQ=64`**、**`0 mvk-error`**；② `Godot9Rings` 3D 主场景（九连环）由全灰/黑剪影恢复完整 PBR 彩色九环与金属金杆 **`nonGray=8,192/46,656, uniqueQ=64`**、**`0 mvk-error`**；③ Godot Project Manager (`opengl3`) 字体无黑块回归；④ `stage2_metal_test --ws-preflight` **9/9 ALL PASS (`[WS-5] 1410.9 FPS`)**。

- [x] **根治 `LsGopFB` 硬件光标更新清零 `Epl0_Sw_Flip_Trig` 触发位导致的窗口水平拖动锯齿（`LsGopFB 1.2.22`，UUID `80ED4DD7-826D-349A-9713-F35A2E9AC034`，2026-12-09 冷启实机验通 ✅）**
  - **依据**：Linux 官方驱动 `PLNS_register.h:736-750`、`disp_crtc.c:557-566`、`disp_pipe.c:383-385`、`disp_reg.h:47-53` + 实机零重启 A/B（`sudo sysctl -w debug.lsgopfb_hwcursor=0` 锯齿立刻消失）。
  - **根因与实现**（[lsgopfb.cpp](ls-gopfb/lsgopfb.cpp)、[Info.plist](ls-gopfb/Info.plist)）：`hwCursorDisableLocked()` 与 `hwCursorProgramLocked()` 写 `Reg_Plns_Mmio_1`（`fPlnsOff + 0x04`）时采用 `(r1 & 0xFFFF0000u) | (1u << 18) | (1u << 2)`，在鼠标拖动窗口时主动清零低 16 位 RW 触发位（含 bit 0 `Epl0_Sw_Flip_Trig`），导致 `waitFlipReady()` 在 VSync 前提前放行并覆写正在扫描的前端帧缓冲。改为 `r1 | (1u << 18) | (1u << 2)` 保留全部待触发低 16 位，并在 `applyVsyncOnFlip()` / `flipToOffset()` 下复用现有叶自旋锁 `fCursorLock`（`IOSimpleLockLockDisableInterrupt`）串行化共享 `SR_2F` + `Reg_Plns_Mmio_1` RMW。
  - **验收**：`-Wall -Werror -mno-sse -mno-sse2` 0 告警、0 条 xmm/ymm 指令、`NEW_EXT_SYMS=0`、`38/38` sysctl 对称、`kmutil libraries` 0 缺失符号；macOS `26.7.3 (25G342)` 7G100 主屏（`DELL U2725QE` 4K 30-bit）开启 `debug.lsgopfb_hwcursor=1` 实机运行 `50,951` 次光标移动 + `14,771` 帧 flip + `3,844` 次 `flip_waits`，**`flip_wait_timeouts=0`、`vbl_fallbacks=0`**。

- [x] **根治普通息屏唤醒闪烁、`Cs/Epl_Underflow` 误报与每 5 秒 `CP irq unhandles` 死循环（`LsGopFB 1.2.27`，UUID `7514BE20-3295-314F-B553-B1E34226961C`，2026-12-14 冷启双路径实机验通 ✅）**
  - **依据**：实机唤醒内核日志时间线 + NVRMFB `nvrm-fb.cpp:5551-5642` + Linux 官方驱动 `disp_crtc.c:184-202`、`disp_dp_encoder.c:1732-1804`、`disp_dp_connector.c:1608-1644`、`gf_irq.c:139-174`。
  - **根因**：① `setPowerState(0)` 未区分普通息屏（Display Sleep，PCI 保持 D0、`fWillSleepOff==0`）与真正 S3，无条件置 `fInS3/fS3Slept=true` 并取消 HPD/VBL 定时器，唤醒时误跑全套 `display_device_hw_init()` + 双路 `S3 modeset` + `bzero()`，并叠加 `applyPowerState(true)` 反向判定触发 `Cs/Epl_Underflow`、`501.5 ms` 显示管线卡顿与 HPD 中断丢失；② `hpdPollFire()` 轮询到锁存态 `DPT_REG29.Hpd_Sts_O == 2` 时无边沿门控反复调用 `ls_ddm_irq_hpd()`，触发 `DDM__KEY: CP irq unhandles` 每 5 秒无限刷屏与阻塞 AUX 读取。
  - **实现**（[lsgopfb.cpp](ls-gopfb/lsgopfb.cpp)、[Info.plist](ls-gopfb/Info.plist)，`eb61a37`）：① 通过 `sleepTap(kIOFBNotifyWillSleep)` + 每路独立 `fLastS3WakeGen`（查询 `LsDRM` `LsDRMS3WaitReady` `wakeGen`）双保险区分真正 S3 与普通息屏，覆盖“先息屏再进 S3”与睡眠中途取消，且 `fS3ResumedGen` 保证跨多头每次真 S3 仅跑一次 `ls_ddm_resume_hw()`；② 修正 `applyPowerState(true)` 优先走轻量 `ls_ddm_dpms(1)`（仅真 S3 / PLNS 关闭 / 首次 UEFI-GOP / DPMS 失败回退 full modeset），延后解除 `fVblPaused` 并通过 `restoreHwCursorAfterDpms()` 轻量恢复硬件光标；③ `handleDpeIrq()` 原子置位 `fPendingHpdIrqMask` 结合 `fLastHpdState[]` 状态跃迁，实现边沿触发 `ls_ddm_irq_hpd()`。
  - **实机验收（macOS `26.7.3`，双屏 DP_A 2K@60 + DP_D 4K@120）**：
    - **路径 1（先息屏 → 32 秒后转入真 S3 → 唤醒）**：普通息屏仅发 `dp[0/3] dpms off`（零误进 S3）；转入 S3 时 `sleepTap [WillSleep]` 精准暂停定时器，`LsDRM` 完整保存/恢复 `4,865 MiB` 不可见显存（`1,412 ms`，`wake_count=1`）；`LsGopFB` **43 ms** 完成单次 `display_device_hw_init` + 双路重训（`LT Result PASS`）并唤醒 `WindowServer`，唤醒后 **`CP irq unhandles = 0`、`DDM_ERRO: Underflow = 0`**；
    - **路径 2（纯息屏 → 10 秒后立即唤醒）**：**34 ms 纯 DPMS 亮屏**（DP_A `7 ms` + DP_D `26 ms`），**0 次 `S3 hw_init` / `modeset` / `bzero`**，肉眼完全无闪烁，**`CP irq unhandles = 0`**、`underflow_cnt/seen` 零新增、`vbl_fallbacks` 零新增、硬件 HPD **4/4 完整送达**（`hw_hpd_cnt=4` 对齐 `hpd=2/0/0/2`）、`wake_count` 未误增，`mhb_pf=0 / mhb_cl_ill=0 / reset_count=0 / faulted=0`。

- [x] **根治 P1-3 下 `WindowServer` `nvmtl_buffer_sync_out` 回写已释放/只读主机页导致的 `SIGSEGV` 注销崩溃（`NVMTLDriver A44F5001-67EA-3A99-87C8-E6981E1092C9`，2026-12-09 双 SDK 零告警编译并实机 A/B 验通 ✅）**
  - **依据**：崩溃日志 `WindowServer-2026-12-09-154850.ips`（Thread 6 `nvmtl.execution`，`NVMTLDriver D0165D86 +0xa4a0f`，`EXC_BAD_ACCESS / SIGSEGV` `trap 14, err 6`，内联 `nvmtl_buffer_sync_out` `memcpy` 回写已 `munmap` 的 16 KiB host 页）+ [NVMTLObjects.h](ls-metal-plugin/src/NVMTLObjects.h)、[NVMTLObjects.m](ls-metal-plugin/src/NVMTLObjects.m)、[NVMTLEventSync.m](ls-metal-plugin/src/NVMTLEventSync.m)。
  - **根因与实现**：7G100 无 `VK_EXT_external_memory_host`，`newBufferWithBytesNoCopy:` 走 copy-backed `b->_hostPtr`；开启 P1-3（`wsKernelWaits`）后 `WindowServer` 的 `commitAndWaitUntilSubmitted` 在 `waitUntilScheduled` 提前返回并 `munmap` 只读源缓冲页，而 `nvmtlAdvancePart` 在 GPU 完成后仍对 `_resources` 中全部 `_hostPtr` 缓冲无条件 `memcpy` 回写。修复：① 新增 `_roHostBuffers`（`nvmtl_retain_buffer_ro`）区分严格只读源缓冲（blit src / index / indirect），`sync_in` 照常上传而 `sync_out` 仅回写仍在可写 `_resources` 中的缓冲；② `nvmtl_buffer_sync_out` 增加 `memcmp(b->_hostPtr, b->_b.map, b->_hostLen) != 0` 门控（同步保护 `PROT_READ` 着色器绑定页免触发 `SIGBUS`/`SIGSEGV`）；③ `nvmtlSealPartWithSignal` 在 `isLisuan && wsKernelWaits && part->hasHostCopies` 时置 `_scheduleAfterPublish = YES`，防止调用方在 `sync_in`/`sync_out` 完成前释放主机页。
  - **验收**：`MacOSX15.2.sdk` / `MacOSX26.2.sdk`（`-mmacosx-version-min=15.0`）双 SDK 零告警；4 项专项回归 A/B：旧版 `D0165D86` 复现 Case 1 `SIGSEGV (sig=11)` + Case 2 `PROT_READ` `SIGBUS (sig=10)`，新版 `A44F5001` **4/4 ALL PASS**，`test_replace_order_dl` `bad_sched=0/200 bad_commit=0/200`，`stage2_metal_test --ws-preflight` **9/9 ALL PASS**；macOS `26.7.3` 实机 `184,116` 次提交 + `88,494` 次 `surface_gpu_marks` 全程 `WindowServer` 0 崩溃、`mhb_pf=0`、`reset_count=0`。

- [x] **根治活动监视器 / `iconservicesagent` / `mediaanalysisd` / `NotificationCenter` 在 `dxil_emit_*` 处因 XNU `_fpnoextflt` bug 清零 XMM 寄存器引发的空指针 `SIGSEGV`（`NVMTLDriver 151E1F86` + `libvulkan_lisuan 28C5F6CE`，2026-12-10 纯用户态实机验通，单进程立省 224 MiB ✅）**
  - **依据**：19 份同族崩溃报告（`Activity Monitor` ×13、`iconservicesagent` ×3、`mediaanalysisd` ×2、`NotificationCenter` ×1，**17/19 跨 4 KiB 页边界**，其中 `Activity Monitor` 13/13、非传播源头 6/6 全跨页）+ 反汇编 `/System/Library/Kernels/kernel`（`xnu-12377`，`_ml_fp_save_area_prealloc` `0xffffff80003e6420` → `_fpnoextflt` `0xffffff80003dc5d0`，被内联进 `_task_create_internal` → `sub_2be890` `0xffffff80002be8a4` 与 `_task_copy_vmobjects` `0xffffff80002be9ce` 连调两次）+ 本机纯汇编 `syscall` 100% 实机复现（同线程 `fork`/`task_threads` 保留 `xmm0`/`mxcsr`，自线程 `task_generate_corpse` 100% 触发 `fninit; ldmxcsr 0x1f80; vzeroall`）+ 反汇编 `libvulkan_gf.so` `gf_CreateDevice`（`0x9be62..0x9c4b3`）。
  - **根因**：① `NVMTLDriver` 在 `VkApplicationInfo` 中传非空 `"NVMTLDriver"/"NVMTL"`，导致 `libvulkan_gf.so` 对所有 macOS 进程均按重度 3D 引擎预分配 `1,024 × 256 KiB = 256 MiB` 内部 staging buffer（每进程基线 IOKit 占用 `282 MiB`），叠加 QuartzCore 巨型着色器编译（~337 MiB）冲破低限额进程 `ActiveSoftMemoryLimit`（活动监视器 800 MB 等）；② 跨页写 `dxil_instr` 尾部触发新页 `#PF` → `AST_LEDGER` 在当前线程生成 corpse → XNU `_fpnoextflt` 两次调用清零 `%xmm0/%xmm1/%xmm3` → 返回后 `movups` 将 `NULL` 写入 `value.type` / `operands` / `cast.value` / `store.value+ptr` 导致 `SIGSEGV (cr2=0x0)`。
  - **实现**（纯用户态，免改 kext / 免重启）：
    1. [nvmtl_vk.c](ls-metal-plugin/src/nvmtl_vk.c)：非游戏且非 `WindowServer` 的普通桌面/系统进程在 `VkApplicationInfo` 默认传 `NULL / NULL`，命中 `libvulkan_gf.so` 官方 `128 × 256 KiB = 32 MiB` 档位（`WindowServer` 与游戏进程保持 `256 MiB`，提供 `NVMTL_SMALL_CB_POOL=0/1` 开关）；
    2. [lnxlibc.c](ls-vk-bridge/lnxlibc.c)：包装供 ELF 客体（`libvulkan_gf.so` / `libSC.so`）调用的 `malloc` / `calloc` / `realloc` / `posix_memalign`，返回前预触碰所跨全部 4 KiB 页（≤ 4 MiB 逐页、> 4 MiB 首尾页）并保护 `MXCSR`，将缺页导致的 `EXC_RESOURCE` corpse 限定在 AMD64 ABI caller-saved 边界内。
  - **验收**：实机热装 `NVMTLDriver 151E1F86-E407-3B81-8236-B0C614F8FF2B` + `libvulkan_lisuan 28C5F6CE-C911-39CF-B7E2-BD30E2151AD9` 后实测：① 空进程 `MTLCreateSystemDefaultDevice()` 物理内存 **`332.7 → 106.3 MiB`（-68%）**、IOKit **`282.2 → 58.2 MiB`（-224 MiB / 减少 896 次 BO 分配映射）**；② 活动监视器物理内存 **`384.1 → 137.9 MiB`（峰值 `150.3 MiB`，远低于 800 MiB 水位）**，0 高水位告警、0 崩溃；③ `test_nvmtl_live` 默认与 `NVMTL_SMALL_CB_POOL=0` 均 PASS；④ 通过已部署 `libvulkan_lisuan.dylib` 编译原崩溃 795 KB 巨型 QuartzCore 片元着色器（`42ac88ff...c3.spv`）返回 **`VK_SUCCESS`（`4.35 s`，峰值 `319.3 MiB`，0 崩溃）**。

- [ ] **完成 macOS 26.7.3 剩余半项真机显示验收（纯单卡 7G100、S3 睡眠/唤醒与 DP VRR 均已验通 ✅）**
  1. **DP VRR（48–120Hz ✅ 已验通）+ HDR10（待测）**：2026-12-15 用户实机确认 `DELL U2725QE` **`4K @ 120.00Hz`** 在 7G100 上开启 **DP VRR（48–120Hz）**工作正常、零黑屏/零闪烁；后续仅余 HDR10 开关实机勾选与 `debug.lsgopfb_hdr_active` 核验。
  2. **✅ macOS 26.7.3 真实 S3 睡眠 / 唤醒（2026-12-09 纯单卡 7G100 已实机验通！）**：`LsDRM 1.3.52`（`debug.lsdrm_s3_pageable=1`、`s3_invis=1`、`wake_count=1`）+ `LsAccel 1.1.15` + `LsGopFB 1.2.21` + `LsAudio 1.0.4` 完整保留 `~4.0 GiB` High VRAM 并一次唤醒恢复 4K@120Hz + 2K@60Hz 双屏及两路 DP 原生 48 kHz 音频（`DELL U2725QE` + `HD270 DP`）；唤醒后 `msi_vecs=2`、`irq_active=1`、`zc_blits=39,988/39,988 (100%)`、`surface_gpu_waits=33,063`（穿越 S3 全程 `timeouts=+0`）、`pageoff_ok=570/570 (fail=0)`、**`mhb_pf=0`、`mhb_cl_ill=0`、`reset_count=0`**，`--ws-preflight` **9/9 ALL PASS**（`38 °C / 56 W / 1041 RPM`）。
  3. **✅ 纯单卡 7G100（拔掉备用 AMD RX 6600）冷启动验收（2026-12-09 已实机验通！）**：
     - **踩坑归因**：OpenCore EFI 若保留 `NootRX.kext` 启用，反汇编实锤其 `0x185d → 0x1ca0` 在扫不到 AMD `0x1002:0x73xx` 显卡时会于内核启动 ~1 秒（进度条 ≈ 0）直接调用 `_panic("NootRX: @ Failed to find a compatible GPU")`；在 `config.plist` 中禁用 `NootRX.kext` 后，**纯单卡 7G100（Metal 4，零 AMD kext）一次冷启动直通 macOS 26.7.3 登录页与双屏扩展桌面**（`DELL U2725QE` 4K 30-bit + `HD270 DP` 2K 24-bit），全系统 100% 进程挂在 `LsVkAccel`，5 秒桌面 `frames_ok=494 (98.8 FPS)`、`hwblits=494/494`、`zc_blits=493/494`、`pageoffs=0`、`hw_vbl_cnt=120.0 Hz`，`--ws-preflight` **9/9 ALL PASS (`[WS-5] 1812.1 FPS`)**，`40 °C / 54 W`，`mhb_pf=0 / mhb_cl_ill=0 / reset_count=0`。

- [x] **排查并静默 CLI / 进程 stderr 中的 `fopen: No such file or directory` 杂音（2026-12-10 已修复并实机验证 ✅，`libvulkan_lisuan.dylib` UUID `D6CADC4D-859C-36F2-868A-10B39662EA12`）**
  - **现象**：运行 `LisuanMonitor --once`、`stage2_metal_test`、`system_profiler`、`ls_gpu_stress.sh` 等加载 7G100 驱动的进程时，stderr 均会打印一行 `fopen: No such file or directory`。
  - **反汇编精准定位（`libvulkan_gf.so` `loader_check_chip_support_os_for_device @ 0xa67e0..0xa69cf`）**：函数先初始化 `os_name = "ANY"`（`0xa682d`），再 `fopen("/etc/os-release", "r")`（`0xa6842`）；失败时跳 `0xa69bf` 调 `perror("fopen")`（输出杂音）同时保留 `os_name = "ANY"` 并经 `0xa692e`（`strstr(os_name, "ANY")`）放行。**关键避坑**：`chip_os[6]`（`4c54:5006`）仅白名单了 `"Ubuntu"`，若返回 `NAME="macOS"` 会导致设备被拒枚举！
  - **修复与验收**：在 [ls-vk-bridge/lnxlibc.c](ls-vk-bridge/lnxlibc.c) 的 `s_fopen()` 中对缺失的 `"/etc/os-release"` 返回 `fmemopen("NAME=\"ANY\"\n", ...)`，与原 fallback 语义完全一致并覆盖 `4c54:5000..5006` 全系 PCI ID；实测 `test_icd_dlopen`（`count=1`，`LISUAN 7G100`）与 `test_nvmtl_live`（9/9 PASS）**`stderr` 完全为空（0 杂音）**。

- [x] **高 Draw-Call（WebGL / Metal 3D）通用渲染热路径两轮优化（2026-12-10 纯用户态实机 A/B 验通 ✅，`NVMTLDriver 55F99AB0-24B4-3262-9E50-CD47F5809D1B`）**
  - **依据**：30,000 draw 基准采样分析（`sample`）+ [nvmtl_vk.c](ls-metal-plugin/src/nvmtl_vk.c) / [NVMTLObjects.m](ls-metal-plugin/src/NVMTLObjects.m) / `uniform_cbuf.rs` + 反汇编 `libvulkan_gf.so` `gf_bind_descriptor_sets_internal`（`0x91a64`/`0x91d3d`）与 `gf_populate_cmd_state`（`0x9f410`）。
  - **实现（纯用户态、通用、全路径保留 `NVMTL_DRAW_DEDUP=0` 急停/A-B 开关）**：
    1. **第 1 轮（`EE2BBED6`）**：将 `nvmtl_enc78_count` / `nvmtl_g79_count` 移入 `NVMTL_ENC78_CENSUS` / `NVMTL_G79_CENSUS` 诊断开关消除热路径 `lock incq`；为每 CB 增加 `vkCmdSetPrimitiveTopology` + `vkCmdSetPrimitiveRestartEnable`、`vkCmdBindVertexBuffers[2]`、`vkCmdBindIndexBuffer` 状态去重（在 `begin_pass`/`end_render`/`bind_pipeline`/`draw_patches`/`icb_slot` 完整复位）；内联 `nvmtl_bind_sampler_pipeline_fast` 与 `nvmtl_draw_indexed_impl` 并为 `gl_uniform_alt == NULL` 增加快分支；
    2. **第 2 轮（`55F99AB0`）**：① `nvmtl_address_page` 分配时一次性预填充 1024 槽常量自指针区（每 draw 写入减半 `512 B → 256 B`）并用内联 SSE2 `movups` 替代 `_platform_memmove` / `rep movsb`；② 为 `gl_uniform_layout != 0` 增加零拷贝同缓冲偏移快路径（配合 `addr_stale` 标志确保跨 pipeline 切换必定刷新地址表）与 4-offset 增量绑定快路径；③ 新增 `vb_dirty_mask` 让 `nvmtl_vk_cmd_vertex_inputs` 稳态 6 条指令 O(1) 返回；④ 修正 `topo_class != wantClass && !nvmtl_vk_topo_any()` 短路顺序（消除每帧 3 万次 `pthread_once`）、按 `has_parked_samplers` / `graphics_pipeline` / `fetch_draw` 跳过无用调用，合并 `setVertexBytes`/`setFragmentBytes` 双重 `objc_msgSend` 并增加 `nvmtl_vk_bind_buffer` 同缓冲快路径。
  - **验收（7G100 + macOS 26.7.3）**：
    - 30,000 次索引绘制（3 VBO + 每 draw `setVertexBytes` 64B，P 核稳态）：CPU 编码耗时由 **`14.28 ms (0.48 μs/draw)` → `11.02–12.98 ms`（第 1 轮）→ `8.19–9.06 ms (0.27–0.30 μs/draw)`（第 2 轮，-40%）**，帧总耗时由 `~18.7 ms (~53 FPS)` 降至 **`11.62–12.61 ms (79.3–86.1 FPS，+50%～60%)`**；同版 `NVMTL_DRAW_DEDUP=0` 对照为 `10.42–12.14 ms / 60.1–68.4 FPS`；
    - `stage2_metal_test --ws-preflight` **9/9 ALL PASS（`[WS-5] 2277.9 FPS`）**、`test_metal4` **20 PASS / 0 FAIL / 1 SKIP（`[BENCH 2] 9.87 ms, 0.99 μs/draw`）**、`mhb_pf=0 / mhb_cl_ill=0 / faulted=0`；
    - 采样证实剩余 8.2–9.0 ms 中 **~65% 已落入闭源 `libvulkan_gf.so` 内部**（`vkCmdBindDescriptorSets` 触发的状态比较与 EU drain），`NVMTLDriver` 用户态通用编码层优化已接近无改着色器 ABI 下的理论下限。

- [x] **首跑 GitHub Actions 双系统矩阵构建验收（已完成 ✅）**
  - `.github/workflows/release.yml` 已在 `macos-15` 与 `macos-26` 双 Runner 矩阵跑通，双系统独立构建与打包验通。

---

## 3. P1 — Metal 4 深度性能优化与特性补全

> **现状诊断**：[ls-metal-plugin/src/NVMTLMetal4.m](ls-metal-plugin/src/NVMTLMetal4.m) 已在 Metal 3 之上完成 **热路径优化 A/B + 回归测试门禁 + 原生 MetalFX 实机验收**（`MTLGPUFamilyMetal4 = YES` 默认开启，支持 `NVMTL_METAL4=0` 与 `NVMTL_M4_OPT=0` 一键急停/A-B 开关）。

- [x] **Metal 4 热路径优化 A：消除 `NVMTL4ArgumentTable` 整表重推与全局锁查表（2026-12-09 纯用户态实机验通 ✅）**
  - **实现**（[NVMTLMetal4.m](ls-metal-plugin/src/NVMTLMetal4.m)，UUID `9EAF5C04-55E6-3A1D-A024-2A244744B018`，三 SDK `MacOSX15.4 / 26.2 / 26.5` 零警告编通）：
    1. 为 `NVMTL4ArgumentTable` 增加非空位掩码（`uint64_t _bMask/_tMask[4]/_sMask` + `__builtin_ctzll` 跳空槽）、每槽版本号（`_bVer/_tVer/_sVer` 增量推表）与同值 setter 短路；
    2. 槽级解析结果在 setter 中填充为 ARC 安全的 `__weak` 缓存（带 `nvmtl_m4_epoch` 与 `[base, end)` 区间校验，同缓冲 ring-buffer 偏移更新完全免 `nvmtl_m4_lock` 与 `nvmtl_resid_lock`；推表期只读，多线程并发共享同一静态表零数据竞争）；
    3. `nvmtl_m4_ranges` 维护同步 C 数组 `nvmtl_m4_centries` 消除二分查找中的 ObjC/ARC 开销；`NVMTL4RenderEncoder` 增加索引缓冲 1 槽 MRU 缓存，同表重绑不再清零增量状态。
  - **实机 A/B 验收（7G100 + macOS 26.7.3，[test_metal4.m](ls-metal-plugin/test_metal4.m)）**：
    - **Compute 20,000 次单槽修改推表（16B+32T+8S）**：`740.6 ms`（`37.03 us/dispatch`）→ **`194.7 ms`（`9.73 us/dispatch`，3.8–4.1× 提速 / -74%）**；
    - **Render 10,000 次索引绘制 + V/F 推表（32B+32T+4S）**：`155.1 ms`（`15.51 us/draw`）→ **`10.67 ms`（`1.07 us/draw`，14.5–16.1× 提速 / -93.1%）**。

- [x] **Metal 4 热路径优化 B：消除队列级 `waitForEvent:` 空 CB 提交、`NVMTL4ComputeEncoder` 零堆分配与 `allocatedSize`（2026-12-09 纯用户态实机验通 ✅）**
  - **实现**（[NVMTLMetal4.m](ls-metal-plugin/src/NVMTLMetal4.m)、[NVMTLEventSync.m](ls-metal-plugin/src/NVMTLEventSync.m)、[NVMTLObjects.h](ls-metal-plugin/src/NVMTLObjects.h)）：
    1. `NVMTL4Queue` 将 `waitForEvent:value:` 暂存并通过 `nvmtlPrependWait:value:` 合并至下一次 `commit:` 首个真实 CB 头部（遇 `signalEvent:` / `signalDrawable:` 自动冲刷无死锁，并对已触发事件镜像 `G79C_WAITHELD` 直通，保持 `nvmtl_gsub_ahead_pass()` 流水线不阻塞）；
    2. `NVMTL4ComputeEncoder` 以定长 C 数组替换 `NSMutableDictionary *_tg`，以静态 `SEL` 指针直比替换 `NSStringFromSelector` + `NSSet` 查找；`NVMTL4Allocator` 补齐 `allocatedSize`（`0 -> 5120 -> reset 0`）统计；
    3. （架构实查记录：底层 `VkCommandPool` 已由 `nvmtl_vk.c` `nvmtl_keep_pool_pop()` 全局池化复用；真实硬件拷贝并行留待 P2 用户态 Ring1 GCE 独立传输环 `QF[1]`。）
  - **实机 A/B 验收**：GPU-to-GPU `signalEvent → waitForEvent → commit`（200 轮）平均耗时 **`87.8 ms → 63.2 ms`（-28.0%，抖动大幅收敛）**；`--ws-preflight` **9/9 ALL PASS (`1337.8 FPS`)**，`mhb_pf=0 / mhb_cl_ill=0 / reset_count=0`。

- [ ] **Metal 4 特性补全 C（低优先级 / 暂缓）：7G100 光追（`buildAccelerationStructure:`）**
  - **说明**：7G100 无专用硬件光追核心（RT Core），尽管 `libvulkan_gf.so` 暴露了软件/驱动侧光追扩展（`supportsRaytracing=1`），但实跑存在潜在 GPU hang 风险；按用户决策暂缓，优先保留高确定性纯用户态与显存/视频收益项。

- [x] **Metal 4 特性补全 D：自研回归门禁、原生 MetalFX 实机验收与 `Suspending / Resuming`（2026-12-09 全部实机验通 ✅）**
  - **多线程渲染 Pass（✅ 已完成于 `0a552c7`）**：已修复 `MTL4CommitOptions` 回调 SIGBUS 并补齐 `MTL4RenderEncoderOptionSuspending | MTL4RenderEncoderOptionResuming`（3 段拆分渲染通道像素精确通过）。
  - **Metal 4 实机自研回归与基准测试集（✅ 已新增 [ls-metal-plugin/test_metal4.m](ls-metal-plugin/test_metal4.m)）**：覆盖 `MTL4CommandQueue` / `Allocator` / `CommandBuffer` / `ArgumentTable`（单槽增量 + 切表 + 4 线程并发只读共享） / `Compiler`（同步 + 异步 `MTL4CompilerTask` + 函数常量特化） / `CounterHeap` 时间戳 / `Suspending+Resuming` / 统一 Compute+Blit+Threadgroup 内存交错 / `waitForEvent` 多重 FIFO 合并 / `MTL4CommitOptions` 回调，连续 3 轮 **`20 PASS, 0 FAIL, 1 SKIP`** 零抖动。
  - **Apple 原生 MetalFX 实机实测（✅ 2026-12-09 7G100 + macOS 26.7.3）**：
    - `MTLFXSpatialScaler`（640×360 → 1280×720，`_MFXSpatialScalingEffectEFFECT_NAME_V1`）：像素精确通过（`BGRA=130,140,200,255`），**`0.30–0.32 ms/frame`**；
    - `MTLFXTemporalScaler`（640×360 → 1280×720，`_MFXTemporalScalingEffectNRS`）：像素精确通过，**`13.66–15.08 ms/frame`**；
    - `MTL4FXSpatialScaler`（Metal 4 `newSpatialScalerWithDevice:compiler:` + `MTL4CommandBuffer`）：像素精确通过；
    - `MTL4FXTemporalScaler`：系统尝试加载 Apple Neural Engine 专有包 `/System/Library/Frameworks/MetalFX.framework/Resources/brnet_ane.mtlpackage`（Apple Silicon 专用），自动跳过属平台预期。
  - （注：`MTL4Archive` / `MTL4BinaryFunction` 针对 Apple 私有 GPU 二进制 ISA，本驱动走 AIR → SPIR-V → `libSC.so` 磁盘缓存，暂无需实现。）

---

## 4. P1 — macOS 26 Tahoe「Liquid Glass」桌面合成专项优化

- [x] **Tahoe 液态玻璃（Liquid Glass）`WindowServer` 实机全链路画像（2026-12-08 `sysctl` + `nvmtl_ws_diag` + 5 秒 `sample WindowServer` 全部完成！）**
  - **好消息（大表面零拷贝 100% 命中，无 CPU 回读退化）**：
    - 12 秒哨兵报告（`/tmp/nvmtl_ws_diag` → `/tmp/nvmtl_ws_fused_report.txt`）：`vramOn_skip = 1,226`、`scanout_ok = 99`，仅有 3 次 `< 256 KiB` 小表面（`38×30`、`320×60`，合计 `0.1 MB` / `0.4 ms`）走 CPU 回读；
    - 5.02 秒实机差分：`zc_blits = +164/164 (100%)`（`zc_blits_tiled = +161` = `98.2%`），`pageoffs = +0`，`pub_cache_misses = 0`、`pub_cache_invs = 0`。Tahoe 的 4K/2K 液态玻璃中间 `DisplaySurface` 全部命中 `NVMTL_WS_RT_SHARE` 2D Tiled 共享显存。
  - **5 秒 `sudo sample WindowServer 5`（`/tmp/ws-tahoe-sample.txt`，开机 43 分钟，Physical footprint `1.5G` / peak `1.7G`）完整热点排序**：
    - `ws_main_thread` 共 `3,945` samples（其中 `745` 为空闲 `mach_msg`，**活跃/阻塞 `3,200` samples = `81.1%` 忙碌**），实测暴露出 **5 个独立真瓶颈**（优先级远不同于仅看内核计数器时的直觉）：
    1. **#1（`1,402` samples / 占 `ws_main_thread` 活跃时间 `43.8%`）：`nvmtl_surface_in_for_cb` → `-[NVMTLTexture nvmtlSurfaceIn]`**（由 `CA::OGL::render_contents_background -> setFragmentTexture:atIndex:` 触发）
       - **`751` samples** 卡在 `IOSurfaceClientLock -> iokit_user_client_trap`（锁客户端 `IOSurface` 触发跨卡/客户端 pageoff 同步 —— 首要嫌疑是当前**双卡 AMD RX 6600 + 7G100 共存**或某非共享客户端如 `Android Studio`（`101.0 ms/s` GPU）迫使 7G100 走 CPU 上传路径）；
       - **`604` samples 纯 CPU 叶子**直接烧在 `nvmtl_vk_image_write`（`+848,+854`，内联 `nvmtl_copy_surface_stream`，`ls-metal-plugin/src/nvmtl_vk.c:9731-9754, 9939-9941`）：一方面 `WindowServer` 强制禁用了 `nvmtl_async_surface_upload()`（`nvmtl_vk.c:9918`），另一方面 `row_bytes != tight` 时每行调用一次 `nvmtl_copy_surface_stream`，**每行执行 2 条 `_mm_mfence()`**，且仅用 128-bit SSE4.1 `_mm_stream_load_si128` 而非 AVX2 256-bit。
    2. **#2（`450` samples / `14.1%` 活跃）：`-[NVMTLCommandBuffer commitAndWaitUntilSubmitted]` → `waitUntilCompleted`（`443` samples，`__psynch_cvwait`）**
       - 源码定位：`ls-metal-plugin/src/NVMTLObjects.m:7916-7923` —— `if (ws && !nvmtl_ws_kernel_waits()) [self waitUntilCompleted]; else [self waitUntilScheduled];`。7G100 尚未接入 `nvmtl_ws_kernel_waits`，导致每次 `MetalContext::Flush` 都把 `ws_main_thread` 死等至 GPU 完成。
    3. **#3（`409` samples / `12.8%` 活跃 + 内核 Ring1 85% 负载）：`libvulkan_gf.so` 内部 + 瞬态纹理高频创建/销毁**
       - ELF 无 unwind 信息的 `409` samples 包含 `b_drmSyncobjWait`（`117`）、`b_drmCommandWriteRead`（`124`）及内部 CPU（`~168`）；
       - 与 5.02 秒内核差分直接印证：`cf_allocs` / `cf_clears` 飙升 **`+186.1/s`**（累计 `394,778` 次，活跃仅 `2,190` 个，`CF_TRACE` **8/8 来自 `pid=223 WindowServer`**，尺寸 `64 KiB` ×4、`1.375–1.625 MiB` ×3、`15.75 MiB` ×1），导致 `gce_blits = +218.8/s`（**85%** 耗在 CF `auto_clear`）、`irq_phb = +4,328/s`、`syncobj_waits = +1,370/s`、`sched_throttles = +40.4/s`。
    4. **#4（重大隐性 O(N²) CPU + 无限内存泄漏 Bug！开机仅 43 分钟已占 `80` samples 纯 CPU 叶子，且随运行时间持续恶化）：`nvmtl_commit_image + 367, +370`**
       - 反汇编 `NVMTLDriver` 精确命中 `_nvmtl_commit_image` `0xd794f` (`+367`) / `0xd7952` (`+370`) —— 即 **`nvmtl_mm_by_mem(&g_mm, bmem)`（`ls-metal-plugin/src/nvmtl_mem.h:32-37`）**！
       - 原有代码仅给 `g_im`（`nvmtl_slots.h:27-30`）和 `g_vw` 加了哈希索引，**遗漏了 `g_mm`**；且 `nvmtl_vk_image_create_tiled_share` 绕过 `nvmtl_mm_add` 直接分配内存，导致每次 `nvmtl_commit_image` 在同时持有 `g_sl_lock` + `g_mm_lock` 下**从头到尾线性扫描整个永不裁剪的 `g_mm` 数组**；
       - 更严重的是 `g_mm`、`g_im`、`g_vw` 均为**永不释放的 append-only 故障诊断表**：按 Tahoe `WindowServer` `+186` 纹理/秒（~67 万/小时）推算，三张表持续泄漏内存（直接推高 `WindowServer` RSS 至 `1.5–1.7 GB`），且 `g_mm` 扫描耗时会随开机时长线性膨胀至拖垮桌面！
    5. **#5（后台编译线程 `Thread_82691` `701` samples + `nvmtl-translate` `667` samples）：Tahoe Liquid Glass 冷着色器翻译**
       - 由 `CA::OGL::MetalContext::dispatch_async_pipeline -> load_shader_function -> nvmtl_translate_with_fc_cached` 异步触发（不阻塞 `ws_main_thread`，但吃掉约 13% 单核 CPU，Top-of-stack 前 35 项中有 **15 项**在 `libnvmtl_translate.dylib` 的 `inline_pointer_select_consumers` / `try_inline` / `memchr_aligned`）；
       - 同时 `/Library/GPUBundles/nvmtl/{aircache,spvcache}` 当前为 `0 B`（未运行 `prewarm_vt_cache` 预热），只读沙箱进程共享缓存为空。

- [x] **P1-1（2026-12-08 已修复并实机验收，`NVMTLDriver A0AD44D1`！）：根治 `g_mm` O(N²) 线性扫描与 `g_mm`/`g_im`/`g_vw`/`g_lv` 长生命周期内存泄漏**
  - **依据**：`_nvmtl_commit_image` 反汇编 `0xd794f`/`0xd7952` + `ls-metal-plugin/src/nvmtl_mem.h:22-42` + `ls-metal-plugin/src/nvmtl_slots.h:25-125` + `ls-metal-plugin/src/nvmtl_live.h:23-66`。
  - **实现**：
    1. [nvmtl_mem.h](ls-metal-plugin/src/nvmtl_mem.h)：给 `nvmtl_mm_state`（`g_mm`）补齐 `16384` 桶 SplitMix64 哈希索引（`heads[]` + `chain`，不增加结构体体积），`nvmtl_mm_by_mem()` 由 O(N) 降为 O(1)；增加原地保序压缩 `nvmtl_mm_compact()`（已死达 `16384` 时保留 100% 存活 + 最近 64 submit 内死亡及最新 `8192` 条历史并重建哈希链）；
    2. [nvmtl_slots.h](ls-metal-plugin/src/nvmtl_slots.h)：给 `g_im` / `g_vw` 增加同类有界保序压缩，并补齐 `nvmtl_im_add()` 槽位零初始化；
    3. [nvmtl_live.h](ls-metal-plugin/src/nvmtl_live.h)：对超过 `16384` 条已死记录做保句柄 FIFO 复用，修正 `nvmtl_lv_find_ever()` 按存活/最新 `seq` 选取。
  - **验收**：20 万次压力单测全过（`cap` 均封顶 `32768`，50 万次 `g_mm` 未命中查找仅 `5.30 ms`）；`MacOSX15.4.sdk` / `MacOSX26.2.sdk` / `MacOSX26.5.sdk` 三 SDK 均 **0 告警 0 错误**；`_nvmtl_commit_image` 反汇编确认已变为 O(1) 哈希查表；热装 `NVMTLDriver`（UUID `A0AD44D1-3B17-399F-AC9A-1297BDAA56D3`）后 `stage2_metal_test --ws-preflight` **9/9 ALL PASS (`[WS-5] 3240.4 FPS`)**，`mhb_pf=0`、`mhb_cl_ill=0`、`reset_count=0`。

- [x] **P1-2（2026-12-09 已归因修复并实机验收，`NVMTLDriver 8ED20F35`！）：定位 `nvmtlSurfaceIn` 触发源并升级 2D AVX2 非时态多线程上传**
  - **依据与源头实锤**：`sample WindowServer` `IOSurfaceClientLock`（`751`）+ `nvmtl_vk_image_write +848/+854`（`604`）；`ioreg` 实测确认双卡环境下 `Google Chrome`、`WebKit/Safari`、`WeChat`、`Antigravity` 的 `CommandQueue` 跑在 `AMDRadeonX6000`（RX 6600，因 `MTLCopyAllDevices()[0]`），其窗口显示在 7G100 4K@120Hz 主屏时每帧触发跨卡 `IOSurfaceClientLock`（page-off）+ CPU 拷贝上传。
  - **实现**：
    1. [nvmtl_vk.c](ls-metal-plugin/src/nvmtl_vk.c#L9731-L9882)：将 `nvmtl_copy_surface_stream` 升级为 `nvmtl_copy_surface_2d`（同时服务 `nvmtl_vk_image_write` 与 `nvmtl_vk_image_write_region_level_layer`）——运行期按 CPU 自动分派 **AVX2 256-bit `vmovntdqa + vmovntdq`**（`>= 256 KiB` 旁路 L3 缓存、消除写分配 RFO 回读）→ SSE4.1 → `memcpy`；将 `_mm_mfence()` 从逐行循环外提到每条带首尾各 1 次；对 `>= 2 MiB`（`>= 1080p/2K/4K`）大表面默认启用 **4 路 GCD (`QOS_CLASS_USER_INTERACTIVE`) 并行分条带拷贝**（保留 `NVMTL_NO_MT_UPLOAD=1` 回退开关）；
    2. [NVMTLEventSync.m](ls-metal-plugin/src/NVMTLEventSync.m#L55-L215) & [NVMTLObjects.m](ls-metal-plugin/src/NVMTLObjects.m#L1676-L1755)：扩展 `/tmp/nvmtl_ws_diag`（未开启零开销），同步统计 `SurfaceIn` 各分辨率/格式桶的 `lock_ms` 与 `upload_ms`。
  - **验收**：2,930 组对齐/奇偶行宽/strided/多线程逐字节单测全过；本机 i9-12900K 33 MB 4K 拷贝吞吐由 `10.0–13.0 GB/s` 升至 **`33.7 GB/s`（`0.99 ms/f`，提速 2.6–3.4×）**；`MacOSX15.4.sdk` / `MacOSX26.2.sdk` / `MacOSX26.5.sdk` 三 SDK 均 **0 告警 0 错误**；热装 `NVMTLDriver`（UUID `8ED20F35-759D-3E78-89B2-A73B8A60D6C2`）后 `stage2_metal_test --ws-preflight` **9/9 ALL PASS (`[WS-5] 2255.8 FPS`)**，真实 **4K strided (`row=15424`) `IOSurface`→7G100 全链路端到端上传**实测 **`3.35 ms/f`（`298.4 FPS`、`9.90 GB/s`，vs 1T-AVX2 `4.37 ms/f` +30%，像素逐字节精确）**，`mhb_pf=0`、`mhb_cl_ill=0`、`reset_count=0`。

- [x] **P1-3（`450` samples / `14.1%` `ws_main_thread`，跨 macOS 15 & 26 通用）：接入 7G100 `nvmtl_ws_kernel_waits`（2026-12-09 `LsAccel 1.1.15` + `LsDRM 1.3.52` + `NVMTLDriver 6B7344A3` 已冷启动实机验通！）**
  - **依据**：`ls-metal-plugin/src/NVMTLObjects.m:7988-7995`（`commitAndWaitUntilSubmitted` 原因 `!nvmtl_ws_kernel_waits()` 退化为 `waitUntilCompleted` 阻塞 `443/450` samples）、`NVMTLEventSync.m:400-585,758-778`、`ls-accel/lsaccel.cpp` 与参考实现 `nvidia-macos-driver/kexts/NVRM/accel/nvrm-accel.cpp:882-886,1748-1843,2131-2148,2273-2294`。
  - **实现（零 `LsGopFB` 改动，不混入异步 `performTransaction`，一次只引入一个未知）**：
    1. [ls_surfgpu.h](ls-accel/ls_surfgpu.h) & [lsaccel.cpp](ls-accel/lsaccel.cpp)（**`LsAccel.kext 1.1.15`**，UUID **`4A5C7E49-8DF4-3599-B759-046642FB55BA`**）：① `start()` 在未设 `-lssurfgpuoff` 时发布 `NVAccelSurfaceWait = 1`；② `callPlatformFunction(LS_ACCEL_SURF_DIRTY)` 接入 `GPU_MARK`（bit31），仅放行 `proc_selfname == "WindowServer"`，支持 `surface_id=0` 探测，维护 32 槽独立锁 `gSurfPendLock`（绝不与 IOAccel 家族锁 / `LsDRM gLock` 嵌套），`100 ms` `IOLockSleepDeadline` 兜底；③ 在 `LsVkDisplayPipe::performTransaction()`（`waitFlipReady` 后、`blitSurface`/CPU 拷贝前）及 `LsVkResource::pageoff()`（仅 `valid[6] & 1` 共享显存脏页）调用 `lsSurfWaitReady(sid)`；④ 新增 5 项 `debug.lsaccel_surface_gpu_{on,marks,waits,timeouts,wait_max_us}` sysctl（切 `=0` 立即清空并唤醒全部等待线程）；
    2. [lsdrm.cpp](ls-drm/lsdrm.cpp)（**`LsDRM.kext 1.3.52`**，UUID **`E2A23ECB-1B28-3A5E-83B5-6B29FBCB27CF`**）：`lsdrm_handle_surf_dirty()` 识别 `GPU_MARK`（bit31），即使 `surfshare=0` 也透传给 `LsVkAccel`，返回后直接 `return 0` 不拿 `gLock`、不把 `pending` 位误当 `plane=1` 传给 `ls_render_surf_note_dirty`；
    3. [drm_backend.c](ls-vk-bridge/drm_backend.c#L1045-L1059)（**`libvulkan_lisuan.dylib`**，UUID **`8886681E-B901-308B-8FB0-6F62B8C3AEBF`**）：`ls_nvk_surface_dirty` 放行 `GPU_MARK` + `surfaceID=0` 探测请求；
    4. [nvmtl_vk.c](ls-metal-plugin/src/nvmtl_vk.c#L3250-L3264) & [NVMTLEventSync.m](ls-metal-plugin/src/NVMTLEventSync.m#L270-L320,L468-L635,L758-L778,L1360-L1372)（**`NVMTLDriver.bundle`**，UUID **`6B7344A3-9C35-3BC3-96BE-A1CF0F7AFA01`**）：① `nvmtl_vk_accel_surface_wait()` 补充回退匹配 `LsVkAccel`；② `nvmtl_ws_part_landed` 对 7G100 Stage 5B 融合零拷贝扫出（`fo.kind == 2`，仅做 `LS_DRM_IOCTL_SURF_PUBLISH`、不拿 `IOSurfaceLock`）在释放 `GPU_MARK` 之前完成发布避免扫出竞态，而 `holds->dirtied`（`surfshare` 2D Tiled）与 `fo.kind == 1`/CPU 回读保持“先放 `GPU_MARK` 再发布（含复用 `part` 融合回读）”的无死锁顺序；③ 修复 `nvmtlSealPartWithSignal`（`NVMTLEventSync.m:771`）历史遗留 `(isLisuan && r->_surf)` 强制 `_scheduleAfterPublish=YES` 拦截为 `(isLisuan && !wsKernelWaits && r->_surf)`，使 `WindowServer` 真正经 `waitUntilScheduled` 提前返回（普通 App、`surface_gpu_on=0` 与双平面 NV12 录屏保持原延迟行为）。
  - **实机与离线验收（全通 ✅）**：
    - 离线：`test_surfgpu_offline` 4/4 PASS + `test_lograte` 8/8 PASS；`MacOSX15.4.sdk` / `MacOSX26.2.sdk` / `MacOSX26.5.sdk` 三 SDK 均 0 告警 0 错误；`kmutil libraries` 对 `KDK_26.7.3_25G342.kdk` 零缺失符号；
    - 实机（纯单卡 7G100，4K@120Hz + 2K@60Hz 双屏，`macOS 26.7.3`）：`NVAccelSurfaceWait=1`，累计 `frames_ok=16,405`、`surface_gpu_marks=87,795`、**`surface_gpu_waits=9,812`**（稳态 `+1,154` 帧 / `+611` 次内核等待下 **`timeouts=+0`**、`hwblits=+1,154/1,154 (100%)`、`zc_blits=+1,153/1,154 (99.9%)`），`pageoff_ok=317/317 (fail=0)`、`zc_seed_drops=0`、`mhb_pf=0`、`mhb_cl_ill=0`、`stage2_metal_test --ws-preflight` **9/9 ALL PASS (`[WS-5] 1923–3081 FPS`)**、`43 °C / 57 W`；唯一 1 次 `100 ms` 兜底超时发生在无关的 `Blender` GPU 挂死自恢复期间（`last_guilty=Blender`），桌面零卡死无缝恢复；
    - **5 秒 `sample WindowServer` 前后对比（`/tmp/ws-tahoe-sample.txt` → `/tmp/ws-p1-3.txt`，`ws_main_thread`）**：
      - `waitUntilCompleted`：**`443 → 0` samples（-100% 清零）**，`commitAndWaitUntilSubmitted` 总计 **`450 → 109` samples（-75.8%**：`81` `waitUntilScheduled` + `28` `commit`）；
      - 叠加 P1-1 / P1-2 / P1-4 + 纯单卡：`nvmtlSurfaceIn` **`1,402 → 41`（-97.1%**：Lock `751 → 5`、拷贝 `604 → 9`），`nvmtl_commit_image` **`80 → 0`（-100%）**，`libvulkan_gf.so` 无栈阻塞 **`409 → ~145`（-64.5%）**，`ws_main_thread` 纯空闲余量（`mach_msg`）由 **`745 / 3,945 (18.9%)` 翻倍至 `1,495 / 3,908 (38.3%)`**，剩余主体已是苹果原生 `QuartzCore`（`prepare_coreanimation 944`、`CompositorMetal::composite 553`）；
      - **关键实测发现**：`IOAccelDisplayPipeTransactionBegin (4)` + `TransactionEnd (5)` 合计仅 **`9` samples（`0.23%`）**，`IOAcceleratorFamily2` 已异步把 `performTransaction()`（含 `lsSurfWaitReady` + `waitFlipReady` + `blitSurface`）移出 `ws_main_thread`，因此 **本版 `LsAccel 1.1.15` 已基本吃满主线程解放收益，无需急于引入高风险的 `LsAccel 1.1.16` 异步 `performTransaction`**。

- [x] **P1-4（2026-12-09 已实现、修复实盘 `g_cmd_begun` 泄漏并全项验收，`NVMTLDriver DA408247`！）：`NVMTLDriver` 整图 LRU 瞬态纹理回收池 `g_ipark`（纯用户态，免重启）**
  - **依据**：`CF_TRACE` 8/8 来自 `pid=223 WindowServer`，`cf_allocs +186.1/s`、`gce_blits +218.8/s`（85% 耗在 CF `auto_clear`）；现有 `NVMTL_IMAGE_POOL` 为显存子分配不适配 7G100 每 BO 独立 CF/DCC 单元；[nvmtl_vk.c](ls-metal-plugin/src/nvmtl_vk.c#L1892-L2066) / [NVMTLDevice.m](ls-metal-plugin/src/NVMTLDevice.m#L1567,L1927)。
  - **实现**：
    1. [nvmtl_vk.h](ls-metal-plugin/src/nvmtl_vk.h#L38-L40) & [nvmtl_vk.c](ls-metal-plugin/src/nvmtl_vk.c#L1892-L2066,L3032-L3105,L9605-L9611)：新增整图 LRU 回收池 `g_ipark`（上限 `128` 张 / `128 MiB`，单张 `<= 32 MiB`，闲置 `5 s` 自动超时释放，VRAM 触墙时 `ipark_drain()` 立即整池归还，`NVMTL_NO_IMGPARK=1` 急停开关）；整套保留 `(VkImage, VkDeviceMemory, VkImageView)` 与 7G100 CF/DCC 单元，同时覆盖私有 `newTextureWithDescriptor:` 与非 surfshare `IOSurface` 2D 纹理（自动排除 `placed`/`tiled_share`/depth/MSAA/sparse/`viewStorage`/sysmem），按 `(w, h, vkfmt, bpp, a8, storage)` 精确匹配复用，并严格以 `parked_seq <= g_cmd_finished_seq` 作为 GPU 退休门禁（复用前必等所有在途/已开启 CB 退休，优先淘汰已退休老项）；
    2. **同步根治实盘上游 `g_cmd_begun` 计数泄漏**（[nvmtl_vk.h](ls-metal-plugin/src/nvmtl_vk.h#L157)、[nvmtl_vk.c](ls-metal-plugin/src/nvmtl_vk.c#L8099-L8101,L9104,L9351-L9353)）：单卡 `WindowServer` 实时 `/tmp/nvmtl_ws_diag` 暴露 `# ImagePark` 命中率仅 `0.1%`（`parked=30566 reused=37 evicted=30465`），根因为 `nvmtl_vk_pre_open()` 为 Managed buffer prologue CB（`pre->cb`）执行 `nvmtl_vk_cmd_begin()`（`g_cmd_begun++`），但 `nvmtl_vk_submit_begin_at()` 合并提交 `pre->cb + c->cb` 时仅调用一次 `nvmtl_life_submit()`，导致每帧永久泄漏 `pending += 1`、将 `parked_seq` 推到比 `g_cmd_finished_seq` 超前数千而锁死复用；引入 `nvk_cmdbuf.life_open` 标志统一配平所有 CB（主 CB / `pre->cb` / `r->reset` / 异常 retire）；
    3. [NVMTLEventSync.m](ls-metal-plugin/src/NVMTLEventSync.m#L126-L135)：`/tmp/nvmtl_ws_fused_report.txt` 追加 `# ImagePark (parked/reused/evicted/drained/held/MB pending=)` 诊断行。
  - **验收**：`MacOSX15.4.sdk` / `MacOSX26.2.sdk` / `MacOSX26.5.sdk` 三 SDK 均 **0 告警 0 错误**；热装 `NVMTLDriver`（初版 `D877FE79` → 修复泄漏版 **`DA408247-AF5D-3A76-830D-BEB9DD123D4B`**）后纯单卡 7G100 验证：
    - **Prologue 泄漏复现与回归验证**（100 帧 Managed buffer `didModifyRange:` + 瞬态 `512×512` RT）：修复前 `D877FE79` 为 `begun=200 submitted=100 abandoned=0 -> leaked pending=100`、`reused=49/100`、`held=51 (51.0 MB)`；修复后 `DA408247` 变为 **`begun=200 submitted=100 abandoned=100 -> leaked pending=0`、`reused=99/100 (99.0%)`、`held=1 (1.0 MB)`**；
    - `stage2_metal_test --ws-preflight` **9/9 ALL PASS**（单卡 7G100 `[WS-5] 1798.1 FPS`，`failures=0`）；
    - 瞬态纹理 A/B 压测（Phase 1：100 帧 × 3 张 `128×128` + `768×512` + `2560×1600` = 300 次创建/销毁）：`NVMTL_NO_IMGPARK=1` 为 `1.663 ms/f (601.2 FPS)`、`cf_allocs=379`、`gce_blits=388` → **`g_ipark` 默认开启降至 `0.757 ms/f (1321.0 FPS，提速 2.20×)`、`cf_allocs=13 (-96.6%)`、`gce_blits=17 (-95.6%)`**，像素逐帧 `PASS (0 mismatches)`；
    - 3-CB 异步在途压测（Phase 2：90 帧 `1024×1024`，深度 3）：`0.336 ms/f (2972.1 FPS)` / `cf_allocs=97` → **`0.203 ms/f (4914.8 FPS，提速 1.66×)` / `cf_allocs=24 (-75.3%)`**，总复用命中 **`385/393 (98.0%)`**，像素 `PASS (0 mismatches)`；
    - 预算与 TTL 实测：推入 `160 MB` 异尺寸纹理触发 LRU 淘汰并严守 `119.0 MB <= 128 MB`，闲置 `5.2 s` 后全部超时归还至 `0.02 MB`；内核全程 **`mhb_pf=0`、`mhb_cl_ill=0`、`reset_count=0`**；
    - **2026-12-09 深度收尾升级（`NVMTLDriver 1F16BA30-8264-339B-B974-8C1941AACDCF`，三 SDK 零告警编译并实机前后对比验通 ✅）**：
      - 新增默认零开销的 `/tmp/nvmtl_ws_diag` 只读探针（`AllocProbe` / `SyncWaitProbe` / `ImageParkProbe`，[nvmtl_vk.c](ls-metal-plugin/src/nvmtl_vk.c) + [NVMTLEventSync.m](ls-metal-plugin/src/NVMTLEventSync.m)），精准捕获剩余 `ws_main_thread` 开销来自 `g_ipark` 128 槽顶棚 / 多 mip 跳过（`70` 次 / `20.75 ms`）及 `WindowServer` 同步 `surface upload`（`139` 次 / `41.03 ms`，86 次为 `64×64` 小图标）；
      - 将 `g_ipark` 扩至 **`256 槽 / 256 MB`**（16 槽低栈分批淘汰/drain）并支持 **2D 多 mip 纹理精确复用**；同时对 7G100 `WindowServer` 放开 `nvmtl_async_surface_upload()`（带 `NVMTL_ASYNC_SURFACE_UPLOAD=0` 急停），新增引用计数后台回收队列 `nvmtl.upreap`（2,000 轮并发单测全通，即时归还 `g_up_pool` 槽位零钉死）并在 `scanout_fuse_begin` / `readback_fuse_begin` / `image_read_host` 补齐上传屏障；
      - **5 秒实机前后对比（`9C9A360E` → `1F16BA30`）**：`ImagePark` 命中率由 **`77.1% (236/306)` 升至 `98.1% (1,079/1,100)`**（`skip_shape` **`35 → 0`**），`nvmtl_vk_alloc_image_mem/colour` 由 `70 次 / 105.8 MB / 20.75 ms` 降至 **`21 次 / 5.42 MB (-94.9%) / 4.98 ms (-76.0%)`**，稳态内核 `cf_allocs` 压至 **`4.0/s`（较最初 `186.1/s` 降 `97.9%`）**；`ws_main_thread` 的 `surface upload` 同步围栏由 **`41.03 ms (139 次) → 0.00 ms (0 次, -100%)`**（`704` 次上传全部转由 `nvmtl.upreap` 后台回收、`nvmtl_rb_alloc_raw = 0` 零 staging 泄漏），`64×64` 单次上传主线程耗时由 **`0.50 ms → 0.06 ms`（提速 8.3×）**；`zc_blits = 6,373/6,373 (100%)`、`pageoff_ok = 346/346 (fail=0)`、`mhb_pf = 0`、`mhb_cl_ill = 0`、`reset_count = 0`，`--ws-preflight` **9/9 ALL PASS**。

- [x] **P1-5（2026-12-09 已完成预热验收 ✅）：消除后台着色器冷译与只读沙箱重复翻译（`prewarm_vt_cache`）**
  - 已编译并运行 `ls-metal-plugin/build/prewarm_vt_cache`，`/Library/GPUBundles/nvmtl/{aircache,spvcache}` 已填充至 **`16 MiB`（13 个文件）+ `2.7 MiB`（36 个文件）**；`/tmp/ws-p1-3.txt` 5 秒 `WindowServer` 采样中全进程 `nvmtl_translate` 已由基线的 `667` samples 降至几乎归零。

---

## 5. P2 — 跨 macOS 15 / 26 通用硬件引擎深度挖掘

> 以下项目继承自 [Lisuan-待办与优化清单.md](Lisuan-待办与优化清单.md#L249-L269)，在 macOS 26.5.2（Metal 4 + Tahoe）下收益更大，按价值排序推进：

- [ ] **用户态 Ring1 GCE 独立硬件拷贝环（`QF[1]`，`VK_QUEUE_TRANSFER_BIT`）**
  - 内核 `LsDRM` 在 `LS_GF_CS` 尊重用户态 `ctx->rb_index == RB_INDEX_GCE (1)` 并跨 Ring0/Ring1 维护 syncobj fence；
  - **2026-12-14 源码安全与收益评估**：桌面/WebGL/常规 Metal 收益仅 `0%–2%` 且 `NVMTLDriver` 全套 28+ 资源与 `nvmtl_hazard.h` 均基于单队列 `EXCLUSIVE` 构造（切 `CONCURRENT` 恐损 DCC，做 QFOT 风险极高），**不建议改 `NVMTLDriver`**；若未来用于原生 Vulkan / `kudacc-vk` / 混合内存大模型双流 PCIe 预取（`+15%–45%`），可单做纯内核 Phase A（须补齐 `wait_objects`、双环 syncobj、per-ring TLB 脏位、`last_ring1_fence`/Hang 归因与 Ring1 给 `WindowServer` 120Hz 扫出让行 5 项硬前置，配 `debug.lsdrm_user_gce=0/1` 热开关）。
- [x] **显存满载跨进程自动换出与按需换入（Ring1 GCE Eviction，2026-12-09 `LsDRM 1.3.54` 冷启动实机验通 ✅）**
  - **依据**：Linux 官方驱动 `lisuan_gem.c:532,656,1313,1973-2180` + `gf_trans.c:93-159` + 实机 `debug.lsdrm_cf_probe`（`9,502/9,502` 高端显存分配全带 `compressFormat=0xFF, cf_has_node=1`）。
  - **实现**（[`ls-drm/ls_render_core.c`](ls-drm/ls_render_core.c)、[`ls-drm/ls_render_core.h`](ls-drm/ls_render_core.h)、[`ls-drm/lsdrm.cpp`](ls-drm/lsdrm.cpp)，`LsDRM.kext 1.3.54` `UUID=9044D47E-BC24-3A41-ADA0-7150C4B32716`，macOS 26 & `MacOSX15.4.sdk` 零警告、`test_render_core_offline` `CHECK A..AB` **28/28 PASS**）：
    1. 复用已过 S3 验通的 `ls_render_s3_dma_chunk()`（Ring1 GCE DMA + GL2 flush），按进程 LRU 自动将闲置后台进程的高端显存 BO（含 `cf_has_node==1` 延迟/硬件压缩 BO，保持其 `[cf_cell_start..+cf_cell_count)` 在独立 80 MiB CF/CL 池不动）换出至 host SysMem 并释放 High VRAM，保留 `gpu_va`；严格豁免 `WindowServer`、`shared_slot != 0`、VPU-pin 与在途 Ring0/Ring1；为 `WindowServer` 保留默认 `256 MiB` 余量；
    2. 后台进程唤醒提交 `LS_GF_CS` / `MAP_VA` / VPU pin 时自动经 Ring1 GCE 换回 High VRAM（带 CF 的 BO 严禁降级 SysMem，仅回 High VRAM 或 BAR0），支持 `debug.lsdrm_evict_{en,reserve_mb,cnt,mb,restore_cnt,active_mb,fails}` 7 项 sysctl（`evict_en=0` 秒级热关）与 `-lsevictoff` 启动急停；
  - **实机验收（macOS 26.7.3 纯单卡 7G100，连续两轮双进程 `19×256 MiB Buffer + 8192×8192 256 MiB 压缩 Tiled Render Target = 5.0 GiB/进程`，叠加桌面合计 `~14 GiB` 工作集）**：
    - 累计 Ring1 GCE 换出 **`97 BOs / 12,191 MiB (~11.9 GiB)`**，按需换入 **`65 BOs`**（含真实桌面后台应用透明唤醒恢复）；
    - `ProcB` 高速显存命中由换出前 `9/20`（11 块掉到 `0.89 GB/s` SysMem）提升至 **`19/19`（`9.23..33.33 GB/s`，均速 `23.50 GB/s`，约 26× 提升）**；
    - 两进程两轮唤醒校验全部 **`bufErrs=0`（2×1,245,184 页）+ `texErrs=0`（2×67,108,864 像素）**，换回后显存带宽 **`49.79–78.42 GB/s`**；
    - 全程 **`mhb_pf=0`、`mhb_cl_ill=0`、`reset_count=0`、`banned_vms=0`、`syncobj_timeouts=0`**，退出后无显存/SysMem 泄漏，压测后 `--ws-preflight` **9/9 ALL PASS**、`test_metal4` **20/20 PASS**。
- [x] **共享 `IOSurface` 孤立 High-VRAM 自动回收 — 阶段 0 / 1 / 2 全部实机验通（2026-12-13 `LsDRM 1.3.58` + `LsAccel 1.1.22` ✅）**
  - **背景与实机归因（2026-12-13）**：实机排查 7G100 高显存占用（峰值 `10.56 GiB / 12 GiB`）证实并非僵尸进程泄漏（51/51 PID 均存活），而是后台 App 持有的内核 `kernel_pinned` 共享 `IOSurface` 长期不释放 High VRAM（例：Sourcetree 独占 `1,088` 张 / `4.0 GiB`，其中 `3.2 GiB` 在 macOS RAM 已标 `EMPTY`；DockHelper 占 `84` 张 / `1.8 GiB`）。常规空载开机即测得 `224–273` 张（`1,733–2,761 MiB`）共享 surface，其中 **`44–56` 张（`575–1,070 MiB`，占 ~25–37%）**已处于无任何进程映射 BO 的孤立态（`refcount == 1 && kernel_pinned == 1`）；实机 `vmmap` 进一步捕获 `Sourcetree`（`25` 张 `37.1 MiB`）与 `WebKit.GPU`（`50` 张 `68.6 MiB`）的 `WebKit LayerBacking` 均处于 `PURGE=V (resident=0K)`。
  - **分阶段实现（每步均有反汇编/实测依据，零新增外部缺失符号）**：
    1. **阶段 0（`a42c54b`，纯用户态）**：`libvulkan_lisuan.dylib`（`81568325`）+ `NVMTLDriver.bundle`（`BAD7A694`）透传 `SURF_OPEN_V2` 的 `LS_SURF_OPEN_OUT_CREATED`，新分配共享显存时自动使残留 `NVMTLVramAt:p0` 失效并保持 `gen` 单调递增，杜绝回收重开后跳过 SysMem 同步（`test_surfshare_2proc` Case 7 由 `4096/4096 FAIL → PASS`，14/14 全通）；
    2. **阶段 1（`f26fc67`，`LsDRM 1.3.57` + `LsAccel 1.1.21`）**：实现严格非阻塞的 `LS_DRM_UNPIN_FLAG_ORPHAN_ONLY` 回收通道（仅当 `kernel_pinned == 1 && refcount == 1` 且 Ring0/Ring1/writer/blit fence 全退休时释放，否则不睡眠直返 `-EBUSY`）与 8 项遥测/开关 sysctl；
    3. **阶段 2（`LsDRM 1.3.58` `64AF958A` + `LsAccel 1.1.22` `3BE5A5A0`）**：离线反汇编 `macOS 26.7.3` `BootKernelExtensions.kc` / `SystemKernelExtensions.kc` 实锤 `IOSurface::setPurgeable(Empty)` 在独显 `testb $0x4, 0xc(vidmem)` 分支跳过 `vidmem->setPurgeable(4)`，而 **`IOSurface::setPurgeable(Volatile)`（`state=1→3`）**直通虚函数 `LsVkVidMemory::setPurgeable(3, &old)`（`0x14b8af35`，校验 `%eax == 0`），且 `__ZTV16IOAccelVidMemory + 0x170` 逐字节指向 `IOAccelVidMemory::setPurgeable`（`0x14bbafc6`）。据此落地：① `LsDRM 1.3.58` 增加 `LS_DRM_UNPIN_FLAG_CHECK_WATERMARK` 水位门控（`debug.lsdrm_orphan_reclaim_hi_mb` 默认 `4096` MiB，低水位返回 `-EAGAIN` 保留缓存零重绘，`debug.lsdrm_orphan_hi_skips` 计数）与 `lsdrm_is_scanout_surf_locked()` / `sl.vramSurfs` 双重 scanout 豁免；② `LsAccel 1.1.22` 将 `debug.lsaccel_orphan_unpin` 升级为位掩码（默认 `0`、`-lsnoorphanunpin` 启动锁死 `0`：`1`=deallocPhysical、`2`=`LsVkResource::pageoff()` 成功后回收并清 `valid[6] &= ~1u`、`4`=`LsVkVidMemory::setPurgeable(3)` 回收并升格 `3→4 EMPTY` 尾调基类 `unwire()` 返回 `%eax=0`）。
  - **实机验收（macOS 26.7.3，离线 `CHECK A..AE` 0 failures + `otool -tvV` ABI 尾调验证 + 冷启动分项全通 ✅）**：
    - `CASE WM`（水位保护 `hi_mb=6336 > invis=4288`）：`hi_skips=+1`、`purge_ok=+0`、`old2=1 (Volatile)`、`badRead=0`（419 万像素全精确）；
    - `CASE A`（`pageoff` 回收 `orphan_unpin=2, hi_mb=0`）：`po_unpin_ok=+1`、`orphan_unpins=+1`、**`orph_mb 1094→1078 (-16 MiB)`**、`badCpu=0`、阶段 0 重开 `badReopen=0`；
    - `CASE B1`（GPU 脏孤立 `Volatile→Empty`，`orphan_unpin=4, hi_mb=0`）：`purge_ok=+1`、`orphan_unpins=+1`、**`orph_mb 1094→1078 (-16 MiB)`**、`NonVolatile` 精确返回 **`old2=2 (EMPTY)`**、重绑重画 `badRedraw=0`；
    - `CASE B2`（SysMem 有效孤立 `Volatile`）：`purge_ok=+1`、`old2=1 (Volatile)`、阶段 0 重开 `badFirst=0 / badReload=0`；
    - `CASE B3`（活跃 `MTLTexture` 保护）：`purge_busy=+1`、`purge_ok=+0`、`old2=1`、`badRead=0`；
    - 生产态（`orphan_unpin=7, hi_mb=4096`）：`test_surfshare_2proc` **14/14 ALL PASS**、`stage2_metal_test --ws-preflight` **9/9 ALL PASS**，实机桌面 10 秒即观测到真实应用触发 `purge_unpin_busy: 9→35` 且零闪烁/零花屏，`mhb_pf=0 / mhb_cl_ill=0 / reset_count=0 / faulted=0 / pageoff_fail=0`。（后续低优观察项：长跑观察 Sourcetree / 浏览器后台清理触发的 `purge_unpin_ok` 累积效果，再决定是否将冷启默认开关由 `0` 改为 `7` 或评估 `g_ic` 2 秒过期后的联动回收。）
- [ ] **MMU 稀疏显存（`LS_GF_UPDATE_GPUVA`）**
  - 补实 `ls_render_core.c` 中空桩的 `LS_GF_UPDATE_GPUVA` 动态 L2 PTE 绑定/解绑，同步解锁 Metal 3 `MTLSparseTexture`、Metal 4 队列级 `updateTextureMappings` / `updateBufferMappings`（`NVMTLMetal4.m:631-634`）以及 macOS 26.4 Placement Sparse。
- [ ] **VPU ↔ GPU 零拷贝直通、VPU 真 MSI 中断唤醒、Cutree 前瞻码控与第 3 条硬件环 VEM（`RB_INDEX_VEM = 2`）**
  - 评估在 Vector 1 解除 VPU IRQ（`0x3c000000`）屏蔽并做风暴防护，替代 200 µs 轮询压低多路视频并发 CPU 开销；
  - 探索用 GPU Compute 或第 3 条环 VEM（`hw_vem_copy` / `vem_csc` / `vem_sth` / `vem_bld` 硬件缩放 + YUV↔RGB CSC）消除 4K10 解码（`1.64 ms/f` CPU 拷贝）与 4K BGRA 录屏（`0.89 ms/f` CPU 转换）的 CPU/PCIe 瓶颈；
  - 评估已在线初始化的硬件 `Cutree`（`0x62000`）前瞻码控接入 VC9000E 编码及低延迟场景权衡。
- [x] **MCU 电源管理、风扇接口与持续满载 5–6 秒降半频机制离线+只读实证（2026-12-14 已查清并划定安全边界 ✅）**
  - **离线反汇编官方 Windows `LSGKMD.sys`（`30.0.2260.896`）与 `LisuaneXtremeSoftware.exe`**：① 全文 11 处 `fsgk_send_mail_box_req`（`0x14000faec`）证实官方仅开放 **1 个**性能/电源写开关，即我们已接入的 `Boost Lock / Auto Boost`（`unit=0, func=1, arg0=3/0`，注册表 `LSREG_BOOST_LOCK_MODE`）；`fsgk_set_powerp_state` / `fsgk_set_stable_power_state` / `DxgkDdiSetTrackedWorkloadPowerLevel` 均为空壳；② `LSGKMD.sys` **0 次调用** `gf_set_hw_therm_fan_mode`（`unit=2, func=2`），控制中心亦无风扇曲线/功耗墙/电压调节；③ 额外确认 2 条纯只读查询：`unit=0x41, func=2`（6 dwords，word 5 bit 0 标示 Boost 支持）与 `unit=0x42, func=0`（26 dwords 完整时钟表）。
  - **10 秒纯只读复测降半频与传感器节拍**：`t=0..5 s` `GPC=1998 MHz`（`11.76 TFLOPS`）→ `t=6..9 s` 仅 `GPC` 精确 `÷2` 降至 `999 MHz`（`7.13 TFLOPS`），`CGM=1998 / GL2=864 / MHB=904 / Engine=950 mV` 全程不变且 `t=10 s` 负载结束秒回 `1998 MHz`，实测温度仅 `43–46 °C`——实锤为固件内建持续高密 ALU 功率/电流保护（非过热降频，显存带宽/桌面/LLM Decode 均不触发）；同时证实 MCU 固件温度/功耗通道本身按 ~10–15 s 低频批量刷新（1 Hz 连续打邮箱会延后刷新，解释了压测 CSV 中温功读数滞后现象）。安全边界归档见第 7 节。
  - **硬件 Boost 能力动态探测与 UI 门控落地（`LsDRM 1.3.60` `A76210D6` + `LisuanMonitor 1.0.9`，冷启实机验通 ✅）**：`ls_hw_primitives.c` 新增 `ls_gf_query_boost_cap()`（发 `0x00080241`、状态 `0x01` 快速失败、`verify_hw_primitives` **75/75 PASS**）；`LsDRM 1.3.60` 在 `attach()` 对 `device_id == 0x5006` 探测一次并暴露 RO `debug.lsdrm_boost_cap`（不支持或 `-lsboostoff` 时内核拒绝开启 Boost、`sysctl` `134/134` 对称、`NEW_EXT_SYMS=0`）；`LisuanMonitor 1.0.9` 按 `debug.lsdrm_boost_cap`（老内核回退 `0x5006`）条件显隐 `Auto`/`Lock` 按钮与菜单项并自动右对齐双卡按钮。冷启实机验收：`debug.lsdrm_boost_cap=1`、`--ws-preflight` **9/9 PASS (`[WS-5] 1729.7 FPS`)**、`mhb_pf=0 / mhb_cl_ill=0 / resets=0`。
- [ ] **双卡熔断、超显存换出与孤立回收收口**（2026-12-10/13 实测遗留低优项）
  - `lsdrm_sysctl_fault_clear` 解除熔断状态后，若 PCIe 在线则顺手调用 `lsdrm_arm_slot_irq_locked` 自动重新使能 MSI 中断（当前需额外 `sysctl -w debug.lsdrm_reset=1` 才能从轮询切回 `irq_active=1`）；
  - 双进程同时高频活跃占用 >11 GiB 显存时，评估在 `restore_bo_from_sysmem_locked` 的 `-ENOMEM` 路径做短暂退让/重试，减少极端超活跃工作集下的 `evict_fails`；
  - 长跑观察 `LsAccel 1.1.22` 共享 `IOSurface` 孤立显存回收（`debug.lsaccel_orphan_unpin=7`）累积收益与零回归表现，决定是否由默认 `0` 升为默认开启。
- [ ] **显示管线既有细项收口**（同 macOS 15 待办）：
  - 切换 Dell 显示器分辨率/缩放时的闪烁排查；
  - `zerocopy=1` 偶发轻微闪烁与重度 WebGL / Safari 视频横线撕裂定位。

---

## 6. 后续可扩展研究方向（AI / 生态 / 应用兼容 / 底层架构）

> 在 macOS 驱动主线已稳定收官的基础上，以下方向聚焦于 **释放 11.4 GiB 显存 + 260–290 GB/s 带宽实效**、**拓展复杂应用兼容边界** 及 **国产 GPU 底层原创研究**（2026-12-14 归档整理）：

### 6.1 AI 与通用计算生态
- [x] **反哺 `llama.cpp`（`ggml-vulkan`）的 7G100 专属调优、调度器修复与硬件整数点积（`DP4A`）启用（2026-12-14/15 两轮落地验收 ✅）**
  - **ICD 层启用 `VK_KHR_shader_integer_dot_product` 与稳定性防护**：[ls_vk_icd.c](ls-vk-bridge/ls_vk_icd.c)（`UUID=6F13CAB4-D898-39DF-980F-52C8E0B589D3`）透明启用标准硬件整数点积（`llama.cpp` 自动 `int dot: 1`，`LS_VK_DISABLE_HW_DP4A=1` 一键回退）并修复高密度 `DP4A` / `Q6_K` 编译边界问题，常规 `1836 MHz` 标准 `dotPacked4x8EXT` 从 `3.20 → 38.68 TOPS`（`12.1×`, `bad=0`）。
  - **`llama.cpp` `vendor == 0x4c54` 专属补丁（[patches/llama-cpp-lisuan-7g100-vulkan.patch](patches/llama-cpp-lisuan-7g100-vulkan.patch)，单卡 `build` + 联合双卡 `build-dual` 均已编通）**：
    1. **第 1 轮（MMQ/SHMEM 基础调优）**：禁用寄存器溢写严重的 MMQ `L` 瓦片（改走 `64×64` `M` 瓦片）；在 `mul_mat_vec`/`mul_mat_vec_q8_1`/`mul_mat_vec_p021` 将 subgroup 归约切换为片上 Shared Memory 归约；设 `rm_stdq=rm_stdq_int=rm_kq_int=2`；
    2. **第 2 轮（调度器 Bug 修复 + FlashAttention / Decode 精调，6 项根因修复）**：① 在 `ggml_backend_vk_device_offload_op` 补齐与 `ggml-metal.cpp:858` 对齐的 `(MUL_MAT || MUL_MAT_ID)` 限制，根治 `batch=1` 时 `Vulkan0` 从所有 CPU 层抢夺逐元素 `MUL`（Qwen3 32 Q-head / Qwen4 32 GatedDeltaNet head，`ggml_nrows=32>=32`）导致的 41–48 次跨卡同步（graph splits `~83 → 2`）；② `get_fa_tuning_params_scalar` 对 7G100 置 `disable_subgroups=true`（`flash_attn_f32_f16` `312 → 198 µs` `+58%`）；③ 对 7G100 在大头维度下限制 `129..256` `Br<=4`、`>256`（512/576 DeepSeek MLA）`Br<=2` 且保持 `row_split == block_rows`（每线程 1 行），消除高寄存器压力导致的 5s GPU 超时；④ 关闭 `add_rms_fusion` 避免低效 subgroup 归约；⑤ `m <= 512 && k >= 1024` 启用 `DMMV_WG_SIZE_LARGE`（MoE Router `f32 m=128,k=2048` `182.4 → 75.2 µs` `2.43×`）；⑥ `ggml_vk_should_use_mmvq` 对 7G100 改为 `k > 4096`（`n=1` 短向量 `q4_K m=2048,k=4096` `27.2 → 19.3 µs` `869 GF` `+41%`）。
  - **算子与正确性全量验收（`Auto Boost 1998 MHz`）**：`n=512` Prefill 达 `q4_K` **`4.29–4.59 TF`（较原厂 `164–176×`）**、`q4_0` **`4.74–4.95 TF`**、`q8_0` **`5.21 TF`**、`q6_K` **`3.66 TF`**；`test-backend-ops` 回归 `MUL_MAT` **`633/633`**、`MUL_MAT_ID` **`274/274`**、`RMS_NORM` **`121/121`**、`FLASH_ATTN_EXT` 大头维度（`hsk=192/256/320/512/576`，含 DeepSeek MLA 576/512、`kv=65536`、`nb=1024`、`Q8_0`/`BF16`/sinks/sparse）**`1,338/1,338 PASS`**，全程 `debug.lsdrm_reset_count` 增量 **`+0`**、`lsdrm_faulted=0 / mhb_pf=0 / mhb_cl_ill=0`、`--ws-preflight` **9/9 ALL PASS**。
  - **真实大模型端到端实测（`-t 16 -p 512 -n 64 -r 2 -lm none`，`Auto Boost 1998 MHz`）**：
    - **`Qwen4:35b-a3b`（`33.59 GiB`, `qwen4exp`, Q4_K_M）**：
      - 7G100 `-ngl 0 -fa 1`：`pp512 65.68 → 87.50 t/s`、`tg64 12.96 → 22.87 t/s`（**`+76.5%`**）；
      - 7G100 **`-ngl 1 -fa 1`**：`pp512 = 86.35 t/s`、**`tg64 = 24.38 t/s`（双指标反超同机 RX 6600 Metal 3 `-ngl 8/14` 的 `66.77–69.67 / 20.80–21.64 t/s`！）**；
      - 7G100 **`-ngl 8 -fa 1`**：**`pp512 = 90.53 t/s`**（旧软解 `11.44` → 第 1 轮 `75.90` → 第 2 轮 `90.53`）、**`tg64 = 20.53 t/s`**（第 1 轮 `13.51`，**`+52.0%`**）；
      - 联合双卡 `build-dual`（`MTL0` RX 6600 8G + `Vulkan0` 7G100 11.7G，`-ngl 20 -ts 14/6 -fa 0`）：`pp512 46.55 → 52.45 t/s`、`tg64 16.60 → 20.04 t/s`（**`+20.7%`**）；
    - **`qwen3-coder:30b`（`17.28 GiB`, `qwen3moe`, Q4_K_M）**：
      - 7G100 `-ngl 0 / 1 / 8 -fa 1`：`tg64` 分别由 `18.21 → 30.52 t/s`（`+67.6%`）、`19.29 → 29.24–32.74 t/s`（`+52%–70%`，`pp512 = 132.22 t/s`）、**`13.55 → 26.80 t/s`（`+97.8%` 近翻倍，`pp512 = 129.04 t/s`）**；
      - 联合双卡 `build-dual`（`-ngl 30 -ts 20/10 -fa 0`）：`tg64 17.62 → 26.25 t/s`（**`+49.0%`**，`pp512 = 47.20 t/s`）；
    - `llama-cli -ngl 8 -fa 1` 在 `Qwen4:35b-a3b` 与 `qwen3-coder:30b` 上中文问答与代码生成输出均连贯无乱码。
- [ ] **`stable-diffusion.cpp` / ComfyUI 原生 Vulkan 生图实测**
  - 实测 SDXL / Flux 等扩散模型在 7G100 11.4 GiB Vulkan 1.3 下的实际出图耗时、显存水位与长跑稳定性。
- [ ] **macOS (`LsDRM`) vs 原生 Ubuntu (`gf.ko`) 同卡跨平台性能横评**
  - 在同一张 7G100 硬件上对比 macOS 与官方 Linux 驱动的 Vulkan 算力、GDDR6 带宽、PCIe DMA、LLM 推理、3D 帧率与满载降频曲线，量化 macOS 驱动栈的真实开销与反超项。

### 6.2 上层应用、游戏与特性兼容拓展
- [ ] **CrossOver / GPTK（D3DMetal）运行 Windows DX12 游戏实战排雷**
  - 验证完整链路 `Windows DX12 → D3DMetal (Metal 3/4) → NVMTLDriver → libvulkan_lisuan → 7G100`，以此高压检验复杂着色器翻译、大纹理、Argument Buffer 与同步原语。
- [ ] **专业创意软件实机矩阵验证（Blender 5.2.1 原生双击 + Workbench + EEVEE 已全通 ✅，其余待测）**
  - **✅ Blender 5.2.1 LTS（2026-12-15 实机全通：原生双击启动 + Workbench + EEVEE，零 GPU Hang / 零内核故障）**：
    - **金属驱动层**（`e976834`、`fbc370e`，`NVMTLDriver 850D78DE`）：① 修复 [nvmtl_vk.c](ls-metal-plugin/src/nvmtl_vk.c) 间接绘制步长（`sizeof(VkDrawIndirectCommand)` / `sizeof(VkDrawIndexedIndirectCommand)`）、`DRAW_INDIRECT`/`VERTEX_INPUT` 同步屏障（含提交前清零屏障与 RenderPass 外部依赖）及 `nvmtl_snapshot_set_c` 的 `last_tex_lim[2]` 复用防护，根治 Workbench 首帧 Submit #81 Ring0 GPU hang；② 在 [NVMTLDevice.m](ls-metal-plugin/src/NVMTLDevice.m) 的 `-[NVMTLDevice name]` 中通过 `dladdr` 仅对 Blender 的 `supports_barycentric_whitelist()` 放行 `"AMD "` 前缀，同时保持 `supportsShaderBarycentricCoordinates = NO` 及系统/日志原样显示 `Lisuan 7G100 Series`，免 `DYLD_INSERT_LIBRARIES` 支持直接双击 `/Applications/Blender.app` 启动；
    - **Vulkan ICD / `libSC.so` 编译器层**（`2bd3ff5`，[ls_vk_icd.c](ls-vk-bridge/ls_vk_icd.c) `patch_libvulkan_upcast_phis32`，`LS_VK_DISABLE_PHI32_UPCAST=1` 可回退）：将 `nir_to_dxil + 0x3b1` 调用 `dxil_nir_lower_upcast_phis(nir, 16)` 改为 `32`（保留 `Disable16BitHP = 0`），根治 EEVEE `_eevee_shadow_tilemap_bounds_comp` 在 `libSC.so + 0x439c1c` 触发 `%205 = phi i16` `SIGABRT (EXIT=134)`；
    - **AIR→SPIR-V 转译器层**（[patches/translator-blender-workbench-eevee.patch](patches/translator-blender-workbench-eevee.patch)，`libnvmtl_translate 046D1609`，`nvidia-macos-driver` `34f55fd3`）：累计合入 10 项通用修复——首批 6 项（`core_inst.rs` `emit_load` 对称恢复 `local_pointer_field_loads`、`table_ubo.rs` `TABLE_ENTRIES 64→192` 消除 bindless 越界、`inline.rs` 保留 LLVM 19+ `splat (...)` 常量及单返回值内联同时改写 `before` 块、`atomic.rs`/`fetch_coord.rs` 支持纹理原子可选 texel `offset`、`memcpy_memset.rs` `emit_leaf_memcpy` 支持可恢复 `local_pointer_field_loads` 并跳过 0 索引中间链）+ 新增 4 项（`access_provenance.rs` 对恢复的局部指针字段同位宽类型不匹配读写插入 `OpBitcast`，修复 3 个视口选中叠加着色器；`workgroup/types.rs` 显式布局别名拆分覆盖全部布局存储类、保持拓扑序并修复 `OpConstantComposite`，修复 `_eevee_raytracing_denoise_bilateral_comp`；`native/emitter/functions.rs` 将 `has_convergent_barrier` 从全模块收敛为当前函数传递调用链，避免 `_gpu_shader_2D_update_mipmaps_srgba_8_8_8_8_comp` 中无 barrier 无环辅助函数误入 131-state `OpSwitch` 状态机循环；`air_calls/rawbyte_unary.rs` 对 `lower_metal_pow` 的编译期有限常量指数做 100% 逐 bit 等价特化，将 35 条守卫压降至 1–6 条）；`_gpu_shader_2D_update_mipmaps_srgba_8_8_8_8_comp` SPIR-V 由 `1.03 MB` 缩至 `356 KB`、离线编译耗时由 `16.71 s` 降至 `1.38 s`（`12.1×`），`metal2vulkan` 单测 `2,292/2,292` + `wrapper` `54/54` + 本地缓存近期 147/147 及全量 511/511 Blender 着色器 `spirv-val` 全通，且联合全部 6 份 `patches/translator-*.patch` 在上游 `v3.2` 与 `v3.4.1` 均无冲突应用；
    - **实机验收（macOS `26.7.3` + 7G100，原生无环境变量）**：Workbench 4K（`3840×1944`）5 帧热渲染均速 `355 ms/frame`，1280×720 同进程 Workbench（`2.26 s`）→ EEVEE 16 TAA（`5.40 s`）连续渲染画面精确；EEVEE 32 TAA 1280×720 PBR 金属球 + 粗糙度立方体 + 地面 Virtual Shadow Map 投射阴影**热帧 `0.66 s`**；**重型实景工程 `cube_diorama.blend`（含多张 2K sRGB 贴图 mipmap、25 组细分曲面、程序化 3D FBM 材质及 EEVEE 光追）已在 `Lisuan 7G100 Series` 主显默认 Metal 下零崩溃、零着色器错误打开**；全程 `debug.lsdrm_reset_count` 增量 **`+0`**、`faulted=0`、`mhb_pf=0`、`mhb_cl_ill=0`。
    - **✅ Blender 5.2.1 LTS Cycles Metal GPU 核查结论（2026-12-15 已查明）**：在 `AMD Radeon RX 6600` 与 `Lisuan 7G100 Series` 同时暴露于 `MTLCopyAllDevices()` 的条件下，运行 `Blender --background` 查询 `cycles.preferences.devices` 仅列出 `CPU`（0 张 Metal GPU）；核查 Blender 开源代码路径 `intern/cycles/device/metal/util.mm:113`（`ccl::MetalInfo::get_usable_devices()`）证实 Blender 5.x 上游在 macOS 上硬编码了 **Apple Silicon（设备名含 `"Apple"` 且 `hasUnifiedMemory == YES`）白名单**，明确跳过含 `"AMD"` / `"Intel"` 及一切非 Apple 独显——即 Cycles Metal 在 Intel x86_64 macOS 上被 Blender 上游主动屏蔽（非 7G100 驱动缺陷，RX 6600 同样被跳过；Workbench / EEVEE 视口与渲染不受影响）。
  - **待测**：DaVinci Resolve（Metal 调色 + VC9000D/E 4K10 HEVC 硬编解闭环）、Final Cut Pro、Unreal / Unity 编辑器。
- [x] **7G100 驱动层光追（`VK_KHR_ray_query` / `acceleration_structure`）定性摸底（2026-12-15 已完成 ✅）**
  - 经离线核查确认：**7G100 无专用硬件光追核心（0 RT Core）**；驱动暴露的 6 项 Vulkan 光追扩展（`VK_KHR_acceleration_structure` / `ray_query` / `ray_tracing_pipeline` / `ray_tracing_maintenance1` / `ray_tracing_position_fetch` / `deferred_host_operations`）全部由通用计算着色器（Compute Shader）执行纯软件 BVH 遍历实现（默认 GPU Morton LBVH，设 `GF_RTSW_ENABLE=1` 可切换 8 路宽树软件遍历），故不建议强推重度 Metal 4 光追主线。

### 6.3 硬件实证与开源技术文档沉淀
- [x] **硬件实证技术文档沉淀（2026-12-15 已同步更新 ✅）**
  - 已将实机验证的 5 大平台适配与硬件排雷案例（6-MHB `22/21` CF/CL 物理映射、128 MiB BAR1 窗口陷阱、ReBAR/D3cold 掉电冷复位、VC9000D/E 12-Bank 显存冲刷、TU `0.23` UV 定点截断）整理沉淀入 [Lisuan-显卡与显存原理科普.md](Lisuan-显卡与显存原理科普.md) 第九节，并同步更新 [Lisuan-7G100-性能总览.md](Lisuan-7G100-性能总览.md)。
- [x] **多进程桌面 BAR0 门控、SysMem 缓冲池渐进扩容与压测探针（2026-12-17 已落地验收 ✅）**
  - 在 [ls-metal-plugin/src/nvmtl_vk.c](ls-metal-plugin/src/nvmtl_vk.c) 中将 7G100 默认 BAR0 Shared 缓冲收束为 `WindowServer` 专属（默认预算 `16 MiB`，支持 `NVMTL_SHARED_VRAM=1` / `NVMTL_BAR1_BUDGET_MB=N` 显式覆写），并将 SysMem 共享缓冲池由首分配即 memset 缺页 `32 MiB` 改为 **`2 → 8 → 32 MiB` 渐进扩容**（`NVMTL_SYS_POOL_INIT_MB=32` 可一键回退）；新增多进程桌面占用 A/B 压测工具 [tools/ls_metal_multiproc_footprint.m](tools/ls_metal_multiproc_footprint.m)。
  - 16 并发桌面守护进程免重启直载 `--bundle` A/B 实测：单进程常驻 RSS 由 `77.65 → 45.62 MiB`（**`-32.0 MiB/进程` / `-41.3%`**，按 54 桌面进程折合节省 **`~1.73 GiB`** 物理内存），非 `WindowServer` 进程占 BAR0 比例由 `16/16 → 0/16`，全程 `reset_count=0 / mhb_pf=0 / faulted=0`。
- [x] **Intel 12–14 代（Alder Lake+）宿主机 XNU 深 C-State Panic 排雷结论（2026-12-17 已查实 ✅）**
  - **根因界定**：在混合架构（P+E 核，如 i9-12900K）macOS 26 宿主机上执行满线程高并发 CPU+GPU 压测时，偶发 XNU 调度器深 C-State 唤醒与跨核 IPI 竞态引发的内核 Panic（`recount_current_processor_usage` / `pmap` TLB shootdown），属 Intel 混合架构 Hackintosh 宿主机侧问题，与 `LsDRM.kext` 显卡驱动无关（全程 `debug.lsdrm_reset_count = 0`）。
  - **误区纠偏**：核实 macOS 26 内核后确认 `machdep.xcpm.mid_cst_control_limit` 与 `machdep.xcpm.maxintdelay` 均为只读状态量，无法通过 `sysctl -w` 修改；且在启用 `debug=0x100` 启动参数时若强行激活 `maxintdelay` 反而会在 S3 睡眠路径引发内核主动 Panic，也不能阻断单核 Core C6 休眠。
  - **有效处置**：① 免重启缓解：压测/推理工具限制并发线程数（如 `llama.cpp -t 4..16`），避免多路重负载同时打满全部物理线程；② 永久根治（需重启）：在主板 BIOS 关闭深 C-State（C6+）或在 OpenCore 中配置 `CpuTopologyRebuild.kext` 修复混合核拓扑。

---

## 7. 明确不建议主线推进 / 硬件与闭源 UMD 边界

以下特性已通过实机寄存器、反汇编与源码核实受限于 7G100 零售硅片或闭源 UMD，**不作为主线优化目标**：

- **Metal 4 Machine Learning（`MTL4MachineLearningCommandEncoder` / `MTLTensor`）与完整 CUDA/cuBLAS 生态**：7G100 驱动未暴露 Cooperative Matrix / Tensor 核心扩展（标准 Vulkan 实测 `FP16` 为 `1× FP32` 速，仅 INT8 `DP4A` 可在 Vulkan 侧以 `38.68 TOPS` 加速量化推理），`NVMTLMetal4.m:532,768` 为空实现；轻量化自定义 CUDA-on-Vulkan 算子（`kudacc-vk`）适合作为驱动回归与定制 kernel 实验工具（见 [Lisuan-CUDA-kudacc-验证报告.md](Lisuan-CUDA-kudacc-验证报告.md)），但不具备替代 PyTorch/cuBLAS/Tensor Core 生态的实用价值。
- **Metal 4 Mesh Shader**：实机确认 `libvulkan_gf.so` 未暴露 `VK_EXT_mesh_shader` 与 `VK_KHR_fragment_shading_rate`。
- **NVIDIA NGX MetalFX DLSS / 帧生成**：`ls-metal-plugin/src/NVMTLMetalFXDLSS.m` 仅面向 NVIDIA NGX，7G100 不适用（应优先使用已验通的 Apple 原生 MetalFX Compute 路径）。
- **VP8 / VP9 硬件解码 & AV1 硬件编码**：实机 VC9000D 寄存器与 `gf_drv_video.so` 反汇编已证实硬件/UMD 均不支持，当前 `H.264 + HEVC (8/10-bit) + AV1` 解码与 `H.264 + HEVC (8/10-bit Main10)` 编码已覆盖全部硬件能力。
- **MCU 风扇写控制、电压/功耗墙改写与绕过固件降半频保护（2026-12-14 实证划界）**：官方 Windows `LSGKMD.sys 30.0.2260.896` 与 `LisuaneXtremeSoftware.exe` 均未调用 `gf_set_hw_therm_fan_mode`（`mode` 枚举值全栈无文档/无调用点），且未开放功耗/电压调节；持续 5–6 秒满载 FMA 触发的 `GPC ÷ 2` 降频为固件硬件功率/电流保护。严禁盲试风扇写接口、未公开 MCU 写命令、绕过降频保护或读写 SPI Flash；现有 `Auto Boost`（`1836 ↔ 1998 MHz`）即为官方允许的最高安全上限。
- **跨进程 `IOSurface` 2D Tiled + DCC（阶段 2B）**：已在 [Lisuan-待办与优化清单.md](Lisuan-待办与优化清单.md#L286-L294) 完成安全审计归档，存在 `libvulkan_gf.so` `__assert_fail` 杀 `WindowServer` 与静默花屏风险，主线不启用。

---

## 8. macOS 26.7.3 专属验收与诊断命令速查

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
       debug.lsdrm_shared_surfs debug.lsdrm_shared_surf_mb debug.lsdrm_shared_orphan_cnt debug.lsdrm_shared_orphan_mb debug.lsdrm_orphan_unpins debug.lsdrm_orphan_reclaim_hi_mb debug.lsdrm_orphan_hi_skips \
       debug.lsaccel_orphan_unpin debug.lsaccel_vm_deallocs debug.lsaccel_orphan_unpin_ok debug.lsaccel_orphan_unpin_busy debug.lsaccel_pageoff_unpin_ok debug.lsaccel_pageoff_unpin_busy debug.lsaccel_purge_unpin_ok debug.lsaccel_purge_unpin_busy \
       debug.lsdrm_pub_cache_hits debug.lsdrm_pub_cache_misses \
       debug.lsdrm_msi_vecs debug.lsdrm_vpu_dec_jobs debug.lsdrm_vpu_enc_jobs \
       debug.lsdrm_vpu_err_resets debug.lsdrm_mhb_pf debug.lsdrm_mhb_cl_ill debug.lsdrm_reset_count

# 4) Metal / WindowServer 回归测试（必要时对比 NVMTL_METAL4=0 / 1）
ls-metal-plugin/stage2_metal_test --ws-preflight

# 5) Tahoe Liquid Glass 桌面 WindowServer 5 秒 CPU 采样（按需执行）
sudo sample WindowServer 5 -file /tmp/ws-tahoe-sample.txt

# 6) macOS 26 手动更新 kext 与重建 AuxKC（已内置 AppleCentauriManager/AppleSunrise 排除）
sudo bash ls-drm/install-kexts.sh

# 7) 7G100 一键压力测试与性能分析（严格绑定 Lisuan 7G100，支持 --quick / --standard / --soak / --oversub）
bash tools/ls_gpu_stress.sh --quick

# 8) 多进程 macOS 桌面守护进程显存 / BO / umap / RSS 占用回归（支持 --bundle 免安装直载 A/B）
xcrun clang -arch x86_64 -mmacosx-version-min=15.0 -O2 -fobjc-arc tools/ls_metal_multiproc_footprint.m -framework Foundation -framework Metal -o tools/build/ls_metal_multiproc_footprint
./tools/build/ls_metal_multiproc_footprint --procs 16
```

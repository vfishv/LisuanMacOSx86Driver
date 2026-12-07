# How to Build & Deploy — Lisuan LX 7G100 创始版 macOS 15 Driver Stack

> 本文档说明如何在 **macOS 15.7.9 Sequoia (Build `24G830`, x86_64)** 上为 **砺算科技 LX 7G100 创始版**（PCI `4c54:5006`）从源码完整构建、离线校验并安装全栈驱动与监控应用。

---

## 1. 环境与前置依赖

### 1.1 已验证软硬件环境
- **显卡型号**：**砺算科技 LX 7G100 创始版**（PCI `4c54:5006`，48 CU / 12 GiB GDDR6，FW `v2.7.2_80a8b7`）
- **操作系统**：**macOS 15.7.9 Sequoia**（Build `24G830`，x86_64）
- **黑苹果引导**：**OpenCore `1.0.8`**（`REL-108-2026-09-27`）
- **开发工具链**：
  - **Xcode `26.3`**（Build `17C529`）/ Command Line Tools（`Apple clang 17.0.0`、`kmutil`、`dwarfdump`、`codesign`）
  - **macOS SDK `26.2`**（Build `25C58`）
  - **macOS KDK**：**`KDK_15.7.9_24G830.kdk`**（安装于 `/Library/Developer/KDKs/`，提供 `Kernel.framework` 头文件）
- **Homebrew 运行时依赖**（供 `libvulkan_lisuan.dylib` 与 `NVMTLDriver.bundle` 使用）：
  `vulkan-loader`、`gcc`（`libstdc++.6.dylib` / `libgcc_s.1.1.dylib`）、`expat`、`llvm`、`z3`、`zstd`
- **官方 Linux (Ubuntu) 用户态组件**：
  - 官方下载地址：[https://www.lisuantech.com/driving-center/download?type1=4&type2=7&type3=2](https://www.lisuantech.com/driving-center/download?type1=4&type2=7&type3=2)
  - 从官方 Ubuntu 驱动包中提取 `libvulkan_gf.so`、`libSC.so` 放于 `~/Downloads/Lisuan/driver-analysis/lib/usr/lib/x86_64-linux-gnu/`（部署脚本会同步到 `/Library/GPUBundles/`）
  - （仅离线差分校验 `verify_hw_primitives` 需要）从 DKMS 驱动包提取 `gf_hw_misc.o`、`gf_hw_cmds.o` 放于 `~/Downloads/Lisuan/driver-analysis/proprietary/`

### 1.2 OpenCore `boot-args` 与 AMFI 参数说明（必配）

在 OpenCore `config.plist` 的 `NVRAM -> Add -> 7C436110-AB2A-4BBB-A880-FE41995C9F82 -> boot-args` 中，**必须包含以下 AMFI 参数**（同时需关闭 SIP / 允许第三方 AuxKC）：

```text
amfi=0x80 amfi_get_out_of_my_way=0x1
```

- **`amfi_get_out_of_my_way=0x1`**（也写作 `=1`）：
  - 作用：关闭 AppleMobileFileIntegrity（AMFI）的强制代码签名与库校验拦截（Library Validation），允许经过 Apple 平台签名的系统进程（如 **`WindowServer`**、Safari、Chrome、QuickTime、系统设置等）加载 ad-hoc 签名的第三方 Metal 驱动插件 `NVMTLDriver.bundle` 及 `libvulkan_lisuan.dylib`。若不加此参数，系统进程加载自定义 GPU Bundle 时会被 AMFI 直接 `SIGKILL (Code Signature Invalid)`。
- **`amfi=0x80`**：
  - 作用：设置 AMFI 位掩码 `0x80`（`AMFI_ALLOW_EVERYTHING` / 放行 `get-task-allow` 与未签/自签二进制的严格校验），配合 `amfi_get_out_of_my_way=0x1` 在 macOS 15 Sequoia 上彻底避免沙箱进程、XPC 服务及调试工具加载自定义 dylib/bundle 时被 AMFI 拦截。
- **调试推荐附加参数**（本机实测完整示例）：
  ```text
  -v keepsyms=1 debug=0x100 amfi=0x80 amfi_get_out_of_my_way=0x1
  ```
- ⚠️ **安全提示**：上述参数会降低 macOS 的代码签名保护级别，请仅在测试/研究环境使用。

### 1.3 开发与调试 Tips（强烈建议）
- **最好准备 2 台显示器 + 2 张显卡（1 张原生免驱 AMD 显卡作为备用亮机卡 + 1 张砺算 LX 7G100）**：
  - 调试内核驱动（`.kext` / AuxKC）时，一旦新版本导致单卡登录黑屏或显示异常，只需插上备用 AMD 显卡即可正常进桌面查看日志、定位根因并回退/修复，无需重装系统或反复折腾恢复环境。
  - 稳定版本验收时再拔掉副卡测纯单卡模式即可。

---

## 2. 分模块构建步骤

以下所有命令默认在仓库根目录执行。

### 2.1 构建内核扩展（4 个 kext）

```bash
# 1) 显示驱动 LsGopFB.kext (1.2.16)
(cd ls-gopfb && ./build.sh)

# 2) 原生 DP / HDMI 硬件音频驱动 LsAudio.kext (1.0.1，含离线 DSP/HDA/ELD 单测)
(cd ls-audio && ./build.sh)

# 3) 加速与合成代理 LsAccel.kext (1.1.13)
(cd ls-accel && ./build.sh)

# 4) DRM 渲染与硬件控制驱动 LsDRM.kext (1.3.32)
(cd ls-drm && ./build.sh)
```

构建产物分别位于：
- `ls-gopfb/build/LsGopFB.kext`
- `ls-audio/build/LsAudio.kext`
- `ls-accel/build/LsAccel.kext`
- `ls-drm/build/LsDRM.kext`

### 2.2 离线回归校验（装机前必跑）

```bash
cd ls-drm

# 1) 逐 MMIO / 逐字节差分校验（对照官方 gf_hw_misc.o & gf_hw_cmds.o，期望 40 PASSED, 0 FAILED）
rm -f verify_hw_primitives
clang -O2 -Wall -Wextra -Wl,-pagezero_size,0x1000 -Wl,-no_pie \
    verify_hw_primitives.c ls_hw_primitives.c -o verify_hw_primitives
./verify_hw_primitives

# 2) 渲染核心离线端到端回归（加载真实 libvulkan_gf.so，期望 CHECK A..Q 0 failures）
rm -f test_render_core_offline
clang -O2 -I../ls-vk-bridge \
    test_render_core_offline.c ls_render_core.c ls_hw_primitives.c \
    ../ls-vk-bridge/elfhost.c ../ls-vk-bridge/lnxlibc.c \
    -liconv -lpthread -lm -o test_render_core_offline
./test_render_core_offline
```

### 2.3 构建 Vulkan 桥接层（`libvulkan_lisuan.dylib`）

```bash
cd ls-vk-bridge
make libvulkan_lisuan.dylib
```

产物：`ls-vk-bridge/libvulkan_lisuan.dylib`（已 ad-hoc 签名）。

### 2.4 构建 Metal 3 插件（`NVMTLDriver.bundle`，`-O2`）

```bash
cd ls-metal-plugin
OUT="build/NVMTLDriver.bundle/Contents/MacOS/NVMTLDriver"
rm -f "$OUT"
xcrun clang -arch x86_64 -mmacosx-version-min=15.0 -O2 -bundle -fobjc-arc \
    -Isrc -Isrc/dlss \
    -Wno-protocol -Wno-deprecated-declarations -Wno-unused-function \
    -o "$OUT" \
    src/NVMTLDevice.m src/nvmtl_dlss.c src/dlss/elfhost.c src/dlss/lnxlibc.c \
    -framework Foundation -framework Metal -framework IOSurface \
    -framework MetalFX -framework IOKit -liconv
codesign -f -s - "$OUT"
dwarfdump --uuid "$OUT"
```

### 2.5 构建实时监控应用（`LisuanMonitor.app`）

```bash
(cd ls-gpu-monitor && ./build.sh)
```

产物：`ls-gpu-monitor/build/LisuanMonitor.app`（支持双击打开状态栏/仪表盘，或命令行 `--once` 输出）。

---

## 3. 安装与部署

> **铁律**：每次更新内核 kext（AuxKC）后，必须执行**冷启动（关机 → 拔掉 AC 电源 30 秒 → 开机）**以确保 7G100 硬件状态彻底重置。

### 3.1 首次全量部署用户态包（`/Library/GPUBundles/`，免重启）

```bash
sudo bash ls-metal-plugin/stage2-install-bundle.sh
```

后续仅更新 `NVMTLDriver.bundle` 与 `libvulkan_lisuan.dylib` 时，可直接运行轻量部署脚本：

```bash
sudo bash ls-metal-plugin/install-nvmtl-o2.sh
```

### 3.2 安装内核扩展并重建 AuxKC

```bash
# 联合安装 LsDRM 1.3.33 + libvulkan_lisuan.dylib + NVMTLDriver（阶段 1 智能门控 + 阶段 2A 2D Tiled 跨进程共享显存与 Ring1 GCE 2D 解块）
sudo bash ls-drm/install-lsdrm-1.3.33-surfshare-2d-tiled.sh

# 升级 LsDRM 1.3.34（修复小尺寸方形子块如 2560x38 菜单栏的 Ring1 GCE 2D 解块对齐，已含完整 1.3.32/1.3.33 全部特性）
sudo bash ls-drm/install-lsdrm-1.3.34-gce-subtile.sh

# 安装 LsAccel 1.1.13（200/s 日志限速 + 10-bit 扫描适配 + 逐进程 GPU 统计）
sudo bash ls-accel/install-lsaccel-1.1.13-lograte.sh

# 联合安装 LsAudio 1.0.1 + LsGopFB 1.2.16（按需热插拔 DP/HDMI 硬件音频 + DP VESA Full Range 全范围 + 恒等 Gamma 10-bit 旁路 + HDR10 + VRR + 硬件光标）
sudo bash ls-audio/install-lsaudio-1.0.1-lsgopfb-1.2.16.sh
```

> 如需全栈一并更新 `LsDRM.kext` / `LsGopFB.kext` / `LsAudio.kext` / `LsAccel.kext`，将 `build/*.kext` 拷贝至 `/Library/Extensions/`、`chown -R root:wheel` 后重新执行 `kmutil create`（或直接运行 Release 包中的 `sudo bash ./install.sh`）即可打包进新 AuxKC。

---

## 4. 开机验收与常用调试命令

### 4.1 核对已加载 kext 版本与 UUID

```bash
kmutil showloaded --list-only | grep -E 'LsDRM|LsAccel|LsGopFB|LsAudio'
```

### 4.2 查看实时传感器与资源池水位

```bash
# 命令行一次性读取全部传感器（6 路温度 / 风扇 / 功耗 / 电压 / 7 路频率 / 显存 / 内核池）
ls-gpu-monitor/build/LisuanMonitor.app/Contents/MacOS/LisuanMonitor --once

# 启动图形界面 + 顶部菜单栏监控
open ls-gpu-monitor/build/LisuanMonitor.app

# 直接读取内核 sysctl 计数器
sysctl debug.lsaccel_frames_ok debug.lsaccel_hwblits debug.lsaccel_flips \
       debug.lsdrm_gce_blit debug.lsdrm_gce_blits debug.lsdrm_zerocopy debug.lsdrm_zc_blits debug.lsdrm_pub_cache_hits \
       debug.lsdrm_vms debug.lsdrm_bos debug.lsdrm_umaps debug.lsdrm_pt_l2 debug.lsdrm_invis_spans \
       debug.lsdrm_reset_count debug.lsdrm_wake_count
```

### 4.3 Metal 3 合成回归测试

```bash
ls-metal-plugin/stage2_metal_test --ws-preflight
```

期望输出：`=== WS PREFLIGHT RESULT: ALL PASS (failures=0) ===`。

### 4.4 常用运行期热开关与应急回退

| 场景 | 命令 / 启动参数 |
|---|---|
| 运行期热开关 Ring1 GCE 拷贝环（免重启，默认 `1`，启动急停 `-lsgceoff`） | `sudo sysctl -w debug.lsdrm_gce_blit=0`（或 `=1`） |
| 运行期热开关零拷贝扫描输出（免重启，默认 `1`，启动急停 `-lszerocopyoff`） | `sudo sysctl -w debug.lsdrm_zerocopy=0`（或 `=1`） |
| 运行期热开关 2D Tiled 跨进程共享 VRAM（免重启，默认 `0`，`surfshare_tiled` 默认 `1`，启动急停 `-lssurfshareoff`） | `sudo sysctl -w debug.lsdrm_surfshare=1`（或 `=0`；退回线性共享：`debug.lsdrm_surfshare_tiled=0` / `NVMTL_NO_TILED_SURFSHARE=1`） |
| 临时关闭分级精简描述符布局 / 分 Set 增量绑定（用户态排障或 A/B 对比，免重启） | 环境变量设 `NVMTL_COMPACT_DESC_LAYOUT=0` / `NVMTL_NO_INCR_BIND=1` |
| 关闭 DP / HDMI 硬件音频 / 强制暴露全部 4 口（排障） | OpenCore boot-arg 加 `-lsaudiooff` / `-lsaudioallpins` |
| 运行期热切 DP RGB 动态范围（免灭屏，默认 `0=VESA 0–255`） | `sudo sysctl -w debug.lsgopfb_dp_range=0`（或 `=1` 切回 CEA 16–235 对比） |
| 关闭活动监视器逐进程 GPU 统计 / 10-bit 硬件扫描 / HDR10 | boot-arg 加 `-lsprocstatsoff` / `-lsno10bit` / `-lshdroff` |
| 手动触发 GPU 硬件软复位（免拔电） | `sudo sysctl -w debug.lsdrm_gpu_reset=1` |
| 开启详细内核/Metal 日志 | boot-arg 加 `-lsverbose`；用户态加 `NVMTL_VERBOSE=1` |
| 禁用 MSI Vector 1 杂项中断 / 全关 MSI 中断 / 回退 `os_wait_from_cpu` hook | boot-arg 加 `-lsnomiscirq` / `-lsnoirq`；用户态设 `LS_NO_SYNC_WAIT_HOOK=1` |
| 运行期热切 DPE 显示中断位（默认 `0` 关闭，开启后 `debug.lsdrm_irq_dpe` 计数） | `sudo sysctl -w debug.lsdrm_irq_dpe_en=1`（或 `=0`） |
| 彻底禁用 `LsDRM` 应急进桌面 | OpenCore boot-arg 加 `-lsdrmoff`（或 `lsdrm_ro=1` 仅只读探针） |
| 回退旧 AuxKC | 恢复 `/Library/KernelCollections/AuxiliaryKernelExtensions.kc.bak-*` |

---

## 9. FFmpeg 命令行硬件编解码（VideoToolbox）

GUI 应用会自动经由 `NVMTLDriver.bundle` 注册 `liblsvt_h264.dylib`；若希望终端直接运行 `ffmpeg` 命中 7G100 硬件编解码（VC9000D 硬解 H.264/HEVC/AV1 + VC9000E 硬编 H.264/HEVC），在 `~/.zshrc` 末尾加入：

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

执行 `source ~/.zshrc` 后常用命令：

```bash
ffmpeg -hwaccel videotoolbox -i input.mp4 -f null -
ffmpeg -i input.mp4 -c:v h264_videotoolbox -b:v 8M out_h264.mp4
ffmpeg -hwaccel videotoolbox -i input.mp4 -c:v hevc_videotoolbox -b:v 8M out_hevc.mp4
sysctl debug.lsdrm_vpu_dec_jobs debug.lsdrm_vpu_enc_jobs
```

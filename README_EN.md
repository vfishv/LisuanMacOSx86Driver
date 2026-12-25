# Lisuan LX 7G100 Founders Edition — macOS 15 / 26 (x86_64) GPU Driver Stack

**English** | [中文](README.md)

> Full-stack open-source macOS 15 Sequoia / macOS 26 Tahoe (`x86_64`) GPU driver, Metal 3 / Metal 4 / Vulkan rendering pipeline, VideoToolbox hardware video decode/encode engine, and native hardware monitor app for the **Lisuan Tech LX 7G100 Series** (PCI `4c54:5000..500E`, verified on Founders Edition `4c54:5006`, 48 CU / 12 GiB GDDR6, FW `v2.7.2_80a8b7`).
>
> **Community Group (QQ)**: `1125744009`

---

## Verified Hardware & Software Environment

| Item | Verified Version |
|---|---|
| **GPU Model** | **Lisuan Tech LX 7G100 Series** (15 SKUs `4c54:5000..500E` supported; verified on Founders Edition `4c54:5006`, 48 CU / 12 GiB GDDR6, FW `v2.7.2_80a8b7`) |
| **Operating System** | **macOS 15.7.9 Sequoia** (Build `24G830`, `x86_64`) · **macOS 26.7.3 Tahoe** (Build `25G342`, `x86_64`) |
| **Bootloader** | **OpenCore `1.0.8`** (`REL-108-2026-09-27`) |
| **Xcode / SDK / KDK** | **Xcode `26.6`** (`17F113`) · **macOS SDK `26.5`** (`25F70`) · **Apple Clang `21.0.0`** · **`KDK_15.7.9_24G830.kdk`** / **`KDK_26.7.3_25G342.kdk`** (also builds on Xcode 16.4 / macOS 15.5 SDK in CI) |
| **Required `boot-args`** | `amfi=0x80 amfi_get_out_of_my_way=0x1` (see notes below and [how2Build.md](how2Build.md)) |
| **Official Ubuntu Driver** | [Lisuan Tech Driver Download Center (Linux / Ubuntu)](https://www.lisuantech.com/driving-center/download?type1=4&type2=7&type3=2) |

---

## Feature Support & Roadmap

> Concise capability overview; for full engineering details, silicon benchmarks, and troubleshooting notes, see [Lisuan-待办与优化清单.md](Lisuan-待办与优化清单.md) and [macOS 26优化待办.md](macOS%2026优化待办.md) (Chinese).

### Display Output
- ✅ **Full 15-SKU Support, Single/Dual-GPU Mixed-Refresh Displays & Non-GOP Hot-Plug / Flicker-Free DPMS** (`LsGopFB 1.2.33` / `LsAccel 1.1.23`): Matches all 15 Lisuan 7G100 SKUs (`4c54:5000..500E`) with `IOPCIPrimaryMatch` + Display-class (`0x03`) entry guards so HDA `0x5010` never attaches as `card0`; supports standalone single-GPU boot as well as dual-GPU cold DPE bringup (`-lsnogopoff`), extended **4K@120Hz (HBR3) + 2K@60Hz**, idle Head 0/1 hot-plug, Display Sleep HPD wake, `1.2.27` separation of plain Display Sleep DPMS from System S3 (`34 ms` flicker-free dual-display DPMS wake), and `1.2.30` dual-sink GPU soft-reset MMIO quiesce (eliminating NMIPI panics).
- ✅ **DP VRR, Live 4K@60Hz True 10-bit HDR10, DSC 1.2b, Read-Only Link Telemetry & VESA Full Range Color** (`LsGopFB 1.2.33`): Supports **DP Adaptive-Sync / FreeSync VRR** (48–120 Hz twin modes, `-lsvrroff`), **DP HDR10 static metadata** (**verified live at 4K@60Hz true 10-bit RGB 4:4:4 + HDR10 630 nits**, native System Settings HDR switch, `-lshdroff`), built-in **DP 1.4a DSC 1.2b + FEC**, zero-AUX in-memory read-only DP link & DSC/FEC DPCD telemetry (`debug.lsgopfb_dp_link` / `debug.lsgopfb_dpcd_dsc`), 10-bit hardware scanout (`X2R10G10B10`), **DP VESA Full Range** (`debug.lsgopfb_dp_range=0/1`), and 256×30-bit hardware Gamma LUT with lossless identity/HDR bypass.
- ✅ **Hardware Cursor, Real DPE IRQs & Tear-Free Flip** (`LsGopFB 1.2.33` / `LsDRM 1.3.40+`): Native hardware cursor plane (`DISP_CURSOR_PLANE`), 100% hardware DMA Blit + VSync-edge atomic flip (`1.2.22` preserves pending flip triggers during cursor updates and serializes flip/cursor RMW), and default-ON **Vector 1 hardware DPE VSync / HPD interrupts** (`-lsnodpeirq`, with `1.2.27` edge-triggered `IRQ_HPD` dispatch eliminating the post-wake 5-second `CP irq unhandles` polling loop).

### Rendering & Performance
- ✅ **Metal 3 / Metal 4 / Vulkan 1.3 / OpenCL & MetalFX** (`NVMTLDriver` + `libnvmtl_translate v3.2` + `libvulkan_lisuan`): Full hardware acceleration (**Geekbench 7 Metal `12010`** / OpenCL pass); **Metal 4** hot-path optimizations (Compute argument push `3.8–4.1×`, Render push `14.5–16.1×`, `Suspending/Resuming`, `test_metal4` 20/20 PASS) and native Apple **MetalFX** (`MTLFXSpatialScaler` / `MTLFXTemporalScaler` / `MTL4FXSpatialScaler`); zero-exclusion allowlist (`nvmtl-allow.txt` = `*`) with read-only shared shader cache prewarming.
- ✅ **Zero-Copy Desktop Compositing & Scanout** (`LsDRM 1.3.48+` + `LsAccel 1.1.20` + `NVMTLDriver`):
  - Dedicated hardware copy ring **Ring1 (`RB_INDEX_GCE`)** runs VRAM → BAR0 zero-copy scanout blits in parallel with 3D Ring0 (`WindowServer` Ring0 GPU **`-59.6%`**, `pub_cache_hits 99.95%`, `-lsgceoff`);
  - **2D Tiled cross-process `IOSurface` shared VRAM enabled by default** (`row % 32` + strict browser/Electron sandbox passthrough + Ring1 GCE hardware 2D detile, `-lssurfshareoff`), eliminating `99.99%` of `WindowServer` 4K/2K intermediate PCIe readbacks (`62.4 → 146.4 FPS`, CPU `-64%`, GPU `-85%`);
  - **P1-3 kernel-side surface GPU sync** (`debug.lsaccel_surface_gpu_on=1`, `-lssurfgpuoff`), 256-slot whole-image LRU texture park `g_ipark` (`cf_allocs -97.9%`), and 4-stripe AVX2 async uploads.
- ✅ **Hardware DCC/CF Compression + 64 KiB VRAM Huge Pages** (`LsDRM 1.3.26+`): 80 MiB hardware DCC/CF compression pool (`-lscfoff`) and 64 KiB VRAM huge pages (`-lsnohugepage`) enabled by default, lifting 4K RT write bandwidth another **`+9.8% ~ +15.6%`** on top of DCC (up to `419 GB/s`).
- ✅ **4-Wave High Draw-Call Optimization & App Compatibility** (`NVMTLDriver` + `libnvmtl_translate` + `libvulkan_lisuan`): Tiered compact descriptor layouts + SPIR-V binding renumbering + incremental bind + zero-ARC + unlocked ahead submit (**Chrome WebGL Aquarium 10k fish `10 → 60 FPS (6.0×)`**, Metal 10k-draw `12.6 → 132.2 FPS (10.5×)`); non-game desktop/system processes automatically use the 32 MiB internal CB pool (**-224 MiB** physical footprint per process, while `WindowServer` and games keep 256 MiB, `NVMTL_SMALL_CB_POOL=0/1`) plus ELF guest allocation page pre-faulting to work around the macOS x86_64 XNU `_fpnoextflt` XMM-wipe bug in `dxil_emit_*`; also fixes WebGL single-element sampler arrays, 3D Memoji (`Half3`), Android Studio/JBR 2× HiDPI non-POT `NEAREST` UV truncation, Godot 4 `opengl3` black glyphs, and MoltenVK Argument Buffer PBR rendering.
- ✅ **Local AI Inference (Vulkan LLM)**: Includes [lisuan_ai.md](lisuan_ai.md) and a native Vulkan backend patch for `llama.cpp` / Ollama (fixes `Q8_0` and `mul_mm` spills, `~9.7 GiB` usable VRAM, verified `100% GPU` inference).

### VRAM, Stability, IRQ & Power Saving
- ✅ **12 GiB GDDR6 Zero-Leak Management, 64 MiB PT Arena & VRAM Eviction** (`LsDRM 1.3.72`): 128 concurrent VMs, 65,536 BOs/process, 262K O(1) umap table, 100% zero-leak exit; `1.3.54` adds **Ring1 GCE inter-VM cold-BO eviction & on-submit swap-in** (including compressed targets, `-lsevictoff`), bit-exact across 14 GiB oversubscribed workloads; `1.3.55` expands to a **64 MiB PT arena + O(1) L2 hash + 4K SysMem VA packing**; `1.3.62` adds a **16 MiB `WindowServer`-reserved BAR0 pool**, an **independent compute watchdog**, and **thermal-guarded dynamic Auto-Boost**; `1.3.68` expands support to all 15 7G100 SKUs (`4c54:5000..500E`) and exposes `debug.lsdrm_mcu_info` (MCU build date and GDDR6 MR8 Real/FM diagnostics).
- ✅ **Sandbox Direct Access, Dual-GPU Crash Isolation & Single-GPU Display Keep-Alive** (`LsDRM 1.3.72` + `LsGopFB 1.2.33` + `LsAccel 1.1.23` + `libvulkan_lisuan`): `IOAccelerator` sandbox proxy, log rate cap, and lockless display-pipe `pageoff`; Ring0 flow control, real `drm_syncobj`, `os_wait_from_cpu` hang hook, 92-step GPU soft-reset + VPU rebuild, and **Guilty-VM isolation**; `1.3.56` adds a **kernel fatal-fault circuit breaker** (`-lsnofaultbreaker`) and disables `libvulkan_gf.so` runtime assert traps; `1.3.66/1.3.67` add dual-sink GPU soft-reset MMIO quiesce (eliminating NMIPI panics), single-GPU `reset_storm` session eviction, and MHB last-fault sysctl; `1.3.69` switches single-GPU topology detection to a live online non-Lisuan PCI `IODisplay` walk; `1.3.71` uses `IOPCIPrimaryMatch` + Display-class guards to prevent HDA `0x5010` from hijacking `card0`; `1.3.72` unifies MCU telemetry behind a 2100 ms cache with passive zero-Mailbox temp/power sync and **keeps sole display scanout alive on single-GPU `reset_failed`** when PCIe remains live; `1.3.70` adds a root-only `/dev/dri/cardN` admin bridge (manual fan control with 20% safety floor, 18-Ch PVT, whitelisted BAR2 RO & read-only SPI, `-lsadminoff`).
- ✅ **Dual-Vector PCIe MSI, A1 Clock Gating & Silent Logs** (`LsDRM 1.3.32+` / all 4 kexts): Vector 0 fence fast path + Vector 1 MHB fault/thermal/DPE interrupts (`-lsnomiscirq`), default-ON **A1 hardware clock gating** (`-lscgoff`), and silent routine kernel logs by default (`-lsverbose` / `debug.ls*_verbose=0/1`).

### Hardware Video Decode & Encode (VideoToolbox)
- ✅ **Hardware Video Decode (VC9000D, `liblsvt_h264.dylib` + `LsDRM 1.3.50+`)**: Auto-registered into VideoToolbox for **H.264** (including interlaced MBAFF, 4K `60.4 FPS`), **HEVC 8/10-bit** (4K Main10 `75.7 FPS`), and **AV1 8/10-bit** (including dynamic Superres, 4K 10-bit `53.7–79 FPS`) with 4-way AVX2 non-temporal copies and cached SysMem decoder routing; bit-exact NV12/P010 output (**`max_diff=0`** vs FFmpeg). *(Note: 7G100 silicon does not support hardware VP8/VP9 decode.)*
- ✅ **Hardware Video Encode (VC9000E, `liblsvt_h264.dylib` + `LsDRM 1.3.50+`)**: Supports **H.264** (1080p BGRA `224.6 FPS`), **HEVC Main** (4K NV12 `86.7 FPS` / 4K BGRA `77.9 FPS`), **HEVC Main10 10-bit P010** (4K10 `80.3–124.5 FPS`, `x420`/`l10r`/`BGRA` inputs, opt-out via `LS_NO_VPU_ENC=1`), and capability-gated **4K AV1 (`'av01'`)** hardware encoding registration; split `gVpuDecLock`/`gVpuEncLock` + 200 µs sub-ms wait enables stall-free **simultaneous 4K10 decode + 4K encode + 3D compositing**. *(Note: official `gf_drv_video.so` does not expose AV1 encode and is cleanly bypassed via weak symbol gating.)*

### Native Hardware Audio
- ✅ **Native DP / HDMI Hardware Audio (PCI `4c54:5010`, `LsAudio 1.0.7` + `LsGopFB 1.2.16+`)**: Standalone `IOAudioFamily` kext (zero Lilu / `AppleALC`, coexists with onboard audio) with dynamic per-port hot-plug publishing (hides empty DP ports, `-lsaudioallpins` / `-lsaudiooff`), 44.1–192 kHz 16/24-bit LPCM, native Volume/Mute, pure MSI interrupts, `1.0.5` edge-MSI drain loop and 2-stage stall watchdog, `1.0.6` dual-sink GPU soft-reset MMIO quiesce coordination, and `1.0.7` HDA hotplug timeout guard.

### Power Management & Monitoring
- ✅ **Full-Stack ACPI S3 Sleep / Wake** (`LsDRM 1.3.72` + `LsGopFB 1.2.33` + `LsAudio 1.0.7`): Ring1 GCE DMA backs up the 80 MiB CF table and live VRAM with default VM-compressible pageable storage (`debug.lsdrm_s3_pageable=1` for 16/32/64 GiB hosts; `-lss3wired` for wired direct DMA); `LsGopFB 1.2.28/1.2.29+` offloads real S3 wake off `gIOPMWorkLoop` and returns `kIOPMAckImplied` immediately from `setPowerState(1)` (with `fS3WakeEpoch` generation tracking and `fInS3` MMIO guards), resolving the 20 s `IOPMStrictTreeOrder` sibling `LsDRM` wake deadlock and dark-screen wake issue; restores ReBAR / BAR0..5, artifact-free 4K@120 + 2K@60 dual displays, and DP audio on both macOS 15 and macOS 26.
- ✅ **Activity Monitor Per-Process GPU, `LisuanMonitor.app` & Dual-GPU Toggle / Dynamic Boost** (`LsDRM 1.3.72` + `LsGopFB 1.2.33` + `LsAccel 1.1.23` + `LisuanMonitor 1.0.11`): Native Activity Monitor GPU tab with card-wide and **per-process `% GPU` / `GPU Time`** (`-lsprocstatsoff`); `LisuanMonitor.app` reports 6 thermal sensors, power, voltage, 7 clock domains, BAR0 reserve, and utilization (with Dark/Light/System theme switching), manual Boost Lock, hysteresis **Auto Dynamic MCU Boost** (1836 ↔ 1998 MHz, default OFF; `lsautoboost=1` / `-lsboostoff`), and a **dual-GPU-only "Disable / Enable 7G100" switch with anti-blackout display protection** (`< 1 ms` display detach, idle clocks, Metal/Vulkan/VPU fallback to the other GPU, and instant re-enable).

### Roadmap
- ⏳ **Advanced DPE Direct Scanout**: Staged bringup for `Linear+DCC` compressed scanout, native `FP16` zero-shader HDR scanout, and independent hardware `Overlay (Epl1)`.
- ⏳ **Userspace Ring1 GCE Async Transfer Queue (`QF[1]`) & Ring 2 `VEM` Expansion**: Offload bulk transfers and 2D video scaling/CSC off 3D Ring0 for multi-engine concurrency.
- ⏳ **MMU Sparse Resources (`LS_GF_UPDATE_GPUVA`)**: Implement dynamic L2 PTE bind/unbind to unlock `MTLSparseTexture` and Metal 4 Placement Sparse.
- ⏳ **Display & Polish**: Four-port DSC 1.2b dynamic routing, intermittent Dell resolution-switch flicker investigation, and macOS 26 VRR re-verification.

---

## Architecture Overview

```text
+-------------------------------------------------------------------+
|  macOS Apps / WindowServer / CoreAnimation / Metal 3 / 4 / OpenCL |
+---------------------------------+---------------------------------+
|  NVMTLDriver.bundle (Metal 3/4) |       LisuanMonitor.app         |
|  libnvmtl_translate.dylib       |  (Menu bar + 60s graph + CLI)   |
+---------------------------------+----------------+----------------+
|  libvulkan_lisuan.dylib (ls-vk-bridge)           |                |
|  -> ELF Host: libvulkan_gf.so + libSC.so         | sysctl / IOKit |
+---------------------------------+----------------+                |
|   LsAccel.kext (1.1.23)         |   LsAudio.kext (1.0.7)          |
|   IOAccelerator proxy/surf sync |   Hot-Plug + S3 + Watchdog Audio|
+----------------+----------------+----------------+----------------+
| LsGopFB.kext   |         LsDRM.kext (1.3.72)                      |
| (1.2.33)       |  MMU/PT(64M) · DCC/CF · Ring0+1(GCE) · MSI2      |
| VRR/HDR/DSC/S3 |  Clock Gating · Boost · Evict · FaultBreaker · S3|
+----------------+--------------------------------------------------+
|   Lisuan LX 7G100 Hardware (PCI 4c54:5000..500E & 4c54:5010)      |
+-------------------------------------------------------------------+
```

---

## Repository Layout

| Directory / File | Description |
|---|---|
| `ls-drm/` | `LsDRM.kext` kernel rendering driver, hardware primitive verifier (`verify_hw_primitives.c`), and offline regression suite (`test_render_core_offline.c`) |
| `ls-gopfb/` | `LsGopFB.kext` (includes single-GPU `LsAmdGopFB` WSAA subclass, DDM display engine, VRR, HDR10, HAU ELD audio, hot-plug, DPMS, hardware VSync flip, and Gamma LUT) |
| `ls-audio/` | `LsAudio.kext` (standalone native `IOAudioFamily` DP/HDMI hardware audio driver for PCI `4c54:5010`; zero Lilu/AppleALC) |
| `ls-accel/` | `LsAccel.kext` (`IOAccelerator` sandbox proxy, surface GPU sync, and hardware DMA Blit presentation pipeline) |
| `ls-vk-bridge/` | `libvulkan_lisuan.dylib` Vulkan 1.3 bridge, ELF host loader, and IOKit DRM transport |
| `ls-metal-plugin/` | `NVMTLDriver.bundle` Metal 3 / 4 driver plugin, `stage2_metal_test` / `test_metal4` regression tests, and deployment scripts |
| `ls-vpu/` | `liblsvt_h264.dylib` VideoToolbox hardware video decoder (VC9000D) and encoder (VC9000E, incl. Main10) |
| `ls-gpu-monitor/` | `LisuanMonitor.app` native macOS real-time GPU monitor (Cocoa + IOKit + Metal) |
| `tools/` | Build/install helpers and `ls_gpu_stress.sh` / `ls_metal_burn.m` (7G100 GPU stress test, performance profiler, and zero-leak audit suite) |
| [LICENSE](LICENSE) | Full text of PolyForm Noncommercial License 1.0.0 |
| [how2Build.md](how2Build.md) | Complete environment setup, AMFI boot-args, build instructions, installation, and troubleshooting guide |
| [lisuan_ai.md](lisuan_ai.md) | Local AI inference guide for Ollama / `llama.cpp` native Vulkan backend (Chinese) |
| [Lisuan-7G100-性能总览.md](Lisuan-7G100-性能总览.md) | Verified graphics, compute, AI, ReBAR, and multi-engine performance overview (Chinese) |
| [Lisuan-待办与优化清单.md](Lisuan-待办与优化清单.md) | Detailed macOS 15 baseline snapshot, completed milestones, benchmarks, and optimization backlog (Chinese) |
| [macOS 26优化待办.md](macOS%2026优化待办.md) | macOS 26 Tahoe (Metal 4 / Liquid Glass / MetalFX) optimization and verification log (Chinese) |
| [Lisuan-路线图与进度总览.md](Lisuan-路线图与进度总览.md) | Architecture evolution and staged hardware test records (Chinese) |

---

## Quick Start

- For build instructions, OpenCore `boot-args`, and installation steps, see **[how2Build.md](how2Build.md)**.
- **Developer Tip**: **We strongly recommend having 2 monitors + 2 GPUs (keep 1 natively supported AMD GPU as a fallback display card).** If a new `.kext` build hits a single-GPU black screen at login, you can boot with the fallback card to inspect logs and recover, then remove it once stable to test pure single-GPU boot.
- You must download the official Linux/Ubuntu driver from Lisuan Tech to extract `libvulkan_gf.so`, `libSC.so`, and `gf_drv_video.so`: [https://www.lisuantech.com/driving-center/download?type1=4&type2=7&type3=2](https://www.lisuantech.com/driving-center/download?type1=4&type2=7&type3=2).
- Early exploratory history is archived on the `legacy-archive` branch; `main` contains only the active production driver stack and documentation.

### CLI FFmpeg Hardware Decode & Encode (VideoToolbox)

GUI apps (Safari / Chrome / QuickTime / IINA / OBS) automatically load `liblsvt_h264.dylib` via `NVMTLDriver.bundle`. Because CLI `ffmpeg` does not load the Metal plugin on its own, add the following function to `~/.zshrc` so the regular `ffmpeg` command uses 7G100 hardware acceleration automatically (survives `brew upgrade ffmpeg`; set `LS_NO_VPU=1` to bypass):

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

Reload with `source ~/.zshrc`, then run standard `ffmpeg` commands:

```bash
# Hardware decode (H.264 / HEVC 8&10-bit / AV1 8&10-bit)
ffmpeg -hwaccel videotoolbox -i input.mp4 -f null -

# Hardware encode (H.264 / HEVC 8&10-bit Main10)
ffmpeg -i input.mp4 -c:v h264_videotoolbox -b:v 8M out_h264.mp4
ffmpeg -i input.mp4 -c:v hevc_videotoolbox -b:v 8M out_hevc.mp4

# Full hardware transcode (VC9000D HW decode -> VC9000E HW encode)
ffmpeg -hwaccel videotoolbox -i input.mp4 -c:v hevc_videotoolbox -b:v 8M out.mp4

# Verify live hardware VPU job counters
sysctl debug.lsdrm_vpu_dec_jobs debug.lsdrm_vpu_enc_jobs
```

---

## License

- This repository is licensed under the **[PolyForm Noncommercial License 1.0.0](https://polyformproject.org/licenses/noncommercial/1.0.0/)** (noncommercial use, personal study, and technical research only) to remain license-compatible with upstream reference projects:
  - `ls-metal-plugin/` and the `IOFramebuffer` / `IOAccelerator` / Metal 3 translation architecture reference [NullMoth `nvidia-macos-driver`](https://github.com/NullMoth/nvidia-macos-driver) (PolyForm Noncommercial 1.0.0);
  - Hardware register definitions and command packet primitives are ported under the MIT terms of Lisuan's official Linux driver (`lisuangpu-dkms-262.2.0.56`, Dual MIT / GPL-2.0) and verified bit-for-bit offline via `verify_hw_primitives`;
  - Original source code in `ls-drm/`, `ls-gopfb/`, `ls-audio/`, `ls-accel/`, `ls-vk-bridge/`, `ls-vpu/`, and `ls-gpu-monitor/` is likewise governed by this repository's license without conflicting with the third-party terms above.
- Official closed-source Linux userspace binaries (`libvulkan_gf.so`, `libSC.so`, `gf_drv_video.so`) are **not included in this repository**. Users must download them directly from Lisuan Tech and comply with Lisuan Tech's software license agreement.

---

## Disclaimer

1. **Unofficial Community Project**: This is an independent personal research and community project with no official affiliation, endorsement, or technical support from **Lisuan Tech** or **Apple Inc.** All trademarks and patents belong to their respective owners.
2. **Provided AS-IS**: This software and documentation are provided "AS IS", without warranty of any kind, express or implied, including but not limited to warranties of merchantability, fitness for a particular purpose, or non-infringement.
3. **Kernel & Hardware Risk**: This project includes third-party macOS kernel extensions (`.kext`) running in Ring 0, which can cause Kernel Panics, unbootable black screens, data loss, or hardware anomalies in extreme cases. **Always test on a non-production machine and back up your data and EFI bootloader beforehand.**
4. **Reduced System Security**: Loading unsigned kexts and a third-party Metal driver requires disabling SIP and setting `amfi=0x80 amfi_get_out_of_my_way=0x1`, which significantly lowers macOS code-signing and library validation protections. Use at your own risk.

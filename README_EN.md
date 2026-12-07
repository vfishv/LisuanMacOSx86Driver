# Lisuan LX 7G100 Founders Edition — macOS 15 (x86_64) GPU Driver Stack

**English** | [中文](README.md)

> Full-stack open-source macOS 15 Sequoia (`x86_64`) GPU driver, Metal 3 / Vulkan 1.3 rendering pipeline, VideoToolbox hardware video decode/encode engine, and native hardware monitor app for the **Lisuan Tech LX 7G100 Founders Edition** (PCI `4c54:5006`, 48 CU / 12 GiB GDDR6, FW `v2.7.2_80a8b7`).
>
> **Community Group (QQ)**: `1125744009`

---

## Known Issues

- Changing display resolution may cause a black screen or flickering (e.g. flickering observed when switching resolutions on a Dell monitor).
- Heavy 3D / WebGL games (e.g. Saltline / Aquarium) and dual-head 4K@120Hz desktop now run with zero hangs/watchdogs on `LsDRM 1.3.50` + `LsGopFB 1.2.21` + `LsAccel 1.1.14` + `LsAudio 1.0.4` + `NVMTLDriver DF7753D7` + `libvulkan_lisuan C41CDE64` + `liblsvt_h264 4805B8D2`, with **`LsDRM 1.3.50` + `liblsvt_h264 4805B8D2` VPU hardware stability fixes (64 KiB SysMem BO rounding eliminating MHB L2 page fault storms on 720p/non-64K reference frames + VC9000D/E 12-bank MHB flush `get_addr_2k` and opcode-checked RREG/JMP patching eliminating stray `BAR0[0x0]` writes + VCMD error auto-reset `debug.lsdrm_vpu_err_resets=0`)**, **`LsDRM 1.3.49` lock-free tiled scanout detile and WindowServer-active Ring0 contention cap (`debug.lsdrm_ws_app_cap=1`)**, **zero-copy `WindowServer` intermediate compositing surfaces (eliminating `5.2 GB` of redundant 4K/2K CPU readback `memcpy -99.3%` + Ring1 GCE 2D Tiled direct-to-BAR0 scanout safety net + `debug.lsdrm_irq_spin_us=20` trimmed MSI fence spin, lifting desktop output `62.4 → 146.4 fps (2.35×)` with `-64%` CPU/frame, `-85%` GPU/frame, and `4% → 53.3%` main-thread idle headroom)**, **lock-split VPU off global `gLock` (true 4-way VC9000D + VC9000E + Ring0 3D + Ring1 GCE parallelism) + 200 µs sub-ms VCMD wait**, default-on hardware DCC/CF VRAM compression, 64 KiB huge pages, dual-vector PCIe MSI (Vector 0 fence fast path + Vector 1 MHB fault/thermal/opt-in display IRQ), A1 hardware clock gating, MCU Boost Lock (`1836 → 1998 MHz`), guilty-VM isolation, `os_wait_from_cpu` hang blind-spot fix, **default-ON 2D Tiled cross-process `IOSurface` shared VRAM (`debug.lsdrm_surfshare=1`, `row % 32` verified bit-exact across all 7 non-zero `dst_sub256` remainders on silicon, plus sandbox-safe `ls_nvk_surfshare_caps` probe and `pipe()` dummy-fd fallback unlocking Chrome/Electron/Safari GPU sandboxes) + Ring1 GCE hardware 2D macro/sub-tile detile `pageoff` + exact VA-range `SURF_PUBLISH` PT cache invalidation (`pub_cache_hits` `1.81% → 99.95%`)**, **4-wave high draw-call optimization + `IOSurfaceCopyValue`/`CFSTR`/lock-free `_surfMonitor` hot-path slimming (Chrome WebGL Aquarium 10,000 fish `10 → 40 FPS` / `4.0×`, 30,000 fish `25–26 FPS`, 10k-draw encode `19.4×` / `132.2 FPS`, IOSurface bind `2.70×`)**, DP VESA Full Range output, dynamic per-port hot-plug DP/HDMI hardware audio, zero-exclusion allowlist (`*`), PCIe `maxTransferRate` fallback, and hardened cross-process single-plane `IOSurface` publish/sync ordering; remaining items are tracked below and in [Lisuan-待办与优化清单.md](Lisuan-待办与优化清单.md).

---

## Verified Hardware & Software Environment

| Item | Verified Version |
|---|---|
| **GPU Model** | **Lisuan Tech LX 7G100 Founders Edition** (PCI `4c54:5006`, 48 CU / 12 GiB GDDR6, FW `v2.7.2_80a8b7`) |
| **Operating System** | **macOS 15.7.9 Sequoia** (Build `24G830`, `x86_64`) |
| **Bootloader** | **OpenCore `1.0.8`** (`REL-108-2026-09-27`) |
| **Xcode / SDK / KDK** | **Xcode `26.3`** (`17C529`) · **macOS SDK `26.2`** (`25C58`) · **Apple Clang `17.0.0`** · **`KDK_15.7.9_24G830.kdk`** (also builds on Xcode 16.4 / macOS 15.5 SDK in CI) |
| **Required `boot-args`** | `amfi=0x80 amfi_get_out_of_my_way=0x1` (see notes below and [how2Build.md](how2Build.md)) |
| **Official Ubuntu Driver** | [Lisuan Tech Driver Download Center (Linux / Ubuntu)](https://www.lisuantech.com/driving-center/download?type1=4&type2=7&type3=2) |

---

## Feature Matrix & Roadmap

| Status | Category | Feature | Details |
| :---: |---|---|---|
| ✅ | Display | Pure Single-GPU Mixed-Refresh Dual-Display (4K@120Hz + 2K@60Hz), DP VRR (48–120Hz), VESA Full Range, HW Cursor, 10-bit & HAU Audio Bridge (`LsGopFB 1.2.16`) | Boots standalone without a secondary GPU; supports extended mixed-refresh dual displays (4K@120Hz HBR3+DSC+1C4P PLL + 2K@60Hz), **DP Adaptive-Sync / FreeSync VRR twin modes** (System Settings shows both "Variable 48–120 Hz" and fixed 120/60/50 Hz with zero-flicker fast switch, `-lsvrroff` override), **native hardware cursor plane** (`DISP_CURSOR_PLANE`, `debug.lsgopfb_hwcursor=1`), 10-bit scanout (`DISP_FB_FMT_X2R10G10B10` / `kIO30BitDirectPixels` + ABI v4 `scanout_30bit`), **`1.2.16` DP VESA Full Range (0–255 / 0–1023, `MSA MISC0[3]=0` fixing washed-out blacks on Dell U2725QE, live zero-blanking `debug.lsgopfb_dp_range=0/1` toggle) + lossless 10-bit identity Gamma LUT bypass**, 256×30-bit hardware CRTC Gamma LUT (with 15s reconnect all-black LUT guard and live `debug.lsgopfb_gamma` toggle), VSync-edge atomic flip, `Rback_Vcounter` phase-locked VBL, plus GPU-side HAU/ELD DP audio wiring and multi-head HDR sysctl aggregation |
| ✅ | Display | Pre-Reserved Idle Head 1 Hot-Plug, HPD Sleep Wake & DPMS (`LsGopFB 1.2.13`) | Pre-reserves an idle 64 MiB Head 1 on single-monitor cold boot for instant secondary DP hot-plug (`1.2.13` fixes geometry sync and reconnect black-LUT black screen); supports Display Sleep hot-plug wake via `IODisplayWrangler` and DPMS sleep/wake recovery |
| ✅ | Display | 7G100 Hardware DMA Blit + Double-Buffered Atomic VSync Flip | 100% hardware presentation; waits for the previous frame's flip latch before blitting, eliminating window-drag tearing |
| ✅ | Rendering | Metal 3 / Vulkan 1.3 / OpenCL Hardware Acceleration (`NVMTLDriver AF0F45D8` + `libnvmtl_translate v3.2` + `libvulkan_lisuan 41EDA54E`) | `NVMTLDriver.bundle` (NullMoth 3.2 stability fixes, hardened cross-process single-plane `IOSurface` publish/sync ordering, PCIe `maxTransferRate` fallback, Stage 1+2A 2D Tiled cross-process shared VRAM gating with `row % 32` pitch relaxation + sandbox `ls_nvk_surfshare_caps`/`pipe()` fallback, and 4-wave tiered compact `VkDescriptorSetLayout` / SPIR-V compact binding renumbering / incremental per-set bind / zero-ARC / Wave 4 address-table shadow & coalesced vertex-buffer bind optimizations) + `libnvmtl_translate` v3.2 + `libvulkan_lisuan.dylib` (includes `libSC.so` DAGCombiner `MVT::i8` shift infinite-loop fix, `libvulkan_gf.so` `os_wait_from_cpu` monotonic wall-clock + `LS_GF_SYNC_WAIT` hang blind-spot fix, `SURF_OPEN_V2`, and sandbox-safe `ls_nvk_surfshare_caps`); Geekbench 7 Metal `12010` / OpenCL passes |
| ✅ | Rendering | Full App-Sandbox Direct Access & Log Rate Cap (`LsAccel 1.1.13`) | `IOAccelerator` sandbox proxy; zero crashes across WindowServer / Safari / Chrome / WeChat / IDEs; live `PerformanceStatistics` GPU telemetry, per-process `IOAccelSubmitter2` stats (Activity Monitor `% GPU` / `GPU Time`), cross-process shared VRAM lifetime pinning, reverse DMA `pageoff`, pre-flip VSync wait, `IOSurface::getLockSeed()` ABI v2 zero-copy coherence, 10-bit `X2R10G10B10` scanout handling (zero-copy DMA Blit for `l10r` + accurate `BGRA`/`RGhA` 8↔10-bit conversion), `start()` pre-caching of 9 hot `OSSymbol *` pointers, and `1.1.13` 200/s kernel log rate cap |
| ✅ | VRAM | Full 12 GiB GDDR6 & Zero-Leak Resource Management | 128 concurrent VMs, dynamic 65,536 BO table per process, free-only interval allocator, 262K O(1) umap table, 100% zero leak on process exit / logout |
| ✅ | Performance | Dedicated Hardware Copy Ring1 (`RB_INDEX_GCE`) + On-Chip VRAM → BAR0 Zero-Copy Scanout & Exact VA-Range PT Cache (`LsDRM 1.3.36` + `LsAccel 1.1.12` + `NVMTLDriver AF0F45D8`) | Enables the 7G100 independent hardware copy engine **Ring1 (`RB_INDEX_GCE`, BAR2 `0x10010..0x1001c`)** using `procid=0` + 1:1 MMU bypass to execute 4K@120Hz zero-copy scanout blits in true hardware parallel with 3D/Compute Ring0 (live `debug.lsdrm_gce_blit=0/1` toggle, `-lsgceoff` kill switch); combined with **`1.3.35+` exact VA-range invalidation on the `SURF_PUBLISH` dual-slot ping-pong PT cache** (unrelated transient BO unmaps never evict scanout PT entries, lifting live `debug.lsdrm_pub_cache_hits` hit rate from `1.81%` to **`99.95%` (`198,170/198,268`)**, plus `pub_cache_misses`/`pub_cache_invs` sysctls), 16-slot ping-pong buffers, on-die GDDR6 restore, `UNPUBLISH`, and `IOSurface::getLockSeed()` checks (`gce_blits/zc_blits = 13,073/13,073 [100%]`, `WindowServer` Ring0 GPU **`297.9 → 120.2 ms/s [-59.6%]`**, Ring0 `submits/s` **`-28.9%`**, zero corruption/tearing/flicker; defaults to `zerocopy=1`, `gce_blit=1`) |
| ✅ | Performance | App → WindowServer 2D Tiled Cross-Process IOSurface VRAM Sharing Default-ON (`row % 32` + Sandbox-Wide) & Ring1 GCE 2D Hardware Detile (`LsDRM 1.3.36` + `NVMTLDriver AF0F45D8` + `libvulkan_lisuan 41EDA54E`) | Removes the forced-`LINEAR` 4K regression: **Stage 1** (WindowServer scanout bypass preserving `OPTIMAL+DCC+zerocopy+GCE`, zero-pollution `EXISTING_ONLY` probing, `<256 KiB` size gate, weak `NSMapTable` cache) + **Stage 2A** (`SURF_OPEN_V2` 2D Tiled shared VRAM + Ring1 `RB_INDEX_GCE` 112 B hardware 2D macro/sub-tile detile `pageoff`, 170/170 byte-identical to `libvulkan_gf.so`; `1.3.35` relaxes 2D Tiled row pitch to `row % 32` for arbitrary window widths while keeping Linear fallback strictly at `row % 256`) + **`1.3.36` defaults `debug.lsdrm_surfshare=1` ON at boot** (`-lssurfshareoff` boot kill switch & live `sysctl` toggle) + **Sandbox `EPERM` Fix** (`libvulkan_lisuan 41EDA54E` zero-side-effect `ls_nvk_surfshare_caps()` probe via `IOAccelLsDRMClient` + `NVMTLDriver AF0F45D8` `/dev/null`→`pipe()` dummy-fd fallback, unlocking Chrome/Electron/Safari strict GPU sandboxes: double-deny sandbox throughput jumps `79.2 → 336.6 FPS / +4.25×`, `pageoffs_tiled +11/11`); live desktop: `32,252+` zero-copy 2D Tiled cross-process submits, `103/103` GCE detile `pageoff_fail=0`, `2560×1440` dual-process **`75.2 → 554.3 FPS (7.37×, 1.80 ms/frame)`**, `[WS-5]` **`1050.1 FPS`**, `test_surfshare_2proc` **13/13 bit-exact** across all 7 non-zero `dst_sub256` remainders `+32..+224 B` (2,134,016 pixels, 0 errors), `777×555`, `512×256 RGBA16F`, `2560×38` menu-bar sub-tile strip, and clean non-32B (`row=4016`) fallback, `--ws-preflight` 9/9 PASS, `reset_count=0`, `mhb_pf=0` |
| ✅ | Performance | 7G100 Hardware DCC / CF VRAM Compression Pool + 64 KiB VRAM Huge Pages Enabled by Default (`LsDRM 1.3.26`) | (1) **Hardware DCC/CF Pool**: matches Linux `lisuan_gem.c:1710` by placing the CF table at the bottom of `dom_invisual_vram` (`0x10000000`, `cl_base=0x00800`, `MMIO 0x18034=0x04000800`, `DMC=0x89240492`), reserves the full `80 MiB` (`[0x10000000..0x15000000)`) from the silicon-measured 6-MHB `22/21` expansion law plus top `373 MiB gap_size`, default ON (`debug.lsdrm_cf_enable=1`, `-lscfoff` kill switch); (2) **64 KiB VRAM Huge Pages (`MEM_TYPE_64KB`)**: matches Linux `lisuan_drv.c:310` / `lisuan_vm_cpu.c:61,195-219` with strictly segregated 4K/64K per-VM VA pools (zero L1 PDE clash) and `>= 64 KiB` eligibility (zero 256 MiB BAR0 bloat), default ON (`debug.lsdrm_huge_page=1`, `-lsnohugepage` kill switch), adding **`+9.8% ~ +15.6%`** 4K 64 MiB RT write bandwidth on top of DCC (uncompressed `197 → 221–228 GB/s`, DCC `377 → 414–419 GB/s`); cold-boot verified across `test_cf_profile` 20/20, `test_cf_decode3` 7/7, `--ws-preflight` 9/9, and VC9000E/D encode+decode 4/4 (`0` errors, `reset_count=0`) |
| ✅ | Performance | `NVMTLDriver` `-O2` + 4-Wave High Draw-Call Optimization (Tiered Descriptors / SPIR-V Renumbering / Incremental Bind / Zero-ARC / Wave 4 Table Shadow & Coalesced VB Binds) + Unlocked Ahead Submit + Default BAR0 GDDR6 + Compute PSO Cache + Async Upload Pool + Fused `SurfaceOut` (`AF0F45D8`) | **High Draw-Call Optimization Waves 1–4 (`76955217 → AF92E485 → 60ACE3FD → D3E34CAC → AF0F45D8`)**: tiered per-stage `VkDescriptorSetLayout` (`UBO_ONLY` bindings `0`/`1`, `TEX16` bindings `0..33` with 0 SSBO/STEX, `FULL` 321 fallback, opt-out `NVMTL_COMPACT_DESC_LAYOUT=0`) + SPIR-V binding renumbering + incremental per-set `vkCmdBindDescriptorSets` (`NVMTL_NO_INCR_BIND=1` opt-out) + zero-clock `nvmtl_trace_on()` + zero-ARC `_embState`/`nvmtl_bytes_ring_ptr`/`__unsafe_unretained` bind paths + `nvmtl_snapshot_set_c` `last_p == p` fast paths + **Wave 4**: contiguous `buf_addr[2][32]` 256 B `memcpy` shadow, `TEX16` 16-slot trim (-896 B/draw `bzero`), `NVMTL_TABLES_PER_PAGE 256 → 1024` (4× fewer page flips, same 96 MiB pool cap), coalesced contiguous `vkCmdBindVertexBuffers[2]`, O(1) `dispatch_once`+relaxed `supportsFamily:`, and specialized 2-offset `nvmtl_bind_graphics_sets`; slashes `libvulkan_gf.so` Chrome GPU CPU share from **66.1% to < 2.5%**: **Chrome WebGL Aquarium 10,000 fish `10 → 40 FPS (4.0×)`, 30,000 fish `25–26 FPS` with sandbox zero-copy (`WindowServer` CPU `58.7% → 49.6%`)**, Metal 10k-draw microbench **`12.6 → 132.2 FPS (10.5×; encode 71.26 → 3.67 ms / 19.4×)`**, 2k Three.js multi-material draws **`34.1 → 117.9 FPS (3.46×; encode 22.25 → 2.82 ms / 7.9×)`**; stacked with unlocked `nvmtlSubmitAheadUnlocked` (`CrGpuMain` lock stalls `69.3% → 0.0%`), default `<= 256 KiB` / `48 MiB` BAR0 GDDR6 VRAM (indexed draw VRAM residency `8.1% → 99.7%`), SHA-256 Compute PSO LRU cache (`6.9×`), 16-slot `HOST_CACHED` async upload pool (`2.71×`), and fused `SurfaceOut` (`+43.7%`) |
| ✅ | Stability | GPU Hang Soft-Reset, Guilty-VM Fault Isolation & VPU Recovery (`LsDRM 1.3.28`) | Full port of `gf_reset_hw` (92-step MMIO bit-verified); automatically rebuilds VC9000D/E VCMD after soft-reset; `1.3.28` adds **guilty-VM fault isolation** (quarantines hung clients to protect desktop stability) and `LsDRMGetTelemetry` |
| ✅ | IRQ / Power | Dual-Vector PCIe MSI (Vector 0 Fence Fast Path + Vector 1 Misc Faults/Thermal) + Default-ON A1 Clock Gating (`LsDRM 1.3.32`) | `1.3.29–1.3.31` enable PCIe MSI fence wakeup (`debug.lsdrm_irq_wait=1`) and A1 hardware clock gating (`debug.lsdrm_cg=1`, `-lscgoff`); **`1.3.32` enables 2-Vector MSI** (`configureInterrupts(2,2)` last 2 slots, verified `debug.lsdrm_msi_vecs=2`): Vector 0 runs dedicated `ls_gf_clear_fence_irq()` fast path, Vector 1 handles MHB PageFault/`Cl_illegal` (`debug.lsdrm_mhb_{pf,cl_ill}`), MCU thermal MailBox (`debug.lsdrm_irq_therm`), and opt-in DPE (`debug.lsdrm_irq_dpe_en=0/1`), keeps VPU VCMD `0x3c000000` masked, adds independent Vec0/Vec1 storm guards, and supports `-lsnomiscirq` override |
| ✅ | Monitoring | Activity Monitor Card + Per-Process GPU Stats & `LisuanMonitor.app` (`LsDRM 1.3.16` + `LsAccel 1.1.10`) | Native macOS Activity Monitor GPU tab / `⌘4` history graphs show live GPU utilization, temperature, fan, VRAM, and **per-process `% GPU` / `GPU Time`** (published via `LsVkProcSubmitter : IOAccelSubmitter2`, verified across 11 live processes, opt-out via `-lsprocstatsoff`); `LisuanMonitor.app` (`1.0.1`, gold 7G icon) provides 6 on-die thermal sensors, power, voltage, 7 clock domains, and 25 Hz utilization |
| ✅ | Power | Full-Stack System S3 Sleep / Wake (`LsDRM 1.3.47` + `LsGopFB 1.2.21` + `LsAudio 1.0.4`) | Verified real ACPI S3 sleep/wake across display, Metal/Vulkan/CF VRAM, and DP audio: suspend saves the 80 MiB hardware CF/CL table + all live Invisible VRAM via Ring1 GCE DMA followed by CPU PT Arena + BAR0 backup; resume quiets sibling `HDAU@0,1` to restore 7G100 `ExtCap 0x15` ReBAR (`0x940→0x840`) and `BAR0..5` (DMC ready in `0 ms`), restores PT+BAR0 in `14–21 ms`, restores CF/CL + Invisible VRAM via Ring1 GCE DMA and immediately frees temporary host RAM (`debug.lsdrm_s3_invis=0/1` toggle + OOM fallback); **`LsDRM 1.3.47` enables VM-compressible pageable backup by default (`debug.lsdrm_s3_pageable=1`)** — using a transient `<=16 MiB` wired bounce buffer (freed before S3) + lazy 4 MiB `IOMallocPageable` chunks (`2,301 MiB`, `pg=2301MiB wired=0MiB`, restored in **`702 ms`** / total **`724 ms`**, auto-fallback to `IOMallocAligned` & streaming-free per chunk for safe out-of-box S3 on 16/32/64 GiB systems), while `-lss3wired` / `lss3pageable=0` / `debug.lsdrm_s3_pageable=0` switches to zero-copy 16 MiB wired direct DMA (`2,161 MiB` restored in **`408 ms`** / total GPU wake **`423 ms`**); `LsGopFB 1.2.21` waits on `LsDRMS3WaitReady`, runs `display_device_hw_init` (`4 ms`) + dual-head S3 modeset (4K@120Hz + 2K@60Hz artifact-free) + `familyDidWake` + HW cursor restore; `LsAudio 1.0.4` asynchronously restores HDA controller, AFG D0, and PCIe MSI (`73 ms`, `0` retries, `eld_mask=9`/`published=9`, pure MSI playback); zero `mhb_pf`, zero `mhb_cl_ill`, zero GPU resets |
| ✅ | Performance | 4K@120Hz Desktop Submission & `WindowServer` Overhead Optimization (P1-A + P1-B + P3) | Completed Compute PSO cache (`6.9×`), async upload pool & query cache (`2.71×`), dedicated `RB_INDEX_GCE` (Ring1) hardware copy ring (`WindowServer` Ring0 GPU **`-59.6%`**), kernel `pa0`/`OSSymbol` pre-caching, and 2D Tiled cross-process shared VRAM + GCE hardware 2D detile (opt-in via `debug.lsdrm_surfshare=1`) |
| ✅ | Audio | Native DP / HDMI Hardware Audio Output with Dynamic Hot-Plug (`LsAudio 1.0.1` + `LsGopFB 1.2.16`, PCI `4c54:5010`) | Standalone native `IOAudioFamily` kext (zero Lilu / zero `AppleALC` / zero `AppleHDA` patching; coexists cleanly with onboard Realtek audio) directly driving the 7G100 HDA controller (`GCAP=0x4001` 4 OSS / 64OK, Codec `0x4c545020` @ CAD 1) and GPU HAU ELD FIFO; `1.0.1` adds **dynamic per-port hot-plug publishing** (only connected displays such as `DELL U2725QE` / `HD270 DP` appear in Sound Settings, empty DP ports stay hidden, stable per-port `GlobalUniqueID`, `-lsaudioallpins` debug override), 44.1/48/96/192 kHz × 16/24-bit stereo LPCM, pure-integer zero-SSE clipper (`0 LSB` error) + native Volume slider & Mute, pure MSI interrupts (`msi=1`, `timer_cnt=0`), and `-lsaudiooff` kill switch |
| ✅ | Media | Hardware Video Decode Engine (VC9000D VCMD + `gf_drv_video.so`) | Verified 22 hardware profiles on macOS 15 silicon; H.264 128×128 first-frame hardware NV12 output matches FFmpeg software decode with **0 error (`max_diff=0`)** |
| ✅ | Media | VideoToolbox Hardware Video Decoder Plugin (`liblsvt_h264.dylib 4805B8D2` + `LsDRM 1.3.50`) | Auto-registered via `NVMTLDriver.bundle`; pairs **`LsDRM 1.3.50` lock-split VPU (`gVpuDecLock` off global `gLock`, `hw_pid_vpu_pins` eviction protection, 200 µs sub-ms VCMD wait, 12-bank MHB flush via `get_addr_2k`, 64 KiB SysMem BO rounding, and VCMD error auto-reset)** with runtime-dispatched 4-way AVX2/SSE2 non-temporal plane copy and cached SysMem decoder domain routing; supports **H.264** (720p/1080×1080/1920×800/1080p `188.9 FPS`, **4K `60.4 FPS`**, `mhb_pf=0`), **HEVC 8/10-bit** (720p `228.9/176.9 FPS`, **4K Main10 `75.7 FPS`**), and **AV1 8/10-bit** (720p `290.7/230.3 FPS`, **4K 10-bit `53.7 FPS`**, Chrome multi-tab pause/switch & dynamic resolution-change deadlocks fixed); 4K10 plane copy `4.25 → 1.64 ms / 2.6×`, NV12/P010 output matches FFmpeg software decode with **0 error (`max_diff=0`)** |
| ✅ | Media | VideoToolbox Hardware Video Encoder Engine (VC9000E, H.264 / HEVC, `LsDRM 1.3.50`) | Bundled into `liblsvt_h264.dylib` (auto-registered, opt-out via `LS_NO_VPU_ENC=1` / `LS_VPU_NO_SIMD=1`); `VTCompressionSession` hits hardware natively (`UsingHardwareAcceleratedVideoEncoder=TRUE`); pairs **`LsDRM 1.3.50` dedicated `gVpuEncLock` + 200 µs sub-ms wait + 12-bank MHB flush + opcode-checked RREG/JMP patching (preserving `reg_pool[0..1]` snapshots across processes)** with single-pass 16-pixel AVX2 BT.709 `BGRA→NV12` (`9×` faster, 0-byte diff) and 4-way non-temporal AVX2 BAR0 upload; verified **H.264** (1080p BGRA screen-record **`224.6 FPS`**) and **HEVC** (1080p BGRA **`241.1 FPS`**, **4K NV12 `86.7 FPS`**, **4K BGRA screen-record `77.9 FPS`**) with zero errors; **3-way simultaneous 4K10 decode (`52–53 FPS`) + 4K encode (`41.1 FPS`, up from `16.7 FPS` / `2.46×` on `1.3.36`) + 3D composite (`316–445 FPS`) runs stall-free** (`debug.lsdrm_vpu_parallel=137`, `mhb_pf=0`, `vpu_err_resets=0`, `reset_count=0`; note: official `gf_drv_video.so` does not expose AV1 encode) |
| ✅ | Compatibility | Zero-Exclusion Allowlist (`nvmtl-allow.txt` = `*`, `NVMTLDriver 77C6A8A1`) | Re-enabled `SecurityAgent` via safe no-op compute pipeline for unsupported stage-in layouts (fixing `SIGFPE` logout), and cleared `-VTDecoderXPCService` / `-WallpaperVideoExtension` via read-only shared shader cache fallback (`/Library/GPUBundles/nvmtl/{aircache,spvcache}`) + `prewarm_vt_cache`; cold-boot verified with both XPC services running `NVMTLDriver` with 0 crashes |
| ✅ | Display | DP HDR10 Static Metadata Output (`LsGopFB 1.2.14` → `1.2.15`) | Implemented EDID CTA-861 Ext `0x06` (ST 2084) parsing, BT.2020/BT.2100 10-bpc VSC SDP + VESA Full Range + DRM InfoFrame SDP (`0x87` v1.3), double-buffered zero-flicker SDP FIFO live updates, `kIOFBHDRMetaDataAttribute` (`'hdrm'`), automatic CRTC Gamma LUT bypass while HDR is active, and `-lshdroff` kill switch; enabling Smart HDR on Dell U2725QE live-refreshes `IOFBTimingRange` and 53 HDR10 twin modes without reboot and exposes the native macOS System Settings HDR switch; `1.2.15` adds multi-head `debug.lsgopfb_hdr*` sysctl visibility and control |
| ✅ | Rendering | WebGL Single-Element Sampler Array Fix (`fps3ademo-saltline` White Screen, `libnvmtl_translate FF0EEC74`) | Patch [translator-single-element-sampler-array.patch](patches/translator-single-element-sampler-array.patch) fixes `metal2vulkan` rejecting Three.js/ANGLE `array<sampler, 1>` (`byval([1 x ptr addrspace(2)])`), eliminating GPU process crashes and WebGL white screens; integrated into CI and verified on hardware |
| ✅ | Stability | `LsDRM` Ring0 Flow Control / `kcmd` Guard / Real `drm_syncobj` / High-DMA Limits & WindowServer 40s Watchdog Fix (`LsDRM 1.3.26` + `libvulkan_lisuan 6ED78880`) | Ring0 `mmio_head` free-space checks, 64 KiB `kcmd` (2048-slot) retirement guard, lock-free non-stealing `procid` eviction, real `LS_GF_CS` `signal_objects` + `DRM_IOCTL_SYNCOBJ_WAIT`, and WindowServer/Blit high-priority gate + `hw_limit=4` (`per_owner_cap=2` matching Linux `lisuan_ring.c:110`); `1.3.21+` raises `LS_MAX_DMA_PER_CS` to `1000` and `LS_MAX_CS_SYNCOBJS` to `256` (heap path for `>16`), guards VPU `dma_count==0` dispatch from hijacking GFX fences, adds `LS_GF_CS` error logging and `WAIT_SUBMIT >5s` binary syncobj drain fallback (`reset_count=0`, `syncobj_timeouts=0`, `--ws-preflight 9/9 PASS`) |
| ✅ | Advanced | Overclock & Auto Dynamic MCU Boost Toggles (1836 ↔ 1998 MHz, `LsDRM 1.3.51` + `LisuanMonitor 1.0.3`) | Supports manual Boost Lock (`debug.lsdrm_boost`) plus a dedicated-workloop hysteresis Auto Dynamic Boost governor (`debug.lsdrm_auto_boost`, default `0` OFF; when enabled, engages `1998 MHz / GL2 864 MHz` after `>=50%` Ring0 load for `200 ms` and releases after `<25%` idle for `2.5 s`, with `lsautoboost=1` / `-lsnoautoboost` / `-lsboostoff` boot-args) and dual interactive switches in `LisuanMonitor.app` |
| ✅ | IRQ | MSI Misc Vector (Vector 1: MHB Fault / Thermal / Opt-In Display IRQ, `LsDRM 1.3.32`) | Cold-boot verified (`debug.lsdrm_msi_vecs=2`, contiguous MSI vectors `0x0a/0x0b` in `ioreg`, `verify_hw_primitives` 55/55 bit-identical, `spurious=0`/`storm=0`/`mhb_pf=0`/`reset_count=0`) |
| ✅ | UX | Silent Kernel Logs by Default (`-lsverbose` Boot-Arg + Live RW `sysctl`, `LsDRM 1.3.38+` / `LsAccel 1.1.14` / `LsGopFB 1.2.17+` / `LsAudio 1.0.2+`) | Zero routine kernel log noise during daily use while always logging errors/warnings/resets; opt-in via `-lsverbose` or live `debug.ls*_verbose=0/1` |

---

## Architecture Overview

```text
+-------------------------------------------------------------------+
|  macOS Apps / WindowServer / CoreAnimation / Metal 3 / OpenCL     |
+---------------------------------+---------------------------------+
|   NVMTLDriver.bundle (Metal 3)  |       LisuanMonitor.app         |
|   libnvmtl_translate.dylib      |  (Menu bar + 60s graph + CLI)   |
+---------------------------------+----------------+----------------+
|   libvulkan_lisuan.dylib (ls-vk-bridge)          |                |
|   -> ELF Host: libvulkan_gf.so + libSC.so        | sysctl / IOKit |
+---------------------------------+----------------+                |
|   LsAccel.kext (1.1.14)         |   LsAudio.kext (1.0.4)          |
|   IOAccelerator proxy/rate cap  |   Dynamic Hot-Plug + S3 DP Audio|
+----------------+----------------+----------------+----------------+
| LsGopFB.kext   |         LsDRM.kext (1.3.51)                      |
| (1.2.21)       |  MMU/PT(64K) · DCC/CF · Ring0+Ring1(GCE 2D) · MSI2|
| VRR/HDR/HAU/S3 |  Clock Gating · Boost · Guilty VM · VPU-Split·S3  |
+----------------+--------------------------------------------------+
|   Lisuan LX 7G100 Founders Edition Hardware (4c54:5006 & 5010)    |
+-------------------------------------------------------------------+
```

---

## Repository Layout

| Directory / File | Description |
|---|---|
| `ls-drm/` | `LsDRM.kext` kernel rendering driver, hardware primitive verifier (`verify_hw_primitives.c`), and offline regression suite (`test_render_core_offline.c`) |
| `ls-gopfb/` | `LsGopFB.kext` (includes single-GPU `LsAmdGopFB` WSAA subclass, DDM display engine, VRR, HDR10, HAU ELD audio, hot-plug, DPMS, hardware VSync flip, and Gamma LUT) |
| `ls-audio/` | `LsAudio.kext` (standalone native `IOAudioFamily` DP/HDMI hardware audio driver for PCI `4c54:5010`; zero Lilu/AppleALC) |
| `ls-accel/` | `LsAccel.kext` (`IOAccelerator` sandbox proxy and hardware DMA Blit presentation pipeline) |
| `ls-vk-bridge/` | `libvulkan_lisuan.dylib` Vulkan 1.3 bridge, ELF host loader, and IOKit DRM transport |
| `ls-metal-plugin/` | `NVMTLDriver.bundle` Metal 3 driver plugin, `stage2_metal_test` regression tests, and deployment scripts |
| `ls-vpu/` | `liblsvt_h264.dylib` VideoToolbox hardware video decoder (VC9000D) and encoder (VC9000E) |
| `ls-gpu-monitor/` | `LisuanMonitor.app` native macOS real-time GPU monitor (Cocoa + IOKit + Metal) |
| [LICENSE](LICENSE) | Full text of PolyForm Noncommercial License 1.0.0 |
| [how2Build.md](how2Build.md) | Complete environment setup, AMFI boot-args, build instructions, installation, and troubleshooting guide |
| [Lisuan-待办与优化清单.md](Lisuan-待办与优化清单.md) | Current baseline snapshot, completed milestones, and P1/P2 optimization backlog (Chinese) |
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

# Hardware encode (H.264 / HEVC)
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

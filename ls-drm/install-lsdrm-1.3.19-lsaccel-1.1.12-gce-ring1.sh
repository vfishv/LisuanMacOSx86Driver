#!/bin/bash
#
# LsDRM 1.3.19 + LsAccel 1.1.12 联合安装脚本（P3 内核态 120Hz 减负 + 独立 GCE 拷贝环 Ring1）：
#
#   - LsDRM 1.3.19 (ls-drm/ls_hw_primitives.{h,c}, ls_render_core.{h,c}, lsdrm.cpp, Info.plist):
#     1. 启用 7G100 独立硬件拷贝引擎 Ring1 (`RB_INDEX_GCE`, BAR2 `0x10010..0x1001c`) 承接 4K@120Hz
#        零拷贝 VRAM→BAR0 扫描输出拷贝 (`ls_render_blit_vram_submit`)，走 `procid=0` 1:1 MMU Bypass
#        窗口，与 3D/Compute Ring0 (`RB_INDEX_GFX`) 硬件并行执行，零页表更新、零 TLB 失效、零 procid 争用；
#     2. Ring1 零拷贝路径不再抬高 `gHighPrioWaiters`，避免 180 Hz 翻转触发 Ring0 普通应用误让行；
#     3. 新增实时开关 `debug.lsdrm_gce_blit`（RW，默认 1；设 0 秒级回退 Ring0）、启动急停 `-lsgceoff`、
#        观测计数 `debug.lsdrm_gce_blits`；256B 对齐不满足或 Ring1 瞬时满时自动无感回退 Ring0；
#     4. `LS_DRM_IOCTL_SURF_PUBLISH` 新增双槽乒乓 `(gpuVa, bytes, pa0, va_unmap_gen)` 缓存，稳态零 PCIe
#        BAR0 WC 页表遍历读（`ls_render_owner_va_gen` 在任一 UNMAP/CLOSE/reset 递增立即失效），
#        新增观测计数 `debug.lsdrm_pub_cache_hits`。
#   - LsAccel 1.1.12 (ls-accel/lsaccel.cpp, Info.plist):
#     1. 在 `LsVkAccel::start()` 一次性预缓存 9 个跨 kext 平台函数 `const OSSymbol *` 并在 `stop()` 释放，
#        消除 4K@120Hz + 2K@60Hz + 25Hz 遥测下约 750 次/秒的 `OSSymbol` 符号池查找与引用计数开销。
#
# 依据:
#   1. Linux 官方驱动源码 (`~/Downloads/Lisuan/driver-analysis/patched-src/`):
#      - `gf_ringbuffer.c:86-166,249-261` (`gf_init_gce_ring` 64 KiB Ring1 + `gce_blt` 模板 + `gf_init_rb_hw(1, ...)` + `gf_scheduler_reinit`)
#      - `lisuan_ring.c:113-116,259-262` (`RB_INDEX_GCE` 初始化与复位恢复；`gf_init_gpu_state` 仅发 Ring0)
#      - `gf_job.c:353-434` (`gf_gce_job_run`：`GF_CMD_TYPE_GCE` + `barrier_rw_local(rb_index=1)` + `mmio_tail`)
#      - `gf_trans.c:45-53,93-160` (Bypass VA 1:1 寻址、`procid=0`、`gf_hw_get_raw_blit_cmds(rb=1)` + `gf_send_ifence_wait`)
#      - `lisuan_ring.h:76-89` (`barrier_rw_local` engine_offset=1 → `+8 B`/MHB 通道)
#      - `lisuan_drv.c:124` (默认 `enable_gl2=0`)
#   2. 官方二进制反汇编 (`~/Downloads/Lisuan/driver-analysis/proprietary/{cmds,misc}.dis` + `gf_hw_{cmds,misc}.o`):
#      - `misc.dis:0x1fa0` (`gf_init_rb_hw(rb=1)` → BAR2 `0x10010/0x10014/0x10018/0x1001c`)
#      - `cmds.dis:0x06f0..0x07c8` (`gf_hw_init_gce_blt_cmds`, 88 B 模板)
#      - `cmds.dis:0x1289..0x14da` (`gf_hw_get_raw_blit_cmds(rb=1)`, 256B 对齐断言 + 256M/rows*16K/tail 2D 分块)
#      - `cmds.dis:0x09f9..0x0bf2` (`gf_hw_get_ifence_wait_cmds(rb=1)`, `gl2=0` 112 B / `gl2=1` 188 B)
#      - `cmds.dis:0x17c0..0x17da` (`gf_hw_get_gce_cmd_size`, `.rodata[0..2]={80,64,88}`)
#   3. 本机源码链路确认:
#      - `ls-metal-plugin/src/nvmtl_vk.c:10065-10079,10144-10206` (Ring0 发布 `SURF_PUBLISH` 前已完成 GL2 刷出与完成等待)
#      - `ls-drm/lsdrm.cpp:1330-1334,1942-1993` (`SURF_PUBLISH` 3×页表遍历；`LsDRMBlitSurface` 无锁等待 `*fencePtr`)
#      - `ls-accel/lsaccel.cpp:131,849,1024,1197-1275,1531` (9 处高频 `OSSymbol::withCStringNoCopy`)
#   4. 离线逐字节比对与全量回归门禁通过:
#      - `ls-drm/verify_hw_primitives`: 35 PASSED, 0 FAILED（含新增 5 项 GCE Ring1 原语与官方 `.o` 100% 逐字节一致）；
#      - `ls-drm/test_render_core_offline`: CHECK A~M 全部 PASS（0 failures），含新增 `CHECK M`
#        （Ring1 MMIO 初始化、`GF_CMD_TYPE_GCE` 包、16 槽回绕、Ring0 0 增量、`gce_blit=0`/未对齐自动回退、`va_unmap_gen` 失效、GPU reset 重建 Ring1）。
#
# 风险等级：[中低风险] 首次在 macOS 启用 7G100 Ring1 (`RB_INDEX_GCE`)，所有包格式经官方 `.o` 逐字节校验。
# 回退：
#   1) 毫秒级在线回退：`sudo sysctl -w debug.lsdrm_gce_blit=0`（立即切回 Ring0）；
#   2) 启动级急停：OpenCore boot-args 加 `-lsgceoff`；
#   3) 完整版本回退：恢复 `/Library/KernelCollections/LsKexts-bak-*` 与 `AuxiliaryKernelExtensions.kc.bak-*` 并冷启动。
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
DRM_SRC="$ROOT/ls-drm/build/LsDRM.kext"
ACC_SRC="$ROOT/ls-accel/build/LsAccel.kext"
DRM_DST="/Library/Extensions/LsDRM.kext"
ACC_DST="/Library/Extensions/LsAccel.kext"

for p in "$DRM_SRC" "$ACC_SRC"; do
    if [ ! -e "$p" ]; then
        echo "找不到构建产物：$p" >&2
        exit 1
    fi
done
if [ "$(/usr/bin/id -u)" != "0" ]; then
    echo "需要 root：sudo bash $0" >&2
    exit 1
fi

DRM_VER=$(/usr/libexec/PlistBuddy -c "Print :CFBundleVersion" "$DRM_SRC/Contents/Info.plist")
ACC_VER=$(/usr/libexec/PlistBuddy -c "Print :CFBundleVersion" "$ACC_SRC/Contents/Info.plist")
DRM_UUID=$(dwarfdump --uuid "$DRM_SRC/Contents/MacOS/LsDRM" 2>/dev/null | awk '{print $2}')
ACC_UUID=$(dwarfdump --uuid "$ACC_SRC/Contents/MacOS/LsAccel" 2>/dev/null | awk '{print $2}')
STAMP=$(date +%Y%m%d-%H%M%S)

if [ "$DRM_VER" != "1.3.19" ] || [ "$ACC_VER" != "1.1.12" ]; then
    echo "!!! 版本不匹配：期望 LsDRM=1.3.19 / LsAccel=1.1.12，实际 ${DRM_VER} / ${ACC_VER}" >&2
    exit 1
fi

BAK_DIR="/Library/KernelCollections/LsKexts-bak-${STAMP}"
mkdir -p "$BAK_DIR"
[ -d "$DRM_DST" ] && cp -Rp "$DRM_DST" "$BAK_DIR/LsDRM.kext"
[ -d "$ACC_DST" ] && cp -Rp "$ACC_DST" "$BAK_DIR/LsAccel.kext"
echo "旧 kext 已备份：$BAK_DIR"

echo "=== [1/2] 安装 LsDRM v${DRM_VER} (UUID=${DRM_UUID}) + LsAccel v${ACC_VER} (UUID=${ACC_UUID}) ==="
rm -rf "$DRM_DST" "$ACC_DST"
cp -R "$DRM_SRC" "$DRM_DST"
cp -R "$ACC_SRC" "$ACC_DST"
chown -R root:wheel "$DRM_DST" "$ACC_DST"
chmod -R 755 "$DRM_DST" "$ACC_DST"

echo "=== [2/2] 重建 Auxiliary Kernel Collection (AuxKC via kmutil create -n aux) ==="
KERNEL=/System/Library/Kernels/kernel
BOOTKC=/System/Library/KernelCollections/BootKernelExtensions.kc
SYSKC=/System/Library/KernelCollections/SystemKernelExtensions.kc
TARGET=/Library/KernelCollections/AuxiliaryKernelExtensions.kc
TMPKC="/tmp/AuxKC-LsDRM-${DRM_VER}-LsAccel-${ACC_VER}-${STAMP}.kc"

rm -f "$TMPKC"
kmutil create -n aux --no-variant-extension -z --force \
    -k "$KERNEL" -B "$BOOTKC" -S "$SYSKC" \
    -r /Library/Extensions -A "$TMPKC"

echo "=== 校验新 AuxKC 内容 (kmutil inspect) ==="
INSPECT=$(kmutil inspect -A "$TMPKC" --no-variant-extension 2>/dev/null \
    | awk -F'\t' 'NF>=3 && $1 ~ /^[a-zA-Z0-9]/ { printf "%-40s %-10s %s\n", $1, $2, $3 }')
echo "$INSPECT"

GOT_DRM=$(echo "$INSPECT" | awk '$1=="com.lisuan.driver.LsDRM" {print $2}')
GOT_ACC=$(echo "$INSPECT" | awk '$1=="com.lisuan.LsAccel" {print $2}')
GOT_GOP=$(echo "$INSPECT" | awk '$1=="com.lisuan.LsGopFB" {print $2}')

if [ "$GOT_DRM" != "$DRM_VER" ] || [ "$GOT_ACC" != "$ACC_VER" ] || [ -z "$GOT_GOP" ]; then
    echo "!!! 校验失败：DRM=${GOT_DRM}(exp ${DRM_VER}) ACC=${GOT_ACC}(exp ${ACC_VER}) GOP=${GOT_GOP}；系统 AuxKC 未改动" >&2
    exit 2
fi

if [ -f "$TARGET" ]; then
    cp -p "$TARGET" "${TARGET}.bak-${STAMP}"
    echo "旧 AuxKC 已备份：${TARGET}.bak-${STAMP}"
fi
mv "$TMPKC" "$TARGET"
chown root:wheel "$TARGET"
chmod 644 "$TARGET"

echo ""
echo "✅ LsDRM ${DRM_VER} (${DRM_UUID}) + LsAccel ${ACC_VER} (${ACC_UUID}) 已安装完成！"
echo "⚠️  请执行冷启动：关机 → 拔掉 AC 电源等待 30 秒 → 重新开机。"
echo ""
echo "开机后核对与实测验收："
echo "  1) 核对版本与 UUID（期望 LsDRM 1.3.19 [${DRM_UUID}] + LsAccel 1.1.12 [${ACC_UUID}] + LsGopFB 1.2.6）："
echo "     kmutil showloaded --list-only | grep -E 'LsDRM|LsAccel|LsGopFB'"
echo "  2) 核对 Ring1 GCE Blit 与 SURF_PUBLISH PT 缓存计数（期望 gce_blit=1, gce_blits 随 zc_blits 1:1 增长, reset_count=0）："
echo "     sysctl debug.lsdrm_gce_blit debug.lsdrm_gce_blits debug.lsdrm_zc_blits debug.lsdrm_pub_cache_hits debug.lsdrm_submits debug.lsdrm_syncobj_timeouts debug.lsdrm_reset_count"
echo "  3) 运行时 A/B 对比或秒级回退至 Ring0："
echo "     sudo sysctl -w debug.lsdrm_gce_blit=0   # 切回 Ring0"
echo "     sudo sysctl -w debug.lsdrm_gce_blit=1   # 切回 Ring1 GCE"

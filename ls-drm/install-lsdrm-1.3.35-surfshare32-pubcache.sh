#!/bin/bash
#
# LsDRM 1.3.35 + NVMTLDriver 联合安装脚本
#   1. 2D Tiled surfshare 行步长门控放宽至 row % 32（覆盖任意宽度的 Electron/浏览器/桌面 IOSurface，Linear 回退仍严格 256B）；
#   2. SURF_PUBLISH VA 区间精准失效（修复 pub_cache_hits 命中率因无关瞬态 BO 卸载跌至 1.81% 的问题）。
#
# 改动摘要（仅更新 LsDRM.kext 与 NVMTLDriver；libvulkan_lisuan.dylib / LsGopFB / LsAccel / LsAudio 保持不变）：
#   - ls-drm/ls_render_core.c:4157：`ls_render_surf_open_ex()` 的 `want_tiled` 校验从 `& 255u` 放宽至 `& 31u`；
#   - ls-drm/ls_render_core.h & ls_render_core.c：新增 `ls_render_set_va_inv_cb()`，在 `pt_map_bo_range()`（MAP_VA 覆盖/FREE_VA/GEM_CLOSE）、
#     `ls_render_release_owner()`、`ls_render_recover_gpu_ex()`（含 GPU 软重置与 S3 唤醒）精准通知变更 VA 区间；
#   - ls-drm/lsdrm.cpp：
#       * `ScanoutPtCache` 改用显式 `valid` 标记 + `lsdrm_on_va_invalidate_locked()` 半开区间重叠精准失效；
#       * 若 `isUnmap=1` 与当前已发布的 `entry.gpuVa` 重叠，一并清掉 `entry.used` 防止悬挂显存 blit；
#       * 新增对称注册/注销 RO sysctl：`debug.lsdrm_pub_cache_misses` 与 `debug.lsdrm_pub_cache_invs`（94/94 对称）；
#       * `debug.lsdrm_surfshare` 保持默认 `0`（待真机 7 组 dst_sub256 核验全绿后再评估默认开启）。
#   - ls-metal-plugin/src/NVMTLDevice.m & nvmtl_vk.c：
#       * 2D Tiled surfshare 放宽至 `row % 32 == 0`；Lisuan Linear 回退路径严格保持 `row % 256 == 0`。
#
# 依据:
#   1. libvulkan_gf.so 反汇编（2D Tiled -> Linear Ring1 GCE 32B 步长硬件支持）：
#      - `pil::gf::resource_c::hw_gce_copy` @ 0x1977e0..0x19781d：线性 DST 清 `dw[9][6]` 并写 `dw[7][9:7] = ((row_pitch >> 5) & 7) << 7`（`dst_sub256`）
#      - `init_layout_common` @ 0x19105f..0x191081 + `init_desc2d` @ 0x195b90..0x195b9b + `hw_gce_copy` @ 0x19744f..0x1974ba：`dw[5][14:0] = row_pitch / bpp`
#      - `ls-drm/ls_hw_primitives.c:1033-1052` 已原生支持 `dst_row_bytes & 31u == 0` 与 `dst_sub256` 编码
#   2. LsDRM 源码与实机计数（SURF_PUBLISH PT Cache 失效根因）：
#      - `ls-drm/ls_render_core.c:1293-1361` 整 VM `vm->va_unmap_gen++` 与 `ls-drm/lsdrm.cpp:1633-1646` 粗粒度 `vaGen` 校验，
#        导致实机 `debug.lsdrm_pub_cache_hits = 2,871` vs `debug.lsdrm_zc_blits = 158,591`（命中率 1.81%）；
#      - 核实 `lsdrm.cpp:347/933/1514/3337` 全部 VA 变更与恢复路径均持有 `gLock`。
#   3. 离线验证门禁：
#      - `verify_hw_primitives` **66/66 PASS**（新增 `1008x512 row=4032 sub256=6` 112 B 黄金包 + 全部 7 组 `dst_sub256` 余数 + `row=4048` 拒绝）；
#      - `test_render_core_offline` **CHECK A~V 0 failures**（CHECK V 验证 `row % 32` 2D Tiled GCE `dw7=0x01003f40` + 无关 BO unmap 零误伤/重叠 unmap/owner 释放/GPU reset 精准失效）；
#      - `LsDRM 1.3.35` 外部符号 `393`（与已加载 `1.3.34` 对比 `NEW_EXT_SYMS=0`），`94/94` sysctl 对称注册注销。
#
# 风险等级：[低风险] `debug.lsdrm_surfshare` 默认 0；`test_surfshare_2proc` 将覆盖全部 7 个非零 `dst_sub256` 余数全像素核验 7G100 硅片行为。
# 回退：
#   - 在线秒级回退：`sudo /usr/sbin/sysctl -w debug.lsdrm_surfshare=0` 或 `debug.lsdrm_surfshare_tiled=0` 或 `debug.lsdrm_zerocopy=0`；
#   - 文件回退：从 `/Library/KernelCollections/LsKexts-bak-<STAMP>` 还原 `LsDRM.kext`、`NVMTLDriver` 与 AuxKC 备份后冷启。
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
DRM_SRC="$ROOT/ls-drm/build/LsDRM.kext"
DRM_DST="/Library/Extensions/LsDRM.kext"
NV_SRC="$ROOT/ls-metal-plugin/build/NVMTLDriver.bundle/Contents/MacOS/NVMTLDriver"
NV_DST="/Library/GPUBundles/NVMTLDriver.bundle/Contents/MacOS/NVMTLDriver"

for f in "$DRM_SRC" "$NV_SRC"; do
    if [ ! -e "$f" ]; then
        echo "找不到构建产物：$f" >&2
        exit 1
    fi
done
if [ "$(/usr/bin/id -u)" != "0" ]; then
    echo "需要 root：/usr/bin/sudo /bin/bash $0" >&2
    exit 1
fi

DRM_VER=$(/usr/libexec/PlistBuddy -c "Print :CFBundleVersion" "$DRM_SRC/Contents/Info.plist")
DRM_UUID=$(/usr/bin/dwarfdump --uuid "$DRM_SRC/Contents/MacOS/LsDRM" 2>/dev/null | /usr/bin/awk '{print $2}')
NV_UUID=$(/usr/bin/dwarfdump --uuid "$NV_SRC" 2>/dev/null | /usr/bin/awk '{print $2}')
STAMP=$(/bin/date +%Y%m%d-%H%M%S)

if [ "$DRM_VER" != "1.3.35" ]; then
    echo "!!! 版本不匹配：期望 LsDRM=1.3.35，实际 ${DRM_VER}" >&2
    exit 1
fi

BAK_DIR="/Library/KernelCollections/LsKexts-bak-${STAMP}"
/bin/mkdir -p "$BAK_DIR"
[ -d "$DRM_DST" ] && /bin/cp -Rp "$DRM_DST" "$BAK_DIR/LsDRM.kext"
[ -f "$NV_DST" ]  && /bin/cp -p "$NV_DST" "$BAK_DIR/NVMTLDriver"
echo "旧文件已备份：$BAK_DIR"

echo "=== [1/3] 安装 LsDRM v${DRM_VER} (UUID=${DRM_UUID}) ==="
/bin/rm -rf "$DRM_DST"
/bin/cp -R "$DRM_SRC" "$DRM_DST"
/usr/sbin/chown -R root:wheel "$DRM_DST"
/bin/chmod -R 755 "$DRM_DST"

echo "=== [2/3] 重建 Auxiliary Kernel Collection (AuxKC via kmutil create -n aux) ==="
KERNEL=/System/Library/Kernels/kernel
BOOTKC=/System/Library/KernelCollections/BootKernelExtensions.kc
SYSKC=/System/Library/KernelCollections/SystemKernelExtensions.kc
TARGET=/Library/KernelCollections/AuxiliaryKernelExtensions.kc
TMPKC="/tmp/AuxKC-LsDRM-${DRM_VER}-${STAMP}.kc"

/bin/rm -f "$TMPKC"
/usr/bin/kmutil create -n aux --no-variant-extension -z --force \
    -k "$KERNEL" -B "$BOOTKC" -S "$SYSKC" \
    -r /Library/Extensions -A "$TMPKC"

INSPECT=$(/usr/bin/kmutil inspect -A "$TMPKC" --no-variant-extension 2>/dev/null \
    | /usr/bin/awk -F'\t' 'NF>=3 && $1 ~ /^[a-zA-Z0-9]/ { printf "%-40s %-10s %s\n", $1, $2, $3 }')
echo "$INSPECT"

GOT_DRM=$(echo "$INSPECT" | /usr/bin/awk '$1=="com.lisuan.driver.LsDRM" {print $2}')
GOT_ACC=$(echo "$INSPECT" | /usr/bin/awk '$1=="com.lisuan.LsAccel" {print $2}')
GOT_GOP=$(echo "$INSPECT" | /usr/bin/awk '$1=="com.lisuan.LsGopFB" {print $2}')
GOT_AUD=$(echo "$INSPECT" | /usr/bin/awk '$1=="com.lisuan.LsAudio" {print $2}')

if [ "$GOT_DRM" != "$DRM_VER" ] || [ -z "$GOT_ACC" ] || [ -z "$GOT_GOP" ]; then
    echo "!!! 校验失败：DRM=${GOT_DRM}(exp ${DRM_VER}) ACC=${GOT_ACC} GOP=${GOT_GOP} AUD=${GOT_AUD}；系统 AuxKC 与 NVMTLDriver 未改动" >&2
    exit 2
fi
if [ -d "/Library/Extensions/LsAudio.kext" ] && [ -z "$GOT_AUD" ]; then
    echo "!!! 校验失败：检测到 LsAudio.kext 但未进入新 AuxKC；系统 AuxKC 与 NVMTLDriver 未改动" >&2
    exit 2
fi

if [ -f "$TARGET" ]; then
    /bin/cp -p "$TARGET" "${TARGET}.bak-${STAMP}"
    echo "旧 AuxKC 已备份：${TARGET}.bak-${STAMP}"
fi
/bin/mv "$TMPKC" "$TARGET"
/usr/sbin/chown root:wheel "$TARGET"
/bin/chmod 644 "$TARGET"

echo "=== [3/3] 安装 NVMTLDriver (-O2, UUID=${NV_UUID}) ==="
/bin/rm -f "$NV_DST"
/bin/cp "$NV_SRC" "$NV_DST"
/usr/sbin/chown root:wheel "$NV_DST"
/bin/chmod 755 "$NV_DST"
/usr/bin/codesign -f -s - "$NV_DST" 2>/dev/null || true

echo ""
echo "✅ 已安装完成："
echo "   - LsDRM ${DRM_VER} (UUID=${DRM_UUID})"
echo "   - NVMTLDriver -O2 (UUID=${NV_UUID})"
echo "   (LsGopFB=${GOT_GOP}, LsAccel=${GOT_ACC}, LsAudio=${GOT_AUD:-none}, libvulkan_lisuan 保持不变)"
echo ""
echo "⚠️  请执行冷启动：关机 → 拔掉主机 AC 电源 30 秒 → 重新开机。"
echo ""
echo "开机后核对与验收（完整绝对路径）："
echo "  /usr/bin/kmutil showloaded --list-only | /usr/bin/grep -E 'LsDRM|LsAccel|LsGopFB|LsAudio'"
echo "  /usr/bin/dwarfdump --uuid /Library/GPUBundles/NVMTLDriver.bundle/Contents/MacOS/NVMTLDriver"
echo "  /usr/sbin/sysctl debug.lsdrm_pub_cache_hits debug.lsdrm_pub_cache_misses debug.lsdrm_pub_cache_invs debug.lsdrm_zc_blits debug.lsdrm_reset_count debug.lsdrm_mhb_pf"
echo "  /usr/bin/sudo /usr/sbin/sysctl -w debug.lsdrm_surfshare=1"
echo "  $ROOT/ls-metal-plugin/test_surfshare_2proc"
echo "  /usr/sbin/sysctl debug.lsdrm_surfshare debug.lsdrm_surfshare_tiled debug.lsdrm_shared_surfs debug.lsdrm_pageoffs debug.lsdrm_pageoffs_tiled debug.lsdrm_unpins debug.lsdrm_reset_count debug.lsdrm_mhb_pf debug.lsdrm_mhb_cl_ill"

#!/bin/bash
#
# LsDRM 1.3.36 安装脚本（开机默认开启 2D Tiled 跨进程 IOSurface 共享显存 `debug.lsdrm_surfshare=1`）
#
# 改动摘要（仅更新 LsDRM.kext；NVMTLDriver 8CB74899 / libvulkan_lisuan 87906735 / LsGopFB / LsAccel / LsAudio 保持不变）：
#   - ls-drm/lsdrm.cpp:273：将 `gSurfShareEnabled` 开机默认值由 `0` 置为 `1`（配合 `debug.lsdrm_surfshare_tiled=1`）；
#   - 完整保留 `-lssurfshareoff` boot-arg 启动锁关与 `sysctl -w debug.lsdrm_surfshare=0` / `debug.lsdrm_surfshare_tiled=0` 实时热切；
#   - 零新增硬件寄存器写入、零新增 KPI 外部符号（393/393）、sysctl 94/94 严格对称。
#
# 依据:
#   1. `LsDRM 1.3.35` (`DD71D1D3`) + `NVMTLDriver` (`8CB74899`) 真机冷启全量验收通过：
#      - `test_surfshare_2proc` **13/13 ALL PASS**：全部 7 组非零 `dst_sub256`（`+32/+64/+96/+128/+160/+192/+224 B`）共 2,134,016 像素
#        Ring1 GCE 硬件 2D 解块 0 误差、`2560×1440` 60 帧 **525.2 FPS (1.90 ms/帧)**、`2560×38` 菜单栏方形子块瞬态保活通过、
#        `row=4016` 非 32B 与 `128×128` 小尺寸干净回退；
#      - `stage2_metal_test --ws-preflight`（`surfshare=1`）**9/9 ALL PASS**（`[WS-5]` `153.6 → 861.0 FPS / 5.6×`）；
#      - `debug.lsdrm_pub_cache_hits` 稳态 **99.75%**（`12,456/12,487`），`pins(14) == unpins(14) == pageoffs_tiled(14)`、
#        `shared_surfs=0`、`reset_count=0`、`mhb_pf=0`、`mhb_cl_ill=0`。
#   2. 全桌面边界安全核验（源码审计）：
#      - `NVMTLDevice.m:1808-1845`：`WindowServer` 扫描输出槽直跳过保留 `OPTIMAL+DCC+zerocopy+GCE`，其余面仅 `EXISTING_ONLY` 零 pin 探测；
#      - `NVMTLObjects.m:1715-1748`：CPU 修改 `IOSurface` 时自动重传至 2D Tiled `VkImage`，VRAM 最新时跳过拷贝并置 `VK_IMAGE_LAYOUT_GENERAL`；
#      - `lsdrm.cpp:2670-2685` & `ls_render_core.c:80`：`LsDRMBlitSurface` 对 tiled 项 `!svTiled` 守卫，`LS_MAX_SHARED_SURFS=4096` 满槽干净回退。
#   3. 离线验证门禁：
#      - `verify_hw_primitives` **66/66 PASS**；
#      - `test_render_core_offline` **CHECK A~V 0 failures**；
#      - `LsDRM 1.3.36` 外部符号 `393`（与已加载 `1.3.35` 对比 `NEW_EXT_SYMS=0`），`94/94` sysctl 对称注册注销。
#
# 风险等级：[低风险] 首次在开机阶段对 `WindowServer` 与全部桌面 App 默认启用 `surfshare=1`；内置三重逃生回退通道。
# 回退：
#   - 在线秒级关停：`/usr/bin/sudo /usr/sbin/sysctl -w debug.lsdrm_surfshare=0`（或 `debug.lsdrm_surfshare_tiled=0`）；
#   - OpenCore 启动锁关：`boot-args` 增加 `-lssurfshareoff`（免重装）；
#   - 文件回退：从 `/Library/KernelCollections/LsKexts-bak-<STAMP>` 还原 `LsDRM.kext`（1.3.35）与 AuxKC 备份后冷启。
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
DRM_SRC="$ROOT/ls-drm/build/LsDRM.kext"
DRM_DST="/Library/Extensions/LsDRM.kext"

if [ ! -e "$DRM_SRC" ]; then
    echo "找不到构建产物：$DRM_SRC（请先运行 /bin/bash $ROOT/ls-drm/build.sh）" >&2
    exit 1
fi
if [ "$(/usr/bin/id -u)" != "0" ]; then
    echo "需要 root：/usr/bin/sudo /bin/bash $0" >&2
    exit 1
fi

DRM_VER=$(/usr/libexec/PlistBuddy -c "Print :CFBundleVersion" "$DRM_SRC/Contents/Info.plist")
DRM_UUID=$(/usr/bin/dwarfdump --uuid "$DRM_SRC/Contents/MacOS/LsDRM" 2>/dev/null | /usr/bin/awk '{print $2}')
STAMP=$(/bin/date +%Y%m%d-%H%M%S)

if [ "$DRM_VER" != "1.3.36" ]; then
    echo "!!! 版本不匹配：期望 LsDRM=1.3.36，实际 ${DRM_VER}" >&2
    exit 1
fi

BAK_DIR="/Library/KernelCollections/LsKexts-bak-${STAMP}"
/bin/mkdir -p "$BAK_DIR"
[ -d "$DRM_DST" ] && /bin/cp -Rp "$DRM_DST" "$BAK_DIR/LsDRM.kext"
echo "旧文件已备份：$BAK_DIR"

echo "=== [1/2] 安装 LsDRM v${DRM_VER} (UUID=${DRM_UUID}) ==="
/bin/rm -rf "$DRM_DST"
/bin/cp -R "$DRM_SRC" "$DRM_DST"
/usr/sbin/chown -R root:wheel "$DRM_DST"
/bin/chmod -R 755 "$DRM_DST"

echo "=== [2/2] 重建 Auxiliary Kernel Collection (AuxKC via kmutil create -n aux) ==="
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
    echo "!!! 校验失败：DRM=${GOT_DRM}(exp ${DRM_VER}) ACC=${GOT_ACC} GOP=${GOT_GOP} AUD=${GOT_AUD}；系统 AuxKC 未改动" >&2
    exit 2
fi
if [ -d "/Library/Extensions/LsAudio.kext" ] && [ -z "$GOT_AUD" ]; then
    echo "!!! 校验失败：检测到 LsAudio.kext 但未进入新 AuxKC；系统 AuxKC 未改动" >&2
    exit 2
fi

if [ -f "$TARGET" ]; then
    /bin/cp -p "$TARGET" "${TARGET}.bak-${STAMP}"
    echo "旧 AuxKC 已备份：${TARGET}.bak-${STAMP}"
fi
/bin/mv "$TMPKC" "$TARGET"
/usr/sbin/chown root:wheel "$TARGET"
/bin/chmod 644 "$TARGET"

echo ""
echo "✅ 已安装完成：LsDRM ${DRM_VER} (UUID=${DRM_UUID})"
echo "   (LsGopFB=${GOT_GOP}, LsAccel=${GOT_ACC}, LsAudio=${GOT_AUD:-none}, NVMTLDriver 8CB74899, libvulkan_lisuan 保持不变)"
echo ""
echo "⚠️  请执行冷启动：关机 → 拔掉主机 AC 电源 30 秒 → 重新开机。"
echo ""
echo "开机后核对与验收（完整绝对路径）："
echo "  /usr/bin/kmutil showloaded --list-only | /usr/bin/grep -E 'LsDRM|LsAccel|LsGopFB|LsAudio'"
echo "  /usr/sbin/sysctl debug.lsdrm_surfshare debug.lsdrm_surfshare_tiled debug.lsdrm_shared_surfs debug.lsdrm_pageoffs debug.lsdrm_pageoffs_tiled debug.lsdrm_unpins debug.lsaccel_surf_pins debug.lsaccel_surf_unpins debug.lsaccel_pageoff_ok debug.lsaccel_pageoff_fail debug.lsdrm_pub_cache_hits debug.lsdrm_pub_cache_misses debug.lsdrm_reset_count debug.lsdrm_mhb_pf"
echo "  $ROOT/ls-metal-plugin/test_surfshare_2proc"
echo "  $ROOT/ls-metal-plugin/stage2_metal_test --ws-preflight"

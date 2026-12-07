#!/bin/bash
#
# LsDRM 1.3.34 安装脚本（修复 2D Tiled 小尺寸方形子块对齐，如菜单栏 2560x38 GCE 2D 解块）
#
# 改动摘要（仅更新 LsDRM.kext；libvulkan_lisuan.dylib / NVMTLDriver / LsGopFB / LsAccel / LsAudio 均保持不变）：
#   - 新增 `ls_gf_hw_tile_2d_aligned_dims(w, h, bpp, &aw, &ah)`，完整移植 `libvulkan_gf.so` 的
#     `pil::gf::resource_c::init_layout_tiled_planes`（0x191ac0..0x191fe0）：
#       * 宽高均 >= 半宏块（`next_pow2(w) >= tile_w && next_pow2(h) >= tile_h`）时按 64 KiB 宏块对齐；
#       * 任一维 <= 半宏块（如 2560x38 菜单栏 `next_pow2(38)=64 < 128`）时切入方形子块对齐：
#         `ew = max(unit_w, next_pow2(w))`, `eh = max(unit_h, next_pow2(h))`，长边按短边对齐
#         （2560x38 实为 2560x64、`mr.size=655,360 B`，不再误按 2560x128 解块或多分配 1 倍显存）；
#   - `ls_gf_hw_get_gce_2d_detile_cmds()` 与 `ls_render_surf_open_ex()` 共用该函数，保证 Ring1 GCE 2D 解块与显存下界完全一致。
#   - `debug.lsdrm_surfshare` 保持默认 `0`（需手动 `sysctl -w debug.lsdrm_surfshare=1` 开启）。
#
# 依据:
#   1. libvulkan_gf.so 反汇编：
#      - `pil::gf::resource_c::init_layout_tiled_planes` @ 0x191ac0..0x191fe0（0x191cd4..0x191d08 宏块分支、0x191d10..0x191f71 方形子块分支）
#      - `pil::gf::resource_c::get_unit_width` @ 0x190050 / `get_unit_height` @ 0x1900b0 / `get_unit_size` @ 0x190110（256 B 微块单元）
#      - `hw_gce_copy` @ 0x197150（Ring1 GCE 112 B 2D detile `dw[12] = (src_th << 15) | src_tw`）
#   2. 实包逐字节离线复现：
#      - 对照 `libvulkan_gf.so` 新抓全矩阵 **170 组**（1/2/4/8/16 BPP，含 2560x38、192x38、300x38、38x300 等宽窄条带）真实 Ring1 GCE 包：
#        **170/170 组 112/112 B 0 字节差异**；
#   3. 离线验证门禁：
#      - `verify_hw_primitives` **64/64 PASS**（含 4 组宏块 + 4 组子块 112 B 黄金包）；
#      - `test_render_core_offline` **CHECK A~U 0 failures**（CHECK U 验证 2560x38 `asz=655360` 与 Ring1 IDB `dw[12]=0x00200a00`）；
#      - `LsDRM 1.3.34` 393 外部符号与 1.3.33 完全一致（MISSING=0），92/92 sysctl 对称。
#
# 风险等级：[极低风险] 仅修正单处 2D 子块对齐算式；`debug.lsdrm_surfshare` 默认 0。
# 回退：
#   - 在线秒级回退：`sudo sysctl -w debug.lsdrm_surfshare=0` 或 `sudo sysctl -w debug.lsdrm_surfshare_tiled=0`；
#   - 文件回退：从 `/Library/KernelCollections/LsKexts-bak-<STAMP>` 还原 `LsDRM.kext` 与 AuxKC 备份。
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
DRM_SRC="$ROOT/ls-drm/build/LsDRM.kext"
DRM_DST="/Library/Extensions/LsDRM.kext"

if [ ! -e "$DRM_SRC" ]; then
    echo "找不到构建产物：$DRM_SRC（请先运行 bash ls-drm/build.sh）" >&2
    exit 1
fi
if [ "$(/usr/bin/id -u)" != "0" ]; then
    echo "需要 root：sudo bash $0" >&2
    exit 1
fi

DRM_VER=$(/usr/libexec/PlistBuddy -c "Print :CFBundleVersion" "$DRM_SRC/Contents/Info.plist")
DRM_UUID=$(dwarfdump --uuid "$DRM_SRC/Contents/MacOS/LsDRM" 2>/dev/null | awk '{print $2}')
STAMP=$(date +%Y%m%d-%H%M%S)

if [ "$DRM_VER" != "1.3.34" ]; then
    echo "!!! 版本不匹配：期望 LsDRM=1.3.34，实际 ${DRM_VER}" >&2
    exit 1
fi

BAK_DIR="/Library/KernelCollections/LsKexts-bak-${STAMP}"
mkdir -p "$BAK_DIR"
[ -d "$DRM_DST" ] && cp -Rp "$DRM_DST" "$BAK_DIR/LsDRM.kext"
echo "旧文件已备份：$BAK_DIR"

echo "=== [1/2] 安装 LsDRM v${DRM_VER} (UUID=${DRM_UUID}) ==="
rm -rf "$DRM_DST"
cp -R "$DRM_SRC" "$DRM_DST"
chown -R root:wheel "$DRM_DST"
chmod -R 755 "$DRM_DST"

echo "=== [2/2] 重建 Auxiliary Kernel Collection (AuxKC via kmutil create -n aux) ==="
KERNEL=/System/Library/Kernels/kernel
BOOTKC=/System/Library/KernelCollections/BootKernelExtensions.kc
SYSKC=/System/Library/KernelCollections/SystemKernelExtensions.kc
TARGET=/Library/KernelCollections/AuxiliaryKernelExtensions.kc
TMPKC="/tmp/AuxKC-LsDRM-${DRM_VER}-${STAMP}.kc"

rm -f "$TMPKC"
kmutil create -n aux --no-variant-extension -z --force \
    -k "$KERNEL" -B "$BOOTKC" -S "$SYSKC" \
    -r /Library/Extensions -A "$TMPKC"

INSPECT=$(kmutil inspect -A "$TMPKC" --no-variant-extension 2>/dev/null \
    | awk -F'\t' 'NF>=3 && $1 ~ /^[a-zA-Z0-9]/ { printf "%-40s %-10s %s\n", $1, $2, $3 }')
echo "$INSPECT"

GOT_DRM=$(echo "$INSPECT" | awk '$1=="com.lisuan.driver.LsDRM" {print $2}')
GOT_ACC=$(echo "$INSPECT" | awk '$1=="com.lisuan.LsAccel" {print $2}')
GOT_GOP=$(echo "$INSPECT" | awk '$1=="com.lisuan.LsGopFB" {print $2}')
GOT_AUD=$(echo "$INSPECT" | awk '$1=="com.lisuan.LsAudio" {print $2}')

if [ "$GOT_DRM" != "$DRM_VER" ] || [ -z "$GOT_ACC" ] || [ -z "$GOT_GOP" ]; then
    echo "!!! 校验失败：DRM=${GOT_DRM}(exp ${DRM_VER}) ACC=${GOT_ACC} GOP=${GOT_GOP} AUD=${GOT_AUD}；系统 AuxKC 未改动" >&2
    exit 2
fi
if [ -d "/Library/Extensions/LsAudio.kext" ] && [ -z "$GOT_AUD" ]; then
    echo "!!! 校验失败：检测到 LsAudio.kext 但未进入新 AuxKC；系统 AuxKC 未改动" >&2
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
echo "✅ 已安装完成：LsDRM ${DRM_VER} (UUID=${DRM_UUID})"
echo "   (LsGopFB=${GOT_GOP}, LsAccel=${GOT_ACC}, LsAudio=${GOT_AUD:-none}, libvulkan_lisuan, NVMTLDriver 保持不变)"
echo ""
echo "⚠️  请执行冷启动：关机 → 拔掉主机 AC 电源 30 秒 → 重新开机。"
echo ""
echo "开机后核对与验收："
echo "  kmutil showloaded --list-only | grep -E 'LsDRM|LsAccel|LsGopFB|LsAudio'"
echo "  sudo sysctl -w debug.lsdrm_surfshare=1"
echo "  $ROOT/ls-metal-plugin/test_surfshare_2proc"
echo "  sysctl debug.lsdrm_surfshare debug.lsdrm_surfshare_tiled debug.lsdrm_shared_surfs debug.lsdrm_pageoffs debug.lsdrm_pageoffs_tiled debug.lsdrm_gce_blits debug.lsdrm_unpins debug.lsdrm_reset_count debug.lsdrm_mhb_pf debug.lsdrm_mhb_cl_ill"

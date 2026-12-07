#!/bin/bash
#
# LsDRM 1.3.33 + libvulkan_lisuan.dylib + NVMTLDriver 联合安装脚本
#   阶段 1（跨进程 IOSurface 智能门控 + 弱缓存）+ 阶段 2A（2D Tiled 共享显存 + Ring1 GCE 硬件 2D 解块 pageoff）
#
# 改动摘要（不动 LsGopFB / LsAccel / LsAudio；`debug.lsdrm_surfshare` 保持默认 0，冷启后再做 A/B 实测）：
#   1. LsDRM.kext 1.3.33：
#      - 新增 `LS_DRM_IOCTL_SURF_OPEN_V2`（nr=0x3a，56 B）：支持 `LS_SURF_OPEN_IN_TILED`（2D Tiled 无压缩共享显存）
#        与 `LS_SURF_OPEN_IN_EXISTING_ONLY`（仅附着已有共享项，零 pin/零分配，供 WindowServer 零污染快速探测）；
#      - 新增 `ls_gf_hw_tile_2d_dims()` + `ls_gf_hw_get_gce_2d_detile_cmds()`（112 B，逐字节复现 libvulkan_gf.so 13/13 抓包）；
#      - `ls_render_pageoff_submit()` 对 2D Tiled 共享面走 Ring1（RB_INDEX_GCE）硬件 2D 解块（先排空 Ring0 + 先前 pageoff，
#        再提交 112 B 2D detile + 188 B GL2 flush/drain = 300 B IDB，直接写出线性行步长至 IOSurface SysMem）；
#      - 新增对称 sysctl：`debug.lsdrm_surfshare_tiled`（RW，默认 1，可热切回退至线性共享）、`debug.lsdrm_pageoffs_tiled`（RO）；
#        `debug.lsdrm_surfshare` 保持默认 0；`LsDRMBlitSurface` 对 tiled 项安全拒绝并由 Ring1 GCE 承接。
#   2. libvulkan_lisuan.dylib（ls-vk-bridge）：
#      - 扩展 `ls_nvk_stage_import` 支持 v4 结构体（flags/width/height/row_pitch/bpp/pru_gce_fmt），向下兼容 v1..v3；
#      - `b_drmPrimeFDToHandle` 优先调用 `LS_DRM_IOCTL_SURF_OPEN_V2`（旧 kext 仅对非 tiled/非 existing-only 回退 v1）。
#   3. NVMTLDriver（ls-metal-plugin）：
#      - 阶段 1 智能门控：WindowServer 扫描输出槽（`nvmtl_ls_scanout_has_slot`）立即跳过 surfshare，零开销保持
#        OPTIMAL+DCC + zerocopy + Ring1 GCE；WindowServer 其余面仅传 `EXISTING_ONLY`；小尺寸门控默认 `>= 256 KiB`
#        （`NVMTL_SURF_SHARE_MIN_KB` 可调）；重新启用 `_vramOn` 弱 `NSMapTable` 复用与 `nvmtl_ic` 冷表面免 IPC；
#      - 阶段 2A 2D Tiled 共享：通过 `nvmtl_vk_image_create_tiled_share` 创建 `VK_IMAGE_TILING_OPTIMAL`（Producer/Consumer
#        双端均带 `COLOR_ATTACHMENT`/`STORAGE` 防止 `is_2d_texture_linear_opt` 退化线性；先查 `mr.size` 再按 64 KiB 对齐开 BO；
#        命中 `NVMTLVramAt` 时置 `VK_IMAGE_LAYOUT_GENERAL` 保护已有像素）；统一映射非 sRGB `pru_gce_fmt` 实现纯位拷贝解块。
#
# 依据:
#   1. Lisuan Linux 驱动源码（lisuangpu-dkms-262.2.0.56）：
#      - `gf_hw_cmds.c`（Ring1 `RB_INDEX_GCE` IDB 提交、TLB 失效、`gf_hw_get_ifence_wait_cmds(rb=1, gl2=true)` 188 B）
#      - `gf_ioctl.h` / `gf_gem.c`（`LS_GF_GEM_QUERY_INFOS` `info[0x6c]=is_tiled`、`info[0x70]=cf=0`、`LS_GF_GET_CELLINDEX=0xffffffff`）
#   2. libvulkan_gf.so 反汇编与实包抓取（`arch_cmodel.ini: use_gce_rb_dx12_vk=on`）：
#      - `hw_gce_copy` @ 0x197150（112 B 2D Tiled->Linear GCE 包布局：`18801806` DST、`18803006` SRC、tile 尺寸与 `pru_gce_fmt` 字段）
#      - `is_2d_texture_linear_opt` @ 0x1928a0（只读无 RT/STORAGE 纹理降级线性判据）
#      - 格式表 @ 0x1a9ff0（25 种格式含 BGRA8/RGBA8/A2R10G10B10/A2B10G10R10/RGBA16F/R8/RG8/R16/RG16/R32/RG32/RGBA32/RG11B10F 实测）
#      - 离线逐字节复现：13/13 真实抓包 112/112 B 0 字节差异，12/12 扩展格式 `IMG_BIND=0` + `BUF_BIND=0` 同 BO 共存验证通过
#   3. 离线验证门禁：
#      - `verify_hw_primitives` 60/60 PASS（新增 Section 15 核验 4 组 112 B 黄金包与非法参数拒绝）；
#      - `test_render_core_offline` CHECK A~U 0 failures（新增 CHECK U 验证 `EXISTING_ONLY`、Tiled 打开、布局校验、Ring1 GCE 2D detile
#        pageoff IDB/PT 步进、`surfshare_tiled=0` 回退及零泄漏回收）；
#      - `LsDRM 1.3.33` 92/92 sysctl 对称注册注销，393 外部符号与已加载 1.3.32 完全一致（MISSING=0）。
#
# 风险等级：[低风险] `debug.lsdrm_surfshare` 默认 0（冷启后行为与 1.3.32 完全等价），需手动 `sysctl -w debug.lsdrm_surfshare=1` 才激活。
# 回退：
#   - 在线秒级总急停：`sudo sysctl -w debug.lsdrm_surfshare=0`；
#   - 仅退回线性共享：`sudo sysctl -w debug.lsdrm_surfshare_tiled=0`（或环境变量 `NVMTL_NO_TILED_SURFSHARE=1`）；
#   - 完整文件回退：从 `/Library/KernelCollections/LsKexts-bak-<STAMP>` 还原 `LsDRM.kext` / `libvulkan_lisuan.dylib` / `NVMTLDriver` 与 AuxKC 备份。
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
DRM_SRC="$ROOT/ls-drm/build/LsDRM.kext"
DRM_DST="/Library/Extensions/LsDRM.kext"
VK_SRC="$ROOT/ls-vk-bridge/libvulkan_lisuan.dylib"
VK_DST="/Library/GPUBundles/nvmtl/libvulkan_lisuan.dylib"
NV_SRC="$ROOT/ls-metal-plugin/build/NVMTLDriver.bundle/Contents/MacOS/NVMTLDriver"
NV_DST="/Library/GPUBundles/NVMTLDriver.bundle/Contents/MacOS/NVMTLDriver"

for f in "$DRM_SRC" "$VK_SRC" "$NV_SRC"; do
    if [ ! -e "$f" ]; then
        echo "找不到构建产物：$f" >&2
        exit 1
    fi
done
if [ "$(/usr/bin/id -u)" != "0" ]; then
    echo "需要 root：sudo bash $0" >&2
    exit 1
fi

DRM_VER=$(/usr/libexec/PlistBuddy -c "Print :CFBundleVersion" "$DRM_SRC/Contents/Info.plist")
DRM_UUID=$(dwarfdump --uuid "$DRM_SRC/Contents/MacOS/LsDRM" 2>/dev/null | awk '{print $2}')
VK_UUID=$(dwarfdump --uuid "$VK_SRC" 2>/dev/null | awk '{print $2}')
NV_UUID=$(dwarfdump --uuid "$NV_SRC" 2>/dev/null | awk '{print $2}')
STAMP=$(date +%Y%m%d-%H%M%S)

if [ "$DRM_VER" != "1.3.33" ]; then
    echo "!!! 版本不匹配：期望 LsDRM=1.3.33，实际 ${DRM_VER}" >&2
    exit 1
fi

BAK_DIR="/Library/KernelCollections/LsKexts-bak-${STAMP}"
mkdir -p "$BAK_DIR"
[ -d "$DRM_DST" ] && cp -Rp "$DRM_DST" "$BAK_DIR/LsDRM.kext"
[ -f "$VK_DST" ]  && cp -p  "$VK_DST"  "$BAK_DIR/libvulkan_lisuan.dylib"
[ -f "$NV_DST" ]  && cp -p  "$NV_DST"  "$BAK_DIR/NVMTLDriver"
echo "旧文件已备份：$BAK_DIR"

echo "=== [1/4] 原子安装 libvulkan_lisuan.dylib (UUID=${VK_UUID}) ==="
mkdir -p "$(dirname "$VK_DST")"
VK_TMP="${VK_DST}.new-${STAMP}"
cp -f "$VK_SRC" "$VK_TMP"
install_name_tool -id "$VK_DST" "$VK_TMP" 2>/dev/null || true
codesign -f -s - "$VK_TMP" 2>/dev/null || true
chown root:wheel "$VK_TMP"
chmod 755 "$VK_TMP"
mv -f "$VK_TMP" "$VK_DST"

echo "=== [2/4] 原子安装 NVMTLDriver (UUID=${NV_UUID}) ==="
mkdir -p "$(dirname "$NV_DST")"
NV_TMP="${NV_DST}.new-${STAMP}"
cp -f "$NV_SRC" "$NV_TMP"
codesign -f -s - "$NV_TMP" 2>/dev/null || true
chown root:wheel "$NV_TMP"
chmod 755 "$NV_TMP"
mv -f "$NV_TMP" "$NV_DST"

echo "=== [3/4] 安装 LsDRM v${DRM_VER} (UUID=${DRM_UUID}) ==="
rm -rf "$DRM_DST"
cp -R "$DRM_SRC" "$DRM_DST"
chown -R root:wheel "$DRM_DST"
chmod -R 755 "$DRM_DST"

echo "=== [4/4] 重建 Auxiliary Kernel Collection (AuxKC via kmutil create -n aux) ==="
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
echo "✅ 已安装完成："
echo "   LsDRM ${DRM_VER}               UUID=${DRM_UUID}"
echo "   libvulkan_lisuan.dylib       UUID=${VK_UUID}"
echo "   NVMTLDriver                  UUID=${NV_UUID}"
echo "   (LsGopFB=${GOT_GOP}, LsAccel=${GOT_ACC}, LsAudio=${GOT_AUD:-none} 保持不变)"
echo ""
echo "⚠️  请执行冷启动：关机 → 拔掉主机 AC 电源 30 秒 → 重新开机。"
echo ""
echo "开机后 A/B 验收步骤："
echo "  1) 核对加载版本与默认关闭状态："
echo "     kmutil showloaded --list-only | grep -E 'LsDRM|LsAccel|LsGopFB|LsAudio'"
echo "     sysctl debug.lsdrm_surfshare debug.lsdrm_surfshare_tiled debug.lsdrm_shared_surfs debug.lsdrm_pageoffs debug.lsdrm_pageoffs_tiled debug.lsdrm_reset_count"
echo "  2) 开启 2D Tiled 跨进程共享并运行双进程验证（BGRA8 2560x1440 / 777x555 / RGBA16F 512x256 / 瞬态释放 / 回退）："
echo "     sudo sysctl -w debug.lsdrm_surfshare=1"
echo "     ls-metal-plugin/test_surfshare_2proc"
echo "     sysctl debug.lsdrm_surfshare debug.lsdrm_surfshare_tiled debug.lsdrm_shared_surfs debug.lsdrm_pageoffs debug.lsdrm_pageoffs_tiled debug.lsdrm_gce_submits debug.lsdrm_reset_count"
echo "  3) 回退对照（随时可在线关闭）："
echo "     sudo sysctl -w debug.lsdrm_surfshare=0"

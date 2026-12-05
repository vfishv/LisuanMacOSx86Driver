#!/bin/bash
#
# 纯用户态部署优化版 NVMTLDriver.bundle（-O2 + 默认关闭 4 项重型诊断，免重启！）
#   - 关闭默认 NVMTL_DISPATCH_WITNESS / NVMTL_LOSS_RECORDS / NVMTL_TABLE_SHADOW / NVMTL_INDIRECT_WITNESS
#   - 保持默认静默日志（仅记 LOG_ERR，NVMTL_VERBOSE=1 可开全日志）
#   - 风险等级：[极低风险] 纯用户态文件替换，不碰内核/AuxKC；新开 App 立即生效，注销重登后 WindowServer 生效。
#
# 用法：sudo bash ~/WorkBuddy/2026-11-05-06-55-24/ls-metal-plugin/install-nvmtl-o2.sh
set -euo pipefail

if [ "$(/usr/bin/id -u)" != "0" ]; then
    echo "需要 root：sudo bash $0" >&2
    exit 1
fi

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
SRC="$ROOT/ls-metal-plugin/build/NVMTLDriver.bundle/Contents/MacOS/NVMTLDriver"
DST="/Library/GPUBundles/NVMTLDriver.bundle/Contents/MacOS/NVMTLDriver"

if [ ! -f "$SRC" ]; then
    echo "找不到构建产物：$SRC" >&2
    exit 1
fi

STAMP=$(date +%Y%m%d-%H%M%S)
UUID=$(dwarfdump --uuid "$SRC" 2>/dev/null | awk '{print $2}')

if [ -f "$DST" ]; then
    cp -p "$DST" "${DST}.bak-${STAMP}"
    echo "旧版已备份：${DST}.bak-${STAMP}"
fi

rm -f "$DST"
cp "$SRC" "$DST"
chown root:wheel "$DST"
chmod 755 "$DST"
codesign -f -s - "$DST" 2>/dev/null || true

XLATE_SRC="$ROOT/ls-vk-bridge/xlate-target/release/libnvmtl_translate.dylib"
XLATE_DST="/Library/GPUBundles/nvmtl/libnvmtl_translate.dylib"
if [ -f "$XLATE_SRC" ]; then
    if [ -f "$XLATE_DST" ]; then
        cp -p "$XLATE_DST" "${XLATE_DST}.bak-${STAMP}"
    fi
    rm -f "$XLATE_DST"
    cp "$XLATE_SRC" "$XLATE_DST"
    install_name_tool -id "$XLATE_DST" "$XLATE_DST" 2>/dev/null || true
    chown root:wheel "$XLATE_DST"
    chmod 755 "$XLATE_DST"
    codesign -f -s - "$XLATE_DST" 2>/dev/null || true
    XLATE_UUID=$(dwarfdump --uuid "$XLATE_DST" 2>/dev/null | awk '{print $2}')
fi

VK_SRC="$ROOT/ls-vk-bridge/libvulkan_lisuan.dylib"
VK_DST="/Library/GPUBundles/nvmtl/libvulkan_lisuan.dylib"
if [ -f "$VK_SRC" ]; then
    cp -f "$VK_SRC" "$VK_DST"
    install_name_tool -id "$VK_DST" "$VK_DST" 2>/dev/null || true
    chown root:wheel "$VK_DST"
    chmod 755 "$VK_DST"
    codesign -f -s - "$VK_DST" 2>/dev/null || true
    VK_UUID=$(dwarfdump --uuid "$VK_DST" 2>/dev/null | awk '{print $2}')
fi

VPU_SRC="$ROOT/ls-vpu/liblsvt_h264.dylib"
VPU_DST="/Library/GPUBundles/nvmtl/liblsvt_h264.dylib"
if [ -f "$VPU_SRC" ]; then
    rm -f "$VPU_DST"
    cp "$VPU_SRC" "$VPU_DST"
    install_name_tool -id "$VPU_DST" "$VPU_DST" 2>/dev/null || true
    chown root:wheel "$VPU_DST"
    chmod 755 "$VPU_DST"
    codesign -f -s - "$VPU_DST" 2>/dev/null || true
    VPU_UUID=$(dwarfdump --uuid "$VPU_DST" 2>/dev/null | awk '{print $2}')
fi

USER_HOME="${SUDO_USER:+$(eval echo ~$SUDO_USER)}"
USER_HOME="${USER_HOME:-$HOME}"
GF_VA_SRC="$USER_HOME/Downloads/Lisuan/driver-analysis/lib/usr/lib/x86_64-linux-gnu/dri/gf_drv_video.so"
GF_VA_DST="/Library/GPUBundles/nvmtl/linux/gf_drv_video.so"
if [ -f "$GF_VA_SRC" ] && [ ! -f "$GF_VA_DST" ]; then
    mkdir -p /Library/GPUBundles/nvmtl/linux
    cp "$GF_VA_SRC" "$GF_VA_DST"
    chown root:wheel "$GF_VA_DST"
    chmod 644 "$GF_VA_DST"
fi

# #503: 共享着色器缓存目录（aircache / spvcache），仅 _windowserver 可写（0755），防止其他账号投毒，
# 并让 WindowServer 在重启/重登后持久化复用 AIR/SPIR-V 缓存而非冷启动从零翻译。
for c in aircache spvcache; do
    CACHE_DIR="/Library/GPUBundles/nvmtl/$c"
    if [ -d "$CACHE_DIR" ] && [ -n "$(find "$CACHE_DIR" \( ! -user _windowserver -o -perm -o+w -o -perm -g+w \) -print -quit 2>/dev/null)" ]; then
        rm -rf "$CACHE_DIR"
        echo "  说明：重置非 _windowserver 独占的缓存目录 $CACHE_DIR"
    fi
    mkdir -p "$CACHE_DIR"
    chown -R _windowserver:wheel "$CACHE_DIR"
    chmod 0755 "$CACHE_DIR"
done

rm -f /tmp/nvmtl.log /private/tmp/nvmtl.log

echo "=== 优化版 Metal/Vulkan/VPU 用户态组件已部署（免重启）==="
echo "  NVMTLDriver       ：${DST} (UUID=${UUID})"
echo "  libnvmtl_translate：${XLATE_DST} (UUID=${XLATE_UUID:-N/A})"
echo "  libvulkan_lisuan  ：${VK_DST} (UUID=${VK_UUID:-N/A}, IOKit-first 零泄漏)"
echo "  liblsvt_h264      ：${VPU_DST} (UUID=${VPU_UUID:-N/A}, VC9000D/E VideoToolbox)"
echo "  shader cache      ：/Library/GPUBundles/nvmtl/{aircache,spvcache} (_windowserver:wheel 0755)"
echo "  gf_drv_video.so   ：$([ -f "$GF_VA_DST" ] && echo "$GF_VA_DST (OK)" || echo "未找到，请手动拷贝")"
echo "  说明              ：新启动的 App 立即生效；重启或 sudo killall WindowServer 后 WindowServer 生效。"

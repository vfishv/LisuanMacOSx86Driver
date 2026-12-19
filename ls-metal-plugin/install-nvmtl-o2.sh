#!/bin/bash
#
# 纯用户态部署优化版 NVMTLDriver.bundle（-O2 + 默认关闭 4 项重型诊断，免重启！）
#   - 关闭默认 NVMTL_DISPATCH_WITNESS / NVMTL_LOSS_RECORDS / NVMTL_TABLE_SHADOW / NVMTL_INDIRECT_WITNESS
#   - 保持默认静默日志（仅记 LOG_ERR，NVMTL_VERBOSE=1 可开全日志）
#   - 风险等级：[极低风险] 纯用户态文件替换，不碰内核/AuxKC；新开 App 立即生效，注销重登后 WindowServer 生效。
#
# 用法：sudo bash ls-metal-plugin/install-nvmtl-o2.sh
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

AIRDIS_SRC="$ROOT/ls-metal-plugin/build/NVMTLDriver.bundle/Contents/MacOS/nvmtl-air-dis"
AIRDIS_DST="/Library/GPUBundles/NVMTLDriver.bundle/Contents/MacOS/nvmtl-air-dis"
if [ -f "$AIRDIS_SRC" ]; then
    rm -f "$AIRDIS_DST"
    cp "$AIRDIS_SRC" "$AIRDIS_DST"
    chown root:wheel "$AIRDIS_DST"
    chmod 755 "$AIRDIS_DST"
    codesign -f -s - "$AIRDIS_DST" 2>/dev/null || true
fi

AIRRT_SRC="$ROOT/ls-metal-plugin/build/NVMTLDriver.bundle/Contents/MacOS/air-runtime"
AIRRT_DST="/Library/GPUBundles/NVMTLDriver.bundle/Contents/MacOS/air-runtime"
AIRRT_INFO="未更新（沿用现有）"
if [ -f "$AIRRT_SRC/libLLVM.dylib" ] && [ -f "$AIRRT_SRC/libzstd.1.dylib" ]; then
    if python3 "$ROOT/ls-metal-plugin/check_air_runtime.py" "$AIRRT_SRC/libLLVM.dylib" >/dev/null 2>&1; then
        if [ -d "$AIRRT_DST" ]; then
            cp -Rp "$AIRRT_DST" "${AIRRT_DST}.bak-${STAMP}"
            echo "旧版 air-runtime 已备份：${AIRRT_DST}.bak-${STAMP}"
        fi
        mkdir -p "$AIRRT_DST"
        rm -f "$AIRRT_DST"/libz3.*.dylib "$AIRRT_DST/libLLVM.dylib" "$AIRRT_DST/libzstd.1.dylib"
        cp "$AIRRT_SRC/libLLVM.dylib" "$AIRRT_DST/libLLVM.dylib"
        cp "$AIRRT_SRC/libzstd.1.dylib" "$AIRRT_DST/libzstd.1.dylib"
        chown -R root:wheel "$AIRRT_DST"
        chmod 755 "$AIRRT_DST/libLLVM.dylib" "$AIRRT_DST/libzstd.1.dylib"
        codesign -f -s - "$AIRRT_DST/libzstd.1.dylib" "$AIRRT_DST/libLLVM.dylib" 2>/dev/null || true
        AIRRT_SZ=$(du -sh "$AIRRT_DST" | awk '{print $1}')
        AIRRT_INFO="${AIRRT_DST} (精简符号隔离 LLVM 21.1.8, 0 weak-def-coalesce, 总计 ${AIRRT_SZ})"
    else
        echo "警告：$AIRRT_SRC/libLLVM.dylib 未通过符号隔离门禁，保留现有 air-runtime" >&2
    fi
fi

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
    if [ -f "$VK_DST" ]; then
        cp -p "$VK_DST" "${VK_DST}.bak-${STAMP}"
    fi
    rm -f "$VK_DST"
    cp "$VK_SRC" "$VK_DST"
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

# #503: 共享着色器缓存目录（aircache / spvcache / sccache），仅 _windowserver 可写（0755），防止其他账号投毒，
# 并让 WindowServer 与所有沙箱进程（VTDecoderXPCService / WallpaperVideoExtension / Safari / Chrome）
# 均可只读命中预热的 AIR/SPIR-V/SC 缓存而非冷启动从零翻译/编译。
for c in aircache spvcache sccache; do
    CACHE_DIR="/Library/GPUBundles/nvmtl/$c"
    if [ -d "$CACHE_DIR" ] && [ -n "$(find "$CACHE_DIR" \( ! -user _windowserver -o -perm -o+w -o -perm -g+w \) -print -quit 2>/dev/null)" ]; then
        rm -rf "$CACHE_DIR"
        echo "  说明：重置非 _windowserver 独占的缓存目录 $CACHE_DIR"
    fi
    mkdir -p "$CACHE_DIR"
    chown -R _windowserver:wheel "$CACHE_DIR"
    chmod 0755 "$CACHE_DIR"
done

# 同步白名单 nvmtl-allow.txt（零排除：重新启用 VTDecoderXPCService 与 WallpaperVideoExtension）
ALLOW_SRC="$ROOT/ls-metal-plugin/nvmtl-allow.txt"
ALLOW_DST="/Library/GPUBundles/nvmtl-allow.txt"
if [ -f "$ALLOW_SRC" ]; then
    if [ -f "$ALLOW_DST" ]; then
        cp -p "$ALLOW_DST" "${ALLOW_DST}.bak-${STAMP}"
    fi
    cp "$ALLOW_SRC" "$ALLOW_DST"
    chown root:wheel "$ALLOW_DST"
    chmod 644 "$ALLOW_DST"
fi

# 预热 VideoToolbox default.metallib 与桌面核心着色器到系统共享缓存（_windowserver:wheel 0755/0644）
PREWARM_BIN="$ROOT/ls-metal-plugin/build/prewarm_vt_cache"
WS_PREFLIGHT_BIN="$ROOT/ls-metal-plugin/stage2_metal_test"
if [ -x "$PREWARM_BIN" ] || [ -x "$WS_PREFLIGHT_BIN" ]; then
    STAGE="/tmp/nvmtl-prewarm-${STAMP}"
    mkdir -p "$STAGE/aircache" "$STAGE/spvcache" "$STAGE/sccache"
    echo "=== 预热系统共享着色器缓存（aircache / spvcache / sccache，后续沙箱进程 <1s 命中）==="
    PREWARM_OK=0
    if [ -x "$PREWARM_BIN" ]; then
        if NVMTL_AIRCACHE="$STAGE/aircache" NVMTL_CACHE_SYNC_IO=1 \
           LS_VK_CACHE_DIR="$STAGE/sccache" "$PREWARM_BIN"; then
            PREWARM_OK=1
        else
            echo "  警告：VideoToolbox 预热未完全成功（不影响部署，运行期按需回填）" >&2
        fi
    fi
    if [ -x "$WS_PREFLIGHT_BIN" ]; then
        if NVMTL_AIRCACHE="$STAGE/aircache" NVMTL_CACHE_SYNC_IO=1 \
           LS_VK_CACHE_DIR="$STAGE/sccache" "$WS_PREFLIGHT_BIN" --ws-preflight >/dev/null 2>&1; then
            PREWARM_OK=1
        fi
    fi
    if [ "$PREWARM_OK" = "1" ]; then
        for c in aircache spvcache; do
            if [ -d "$STAGE/$c" ]; then
                find "$STAGE/$c" -maxdepth 1 -type f -exec cp -f {} "/Library/GPUBundles/nvmtl/$c/" \;
                chown -R _windowserver:wheel "/Library/GPUBundles/nvmtl/$c"
                find "/Library/GPUBundles/nvmtl/$c" -type f -exec chmod 0644 {} \;
                chmod 0755 "/Library/GPUBundles/nvmtl/$c"
            fi
        done
        if [ -d "$STAGE/sccache" ]; then
            cp -R "$STAGE/sccache/." "/Library/GPUBundles/nvmtl/sccache/" 2>/dev/null || true
            chown -R _windowserver:wheel "/Library/GPUBundles/nvmtl/sccache"
            find "/Library/GPUBundles/nvmtl/sccache" -type d -exec chmod 0755 {} \;
            find "/Library/GPUBundles/nvmtl/sccache" -type f -exec chmod 0644 {} \;
        fi
        SC_CNT=$(find "/Library/GPUBundles/nvmtl/sccache" -type f 2>/dev/null | wc -l | tr -d ' ')
        echo "  sccache 预热条目  ：${SC_CNT} files (/Library/GPUBundles/nvmtl/sccache)"
    fi
    rm -rf "$STAGE"
fi

rm -f /tmp/nvmtl.log /private/tmp/nvmtl.log

echo "=== 优化版 Metal/Vulkan/VPU 用户态组件已部署（免重启）==="
echo "  NVMTLDriver       ：${DST} (UUID=${UUID})"
echo "  air-runtime       ：${AIRRT_INFO}"
echo "  libnvmtl_translate：${XLATE_DST} (UUID=${XLATE_UUID:-N/A})"
echo "  libvulkan_lisuan  ：${VK_DST} (UUID=${VK_UUID:-N/A}, IOKit-first 零泄漏)"
echo "  liblsvt_h264      ：${VPU_DST} (UUID=${VPU_UUID:-N/A}, VC9000D/E VideoToolbox)"
echo "  nvmtl-allow.txt   ：${ALLOW_DST} (零排除)"
echo "  shader cache      ：/Library/GPUBundles/nvmtl/{aircache,spvcache,sccache} (_windowserver:wheel 0755, files 0644)"
echo "  gf_drv_video.so   ：$([ -f "$GF_VA_DST" ] && echo "$GF_VA_DST (OK)" || echo "未找到，请手动拷贝")"
echo "  说明              ：新启动的 App 立即生效；重启或 sudo killall VTDecoderXPCService WallpaperVideoExtension 后两项白名单服务即刻生效。"

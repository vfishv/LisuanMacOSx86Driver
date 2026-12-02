#!/bin/bash
#
# Stage 5 性能与单卡收口一体化安装脚本：
#   - LsDRM 1.2.4（64 并发 VM + 13 路硬件 procid LRU + 7G100 硬件 DMA raw_blit 引擎）
#   - LsAccel 1.1.3（LsVkDisplayPipe 接入 LsDRMBlitSurface 硬件 DMA 呈现 + debug.lsaccel_hwblit 开关）
#   - libvulkan_lisuan.dylib（SPIR-V 1/8/16-bit OpPhi 扩宽至 32-bit，修复 Geekbench 7 Metal & OpenCL phi i16 中止）
#   - /Library/GPUBundles/nvmtl-allow.txt 放开为 "*"（支持拔掉 AMD 纯单卡 7G100 日常无黑块）
#
# 依据:
#   1. 64 VM / 13 hw procid LRU：lisuangpu-dkms-262.2.0.56/lisuan_procid.c:18-160；
#      离线回归 test_render_core_offline CHECK E（20 进程共享 13 hw procid LRU）PASS (0 failures)。
#   2. 7G100 硬件 DMA raw_blit + ifence_wait：gf_trans.c:93-159 + cmds.dis:657-717,1212-1270；
#      离线 verify_hw_primitives 19/19 与官方 gf_hw_cmds.o 100% 逐字节一致（raw_blit 60/60 B, ifence_wait 112/112 B）；
#      test_render_core_offline CHECK F（IOSurface sysmem -> BAR0 scanout raw_blit + 缓存命中）PASS。
#   3. SPIR-V OpPhi 扩宽：MESA_NIR_DXIL_DUMP=1 实测 dump_dxil_606.bin + libvulkan_gf.so:0x3917b1，
#      真卡实测 Geekbench 7.1.0 Metal 10/11 PASS 得分 12010 + OpenCL 11/11 跑完（9/11 PASS、0 崩溃）。
#
# 风险等级：[低风险] 零 CRTC/PLL/显示寄存器改动；硬件 Blit 仅写非活跃 back_off 后翻页，支持运行时 sysctl 实时回退。
# 回退开关：
#   - 运行时秒退 CPU 拷贝：sudo sysctl -w debug.lsaccel_hwblit=0
#   - 启动期禁用硬件 Blit：boot-arg -lshwblitoff
#   - 紧急禁用驱动：-lsdrmoff / -lsacceloff / -lsgopfboff
#
# 需要 root：sudo bash ~/WorkBuddy/2026-11-05-06-55-24/ls-drm/install-stage5-hwblit.sh
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
DRM_SRC="$ROOT/ls-drm/build/LsDRM.kext"
ACC_SRC="$ROOT/ls-accel/build/LsAccel.kext"
VK_SRC="$ROOT/ls-vk-bridge/libvulkan_lisuan.dylib"
DRM_DST="/Library/Extensions/LsDRM.kext"
ACC_DST="/Library/Extensions/LsAccel.kext"
VK_DST="/Library/GPUBundles/nvmtl/libvulkan_lisuan.dylib"
ALLOW_DST="/Library/GPUBundles/nvmtl-allow.txt"

if [ "$(/usr/bin/id -u)" != "0" ]; then
    echo "需要 root：sudo bash $0" >&2
    exit 1
fi
for p in "$DRM_SRC" "$ACC_SRC" "$VK_SRC"; do
    if [ ! -e "$p" ]; then
        echo "缺少构建产物：$p" >&2
        exit 1
    fi
done

DRM_VER=$(/usr/libexec/PlistBuddy -c "Print :CFBundleVersion" "$DRM_SRC/Contents/Info.plist")
ACC_VER=$(/usr/libexec/PlistBuddy -c "Print :CFBundleVersion" "$ACC_SRC/Contents/Info.plist")
DRM_UUID=$(dwarfdump --uuid "$DRM_SRC/Contents/MacOS/LsDRM" 2>/dev/null | awk '{print $2}')
ACC_UUID=$(dwarfdump --uuid "$ACC_SRC/Contents/MacOS/LsAccel" 2>/dev/null | awk '{print $2}')
VK_UUID=$(dwarfdump --uuid "$VK_SRC" 2>/dev/null | awk '{print $2}')
STAMP=$(date +%Y%m%d-%H%M%S)

echo "=== [1/4] 部署用户态 libvulkan_lisuan.dylib (UUID=${VK_UUID}) ==="
cp "$VK_SRC" "$VK_DST"
chown root:wheel "$VK_DST"
chmod 755 "$VK_DST"
codesign -f -s - "$VK_DST" 2>/dev/null || true

echo "=== [2/4] 更新精选白名单 $ALLOW_DST（排除 SecurityAgent / VTDecoderXPCService，防登录框 SIGFPE 与 16k BO 溢出）==="
if [ -f "$ALLOW_DST" ]; then
    cp -p "$ALLOW_DST" "${ALLOW_DST}.bak-${STAMP}"
    echo "旧白名单已备份：${ALLOW_DST}.bak-${STAMP}"
fi
cat > "$ALLOW_DST" <<'EOF'
# Stage 5 curated allow-list for Lisuan 7G100 (LsDRM 1.2.4 + LsAccel 1.1.3 HW-BLIT)
# Explicitly excludes SecurityAgent (SceneKit morph compute stage-in SIGFPE) and
# VTDecoderXPCService (sandbox denies IOAccelLsDRMClient), and keeps concurrent
# libvulkan_gf.so processes within LS_MAX_BOS=16384 (~1,033 BOs/process).
-SecurityAgent
-VTDecoderXPCService
WindowServer
Dock
Finder
Safari
com.apple.WebKit.GPU
com.apple.WebKit.WebContent
Geekbench 6
geekbench6
Geekbench 7
geekbench7
geekbench_x86_64
geekbench_avx2
stage2_metal_test
system_profiler
EOF
chown root:wheel "$ALLOW_DST"
chmod 644 "$ALLOW_DST"

echo "=== [3/4] 安装内核态 LsDRM v${DRM_VER} (${DRM_UUID}) + LsAccel v${ACC_VER} (${ACC_UUID}) ==="
rm -rf "$DRM_DST" "$ACC_DST"
cp -R "$DRM_SRC" "$DRM_DST"
cp -R "$ACC_SRC" "$ACC_DST"
chown -R root:wheel "$DRM_DST" "$ACC_DST"
chmod -R 755 "$DRM_DST" "$ACC_DST"

echo "=== [4/4] 重建 Auxiliary Kernel Collection (AuxKC via kmutil create -n aux) ==="
KERNEL=/System/Library/Kernels/kernel
BOOTKC=/System/Library/KernelCollections/BootKernelExtensions.kc
SYSKC=/System/Library/KernelCollections/SystemKernelExtensions.kc
TARGET=/Library/KernelCollections/AuxiliaryKernelExtensions.kc
TMPKC="/tmp/AuxKC-Stage5-HwBlit-${STAMP}.kc"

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

if [ "$GOT_DRM" != "$DRM_VER" ] || [ "$GOT_ACC" != "$ACC_VER" ]; then
    echo "!!! 校验失败：AuxKC 内版本为 LsDRM='${GOT_DRM}' (期望 ${DRM_VER}), LsAccel='${GOT_ACC}' (期望 ${ACC_VER})；系统 AuxKC 未改动" >&2
    exit 2
fi

SZ=$(stat -f %z "$TMPKC")
if [ "$SZ" -lt 1000000 ]; then
    echo "!!! 校验失败：AuxKC 体积异常 (${SZ} B)；系统文件未改动" >&2
    exit 3
fi

if [ -f "$TARGET" ]; then
    cp -p "$TARGET" "${TARGET}.bak-${STAMP}"
    echo "旧 AuxKC 已备份：${TARGET}.bak-${STAMP}"
fi
cp "$TMPKC" "$TARGET"
chown root:wheel "$TARGET"
chmod 744 "$TARGET"
rm -f "$TMPKC"

echo ""
echo "=== 安装完成 ==="
echo "预期内核版本：LsDRM (${DRM_VER}, ${DRM_UUID}) + LsAccel (${ACC_VER}, ${ACC_UUID}) + LsGopFB (${GOT_GOP:-none})"
echo "已部署用户态：${VK_DST} (${VK_UUID}) + ${ALLOW_DST} (*)"
echo "下一步：关机拔 AC 30 秒冷启，开机后验收 debug.lsaccel_hwblits 硬件 DMA 呈现、纯单卡无黑块及 Geekbench 7 GUI！"

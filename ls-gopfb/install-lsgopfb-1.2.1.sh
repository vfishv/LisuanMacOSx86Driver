#!/bin/bash
#
# LsGopFB 1.2.1 单卡 WSAA / DisplayPipe 修复安装脚本
#   - LsGopFB 1.2.1：新增空子类 LsAmdGopFB : public LsGopFB（Info.plist IOClass=LsAmdGopFB，
#     多头副屏同步实例化 LsAmdGopFB），解决纯单卡（拔掉 AMD RX 6600）模式下 macOS 15
#     CoreDisplay::GetGPUVendorForFramebufferService() 找不到已知厂商子串导致
#     gSystemGPUVendors == 0 -> EnableWSAA()=false -> 跳过 kIOWSAA=0x80000013、
#     LsVkDisplayPipe 0 帧回退 copy_forward_region (0xe00002bc) 黑屏的问题。
#   - LsAccel.kext / LsDRM.kext 零改动（LsAccel 的 serviceMatching("LsGopFB") 按 IOKit
#     继承树自动匹配子类 LsAmdGopFB）。
#
# 依据:
#   1. macOS 15.7.9 CoreDisplay.framework 反汇编：
#      - GetGPUVendorForFramebufferService (0x7ff81a419c38)：对 IOObjectCopyClass(fb) 按
#        kCFCompareCaseInsensitive 依次匹配 "Intel"(0x2)/"AMD"(0x4)/"AppleParavirt"(0x10)/"NVDA"(0x8)，
#        其余返回 0x1（在 GetSystemGPUVendors_block_invoke 0x7ff81a419eae 被 andb $0xfe 掩成 0）。
#      - EnableWSAA (0x7ff81a347f76) & UseIOPresentment (0x7ff81a344b40)：若 gSystemGPUVendors == 0
#        直接返回 false；CGXMappedDisplayStart (0x7ff81a3e7444) 据此跳过 kIOWSAA=0x80000013。
#   2. 本机四次开机日志实测对照：01:46/02:52（AMD 在槽，gSystemGPUVendors=0x4）44,765 帧 HW-BLIT；
#      02:47/03:21（纯单卡，gSystemGPUVendors=0）0 帧并持续报 copy_forward_region (0xe00002bc)。
#
# 风险等级：[极低风险] 零硬件寄存器/DDM/时序改动，仅增加 IOFramebuffer 派生类名。
# 回退：sudo bash ~/WorkBuddy/2026-11-05-06-55-24/ls-gopfb/install-stage5.sh 或 boot-arg -lsgopfboff
#
# 需要 root：sudo bash ~/WorkBuddy/2026-11-05-06-55-24/ls-gopfb/install-lsgopfb-1.2.1.sh
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
FB_SRC="$ROOT/ls-gopfb/build/LsGopFB.kext"
FB_DST="/Library/Extensions/LsGopFB.kext"

if [ ! -d "$FB_SRC" ]; then
    echo "找不到构建产物 $FB_SRC" >&2
    exit 1
fi
if [ "$(/usr/bin/id -u)" != "0" ]; then
    echo "需要 root：sudo bash $0" >&2
    exit 1
fi

FB_VER=$(/usr/libexec/PlistBuddy -c "Print :CFBundleVersion" "$FB_SRC/Contents/Info.plist")
FB_CLS=$(/usr/libexec/PlistBuddy -c "Print :IOKitPersonalities:LsGopFB-7G100:IOClass" "$FB_SRC/Contents/Info.plist")
FB_UUID=$(dwarfdump --uuid "$FB_SRC/Contents/MacOS/LsGopFB" 2>/dev/null | awk '{print $2}')

if [ "$FB_CLS" != "LsAmdGopFB" ]; then
    echo "!!! 校验失败：IOClass='${FB_CLS}' (期望 LsAmdGopFB)" >&2
    exit 2
fi

echo "=== [1/3] 部署静默版 NVMTLDriver.bundle（默认仅记错误，设 NVMTL_VERBOSE=1 可开全日志） ==="
MTL_SRC="$ROOT/ls-metal-plugin/build/NVMTLDriver.bundle/Contents/MacOS/NVMTLDriver"
MTL_DST="/Library/GPUBundles/NVMTLDriver.bundle/Contents/MacOS/NVMTLDriver"
if [ -f "$MTL_SRC" ] && [ -d "/Library/GPUBundles/NVMTLDriver.bundle/Contents/MacOS" ]; then
    MTL_UUID=$(dwarfdump --uuid "$MTL_SRC" 2>/dev/null | awk '{print $2}')
    rm -f "$MTL_DST"
    cp "$MTL_SRC" "$MTL_DST"
    chown root:wheel "$MTL_DST"
    chmod 755 "$MTL_DST"
    codesign -f -s - "$MTL_DST" 2>/dev/null || true
    rm -f /tmp/nvmtl.log /private/tmp/nvmtl.log
    echo "  NVMTLDriver  : UUID=${MTL_UUID} (quiet by default)"
fi

echo "=== [2/3] 安装 LsGopFB v${FB_VER} (IOClass=${FB_CLS}, UUID=${FB_UUID}) ==="
rm -rf "$FB_DST"
cp -R "$FB_SRC" "$FB_DST"
chown -R root:wheel "$FB_DST"
chmod -R 755 "$FB_DST"

echo "=== [3/3] 重建 Auxiliary Kernel Collection (AuxKC via kmutil create -n aux) ==="
KERNEL=/System/Library/Kernels/kernel
BOOTKC=/System/Library/KernelCollections/BootKernelExtensions.kc
SYSKC=/System/Library/KernelCollections/SystemKernelExtensions.kc
TARGET=/Library/KernelCollections/AuxiliaryKernelExtensions.kc
STAMP=$(date +%Y%m%d-%H%M%S)
TMPKC="/tmp/AuxKC-LsGopFB-${FB_VER}-${STAMP}.kc"

rm -f "$TMPKC"
kmutil create -n aux --no-variant-extension -z --force \
    -k "$KERNEL" -B "$BOOTKC" -S "$SYSKC" \
    -r /Library/Extensions -A "$TMPKC"

echo "=== 校验新 AuxKC 内容 (kmutil inspect) ==="
INSPECT=$(kmutil inspect -A "$TMPKC" --no-variant-extension 2>/dev/null \
    | awk -F'\t' 'NF>=3 && $1 ~ /^[a-zA-Z0-9]/ { printf "%-40s %-10s %s\n", $1, $2, $3 }')
echo "$INSPECT"

GOT_FB=$(echo "$INSPECT"  | awk '$1=="com.lisuan.LsGopFB" {print $2}')
GOT_AC=$(echo "$INSPECT"  | awk '$1=="com.lisuan.LsAccel" {print $2}')
GOT_DRM=$(echo "$INSPECT" | awk '$1=="com.lisuan.driver.LsDRM" {print $2}')
if [ "$GOT_FB" != "$FB_VER" ] || [ -z "$GOT_AC" ] || [ -z "$GOT_DRM" ]; then
    echo "!!! 校验失败：FB=${GOT_FB}(exp ${FB_VER}) AC=${GOT_AC} DRM=${GOT_DRM}；系统文件未改动" >&2
    exit 3
fi

SZ=$(stat -f %z "$TMPKC")
if [ "$SZ" -lt 1000000 ]; then
    echo "!!! 校验失败：AuxKC 体积异常 (${SZ} B)；系统文件未改动" >&2
    exit 4
fi

if [ -f "$TARGET" ]; then
    cp -p "$TARGET" "${TARGET}.bak-${STAMP}"
    echo "旧 AuxKC 已备份：${TARGET}.bak-${STAMP}"
fi

mv "$TMPKC" "$TARGET"
chown root:wheel "$TARGET"
chmod 644 "$TARGET"

echo ""
echo "=== LsGopFB ${FB_VER} 安装完成（重启后生效）==="
echo "  LsGopFB.kext : v${FB_VER}  IOClass=${FB_CLS}  UUID=${FB_UUID}"
echo "  LsAccel.kext : v${GOT_AC}"
echo "  LsDRM.kext   : v${GOT_DRM}"
echo ""
echo "下一步："
echo "  1. 关机 -> 拔掉 AMD RX 6600 电源线、双显示器接 Lisuan 7G100 -> 断电 30 秒 -> 冷启动开机"
echo "  2. 开机后核对："
echo "     kmutil showloaded --list-only | grep -E 'LsDRM|LsAccel|LsGopFB'"
echo "     sysctl debug.lsaccel_frames_ok debug.lsaccel_hwblits debug.lsaccel_flips"

#!/bin/bash
#
# LsDRM 1.1.3（Stage 3C WindowServer 沙盒穿透版）安装脚本：安装 /Library/Extensions/LsDRM.kext 并通过 kmutil create -n aux 重建 AuxKC
#
# 依据:
#   1. 2026-12-01 04:06:56.115 真卡实测日志：WindowServer(177) 已成功加载 NVMTLDriver.bundle + libvulkan_lisuan.dylib +
#      Linux libvulkan_gf.so 并通过 vkCreateInstance，但被 Seatbelt 沙盒拦截 open("/dev/dri/renderD128", O_RDWR)：
#      `Sandbox: WindowServer(177) deny(1) file-write-data /dev/dri/renderD128`
#   2. 系统沙盒与参考实现依据：
#      - /System/Library/Sandbox/Profiles/com.apple.WindowServer.sb:83 (`(allow iokit-open (iokit-registry-entry-class-prefix "IOAccel"))`)
#      - NullMoth nvidia-macos-driver kexts/NVRM/NVRM.cpp:2387 (`class IOAccelNVRMBridge : public NVRMUserClient`)
#   3. 改动范围：仅在 LsDRM.cpp 新增 IOAccelLsDRMClient : public IOUserClient（selector 0 直接复用既有 lsdrm_dispatch_ioctl），
#      零硬件寄存器写路径改动，保留原 /dev/dri/renderD128 兼容。
#
# 风险等级：[低风险/可控] 启动期 0 MMIO 写；零显示/CRTC/PLL 写；底部 32 MiB GOP 永久锁定。
# 回退开关：-lsdrmoff（禁用） / lsdrm_ro=1（退回只读探针） / lsdrm_nomhb=1（关闭 MHB/PCIe 初始化）
#
# 需要 root：sudo bash ~/WorkBuddy/2026-11-05-06-55-24/ls-drm/install-lsdrm-1.1.3.sh
set -euo pipefail

DIR="$(cd "$(dirname "$0")" && pwd)"
SRC="$DIR/build/LsDRM.kext"
DST="/Library/Extensions/LsDRM.kext"

if [ ! -d "$SRC" ]; then
    echo "找不到 $SRC —— 请先运行 bash $DIR/build.sh" >&2
    exit 1
fi
if [ "$(/usr/bin/id -u)" != "0" ]; then
    echo "需要 root：sudo bash $0" >&2
    exit 1
fi

VER=$(/usr/libexec/PlistBuddy -c "Print :CFBundleVersion" "$SRC/Contents/Info.plist")
UUID=$(dwarfdump --uuid "$SRC/Contents/MacOS/LsDRM" 2>/dev/null | awk '{print $2}')
echo "Installing LsDRM.kext v${VER} (UUID=${UUID}) -> $DST"

rm -rf "$DST"
cp -R "$SRC" "$DST"
chown -R root:wheel "$DST"
chmod -R 755 "$DST"

echo "Rebuilding Auxiliary Kernel Collection (AuxKC via kmutil create -n aux)..."
KERNEL=/System/Library/Kernels/kernel
BOOTKC=/System/Library/KernelCollections/BootKernelExtensions.kc
SYSKC=/System/Library/KernelCollections/SystemKernelExtensions.kc
TARGET=/Library/KernelCollections/AuxiliaryKernelExtensions.kc
TMPKC="/tmp/AuxKC-LsDRM-${VER}.kc"

rm -f "$TMPKC"
kmutil create -n aux --no-variant-extension -z --force \
    -k "$KERNEL" -B "$BOOTKC" -S "$SYSKC" \
    -r /Library/Extensions -A "$TMPKC"

echo "=== 校验新 AuxKC 内容 (kmutil inspect) ==="
INSPECT=$(kmutil inspect -A "$TMPKC" --no-variant-extension 2>/dev/null \
    | awk -F'\t' 'NF>=3 && $1 ~ /^[a-zA-Z0-9]/ { printf "%-40s %-10s %s\n", $1, $2, $3 }')
echo "$INSPECT"

GOT_VER=$(echo "$INSPECT" | awk '$1=="com.lisuan.driver.LsDRM" {print $2}')
GOT_ACCEL=$(echo "$INSPECT" | awk '$1=="com.lisuan.LsAccel" {print $2}')
GOT_GOP=$(echo "$INSPECT" | awk '$1=="com.lisuan.LsGopFB" {print $2}')
if [ "$GOT_VER" != "$VER" ]; then
    echo "!!! 校验失败：新 AuxKC 中 com.lisuan.driver.LsDRM 版本为 '${GOT_VER}'，期望 '${VER}'；系统文件未改动" >&2
    exit 2
fi

SZ=$(stat -f %z "$TMPKC")
if [ "$SZ" -lt 1000000 ]; then
    echo "!!! 校验失败：AuxKC 体积异常 (${SZ} B)；系统文件未改动" >&2
    exit 3
fi

STAMP=$(date +%Y%m%d-%H%M%S)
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
echo "预期版本：LsDRM (${VER}) + LsAccel (${GOT_ACCEL:-none}) + LsGopFB (${GOT_GOP:-none})"
echo "预期 UUID：${UUID}"
echo "下一步：运行 stage2-install-bundle.sh 更新 libvulkan_lisuan.dylib，然后插 Lisuan 7G100 冷启动！"

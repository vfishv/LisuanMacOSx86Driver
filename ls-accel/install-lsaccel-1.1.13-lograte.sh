#!/bin/bash
#
# LsAccel 1.1.13 安装脚本（内核日志速率上限 200 行/秒 + debug.lsaccel_log_dropped + -lsaccelverbose）：
#
#   本版在 1.1.12 基础上新增纯软件日志限流闸门（零硬件寄存器写入，不触碰 LsDRM / LsGopFB）：
#     - 新增自包含 `ls-accel/ls_lograte.h`，将 `LSACCEL_LOG` 限制为每 1000 ms 最多输出 200 行；
#     - 超限后在下一秒窗口首行上报丢弃条数，防止应用异常时逐帧报错刷爆系统内核日志；
#     - 新增只读 sysctl `debug.lsaccel_log_dropped` 观测累计丢弃行数；
#     - 新增 boot-arg `-lsaccelverbose` 随时解除速率上限。
#
# 依据:
#   1. NullMoth `nvidia-macos-driver` Driver 3.2 (`f9e3dd0`, issue #382):
#      - `kexts/NVRM/nvrm_lograte.h`（1 秒时间窗 + 丢弃计数上报）
#      - `kexts/NVRM/accel/nvrm-accel.cpp:62-67,122-129`（`ALOG` 接入 200 行/秒限流 + verbose 开关）
#   2. 离线单元测试与严格编译验证通过:
#      - `ls-accel/test_lograte.c`：8/8 用例全部 PASS（200 行放行、第 201 行限流、跨秒首行上报丢弃数、时钟回拨安全、tick 0 边界）
#      - `ls-accel/build.sh`：`-Wall -Werror` 零警告，`x86_64` 符号表校验通过
#
# 风险等级：[极低风险] 纯软件日志限流，写零硬件寄存器，不修改 LsDRM.kext / LsGopFB.kext。
# 回退：OpenCore boot-arg 加 `-lsaccelverbose` 可实时解除限流；
#       或恢复 `/Library/KernelCollections/LsAccel-bak-*` 与 `AuxiliaryKernelExtensions.kc.bak-*` 并冷启动（拔 AC 30 秒）。
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
ACC_SRC="$ROOT/ls-accel/build/LsAccel.kext"
ACC_DST="/Library/Extensions/LsAccel.kext"

if [ ! -e "$ACC_SRC" ]; then
    echo "找不到构建产物：$ACC_SRC（请先运行 bash ls-accel/build.sh）" >&2
    exit 1
fi
if [ "$(/usr/bin/id -u)" != "0" ]; then
    echo "需要 root：sudo bash $0" >&2
    exit 1
fi

ACC_VER=$(/usr/libexec/PlistBuddy -c "Print :CFBundleVersion" "$ACC_SRC/Contents/Info.plist")
ACC_UUID=$(dwarfdump --uuid "$ACC_SRC/Contents/MacOS/LsAccel" 2>/dev/null | awk '{print $2}')
STAMP=$(date +%Y%m%d-%H%M%S)

if [ "$ACC_VER" != "1.1.13" ]; then
    echo "!!! 版本不匹配：期望 LsAccel=1.1.13，实际 ${ACC_VER}" >&2
    exit 1
fi

BAK_DIR="/Library/KernelCollections/LsAccel-bak-${STAMP}"
mkdir -p "$BAK_DIR"
[ -d "$ACC_DST" ] && cp -Rp "$ACC_DST" "$BAK_DIR/LsAccel.kext"
echo "旧 kext 已备份：$BAK_DIR"

echo "=== [1/2] 安装 LsAccel v${ACC_VER} (UUID=${ACC_UUID}) ==="
rm -rf "$ACC_DST"
cp -R "$ACC_SRC" "$ACC_DST"
chown -R root:wheel "$ACC_DST"
chmod -R 755 "$ACC_DST"

echo "=== [2/2] 重建 Auxiliary Kernel Collection (AuxKC via kmutil create -n aux) ==="
KERNEL=/System/Library/Kernels/kernel
BOOTKC=/System/Library/KernelCollections/BootKernelExtensions.kc
SYSKC=/System/Library/KernelCollections/SystemKernelExtensions.kc
TARGET=/Library/KernelCollections/AuxiliaryKernelExtensions.kc
TMPKC="/tmp/AuxKC-LsAccel-${ACC_VER}-${STAMP}.kc"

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

if [ "$GOT_ACC" != "$ACC_VER" ] || [ -z "$GOT_DRM" ] || [ -z "$GOT_GOP" ]; then
    echo "!!! 校验失败：DRM=${GOT_DRM} ACC=${GOT_ACC}(exp ${ACC_VER}) GOP=${GOT_GOP}；系统 AuxKC 未改动" >&2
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
echo "=== LsAccel ${ACC_VER} 安装完成！ ==="
echo "  LsAccel UUID : ${ACC_UUID}"
echo "  LsDRM        : ${GOT_DRM}（未改动）"
echo "  LsGopFB      : ${GOT_GOP}（未改动）"
echo ""
echo "下一步（必须冷启动）："
echo "  1. 关机 -> 拔掉主机 AC 电源 30 秒 -> 重新开机；"
echo "  2. 开机后核对："
echo "     kmutil showloaded --list-only | grep -E 'LsDRM|LsAccel|LsGopFB'"
echo "     sysctl debug.lsaccel_log_dropped debug.lsdrm_reset_count"

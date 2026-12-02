#!/bin/bash
#
# LsDRM 1.2.0（Stage 4A：每进程独立 procid 1..13 硬件 VM + PT 页表页回收 + 无锁 LS_GF_SYNC_WAIT）安装脚本
#
# 依据:
#   1. Linux KMD lisuan_procid.h:13 (GFGPU_NUM_PROCID=14, procid=0 为 KMD, procid=1..13 分配给用户进程)
#      及 lisuan_procid.c:18-88 (按进程隔离 VMID/procid 与退出回收)。
#   2. 已逐字节验证的硬件原语 ls_hw_primitives.c:332-508 (cmds.dis / tlb_inv.dis:0x00f0)：
#      job_run_begin/end 按 procid 切换上下文，ls_gf_get_tlb_inv_cmd 随 cur_vm_L0_dirty=1 在 Ring0
#      为该 procid 装载独立 pt_l0_vram_off 并失效该 procid TLB，无需新增 MMIO 写。
#   3. lsdrm.cpp:424-440 审计：LS_GF_SYNC_WAIT 在 gLock 内查询 BAR0 vram_off 后立即解锁轮询
#      （前 1 ms IODelay(50)，之后 IOSleep(1)），防止后台 App 等 Fence 时阻塞 WindowServer。
#   4. 离线回归 ./test_render_core_offline（含 CHECK D 多进程同 VA 隔离与页表回收复用）0 failures PASS。
#
# 风险等级：[低风险/可控] 零新增 MMIO 写，仅复用已验证 Ring0 procid 包与无锁等待。
# 回退开关：-lsdrmoff / lsdrm_ro=1 / lsdrm_nomhb=1
#
# 需要 root：sudo bash ~/WorkBuddy/2026-11-05-06-55-24/ls-drm/install-lsdrm-1.2.0.sh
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
echo "下一步：关机拔 AC 30 秒，显示器插 Lisuan 7G100 冷启动验收！"

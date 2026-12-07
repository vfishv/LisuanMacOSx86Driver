#!/bin/bash
#
# Vector 1 DPE 硬件 VSync / HPD 中断开机默认启用安装脚本
# 版本组合：LsDRM 1.3.40 + LsGopFB 1.2.19（搭配现有 LsAccel 1.1.14 + LsAudio 1.0.2）
#
# 改动摘要（基于 1.3.39 + 1.2.18 双屏实机全绿验收结果，将三项默认开关升为 1，零新硬件寄存器改动）：
#   1. LsDRM 1.3.40 (ls-drm/lsdrm.cpp + ls-drm/Info.plist)：
#      - gIrqDpeEnabled（debug.lsdrm_irq_dpe_en）开机默认由 0 升为 1（首次渲染 arm MSI 时自动启用 0xad20/0xad24
#        8 个 VSync+HPD 位与 Vector 1 DPE 0x40）；
#      - 新增 boot-arg 急停开关 -lsnodpeirq（连同既有 -lsnomiscirq / -lsnoirq 锁关 DPE）；
#      - sysctl 104/104 严格对称，NEW_EXT_SYMS=0 (393/393)，0 编译警告。
#   2. LsGopFB 1.2.19 (ls-gopfb/lsgopfb.cpp + ls-gopfb/Info.plist)：
#      - gLsGopHwVsync（debug.lsgopfb_hw_vsync）与 gLsGopHwHpd（debug.lsgopfb_hw_hpd）开机默认由 0 升为 1；
#      - 同步响应 -lsnodpeirq / -lsnomiscirq / -lsnoirq / -lsnohwvsync / -lsnohwhpd 急停参数；
#      - 保留 Rback_Vcounter 锁相 vblFire() 作为 max(2.5 帧, 50 ms) 自动看门狗兜底；
#      - sysctl 38/38 严格对称，NEW_EXT_SYMS=0 (414/414)。
#
# 依据:
#   1. Linux 驱动源码（disp_reg.h:37、INTR_register.h:42-382、disp_intr.c:95-194、gf_irq.c:351-360,416-450）；
#   2. 真机 1.3.39 + 1.2.18 双屏冷启验收数据（60+120 Hz 精确 181/362 次/3 s、hw_vbl_cnt +541、
#      旧 vbl_locks +0、fallbacks=0、--ws-preflight 9/9 @ 917.3 FPS、394,436 Phb + 10,151 DPE
#      双向量并发 0 伪中断/0 风暴/reset_count=0/mhb_pf=0/mhb_cl_ill=0）；
#   3. 离线门禁：verify_hw_primitives 69/69 PASS、test_render_core_offline CHECK A~W 0 failures、
#      NEW_EXT_SYMS=0、sysctl 104/104 与 38/38 对称、plutil -lint OK。
#
# 风险等级：[低风险] 仅将已实机验通的三项开关默认值升为 1，带 Vector 1 双熔断 + 2.5 帧看门狗自动兜底。
# 回退：
#   - 免重启瞬切：/usr/bin/sudo /usr/sbin/sysctl -w debug.lsgopfb_hw_vsync=0 debug.lsgopfb_hw_hpd=0 debug.lsdrm_irq_dpe_en=0
#   - 开机级急停：OpenCore boot-args 加 -lsnodpeirq（或 -lsnomiscirq / -lsnoirq）；
#   - 文件回退：从 /Library/KernelCollections/LsKexts-bak-<STAMP> 还原旧版 kext 与 AuxKC 后冷启。
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
DRM_SRC="$ROOT/ls-drm/build/LsDRM.kext"
GOP_SRC="$ROOT/ls-gopfb/build/LsGopFB.kext"

DRM_DST="/Library/Extensions/LsDRM.kext"
GOP_DST="/Library/Extensions/LsGopFB.kext"

for src in "$DRM_SRC" "$GOP_SRC"; do
    if [ ! -e "$src" ]; then
        echo "找不到构建产物：$src" >&2
        exit 1
    fi
done
if [ "$(/usr/bin/id -u)" != "0" ]; then
    echo "需要 root：/usr/bin/sudo /bin/bash $0" >&2
    exit 1
fi

DRM_VER=$(/usr/libexec/PlistBuddy -c "Print :CFBundleVersion" "$DRM_SRC/Contents/Info.plist")
GOP_VER=$(/usr/libexec/PlistBuddy -c "Print :CFBundleVersion" "$GOP_SRC/Contents/Info.plist")

DRM_UUID=$(/usr/bin/dwarfdump --uuid "$DRM_SRC/Contents/MacOS/LsDRM"   2>/dev/null | /usr/bin/awk '{print $2}')
GOP_UUID=$(/usr/bin/dwarfdump --uuid "$GOP_SRC/Contents/MacOS/LsGopFB" 2>/dev/null | /usr/bin/awk '{print $2}')

if [ "$DRM_VER" != "1.3.40" ] || [ "$GOP_VER" != "1.2.19" ]; then
    echo "!!! 版本不匹配：DRM=${DRM_VER}(exp 1.3.40) GOP=${GOP_VER}(exp 1.2.19)" >&2
    exit 1
fi

STAMP=$(/bin/date +%Y%m%d-%H%M%S)
BAK_DIR="/Library/KernelCollections/LsKexts-bak-${STAMP}"
/bin/mkdir -p "$BAK_DIR"
[ -d "$DRM_DST" ] && /bin/cp -Rp "$DRM_DST" "$BAK_DIR/LsDRM.kext"
[ -d "$GOP_DST" ] && /bin/cp -Rp "$GOP_DST" "$BAK_DIR/LsGopFB.kext"
echo "旧版 kext 已备份：$BAK_DIR"

echo "=== [1/2] 安装 LsDRM ${DRM_VER} + LsGopFB ${GOP_VER} ==="
echo "  LsDRM   v${DRM_VER} (UUID=${DRM_UUID})"
echo "  LsGopFB v${GOP_VER} (UUID=${GOP_UUID})"

for pair in "$DRM_SRC:$DRM_DST" "$GOP_SRC:$GOP_DST"; do
    src="${pair%%:*}"
    dst="${pair##*:}"
    /bin/rm -rf "$dst"
    /bin/cp -R "$src" "$dst"
    /usr/sbin/chown -R root:wheel "$dst"
    /bin/chmod -R 755 "$dst"
done

echo "=== [2/2] 重建 Auxiliary Kernel Collection (AuxKC via kmutil create -n aux) ==="
KERNEL=/System/Library/Kernels/kernel
BOOTKC=/System/Library/KernelCollections/BootKernelExtensions.kc
SYSKC=/System/Library/KernelCollections/SystemKernelExtensions.kc
TARGET=/Library/KernelCollections/AuxiliaryKernelExtensions.kc
TMPKC="/tmp/AuxKC-LsDpeOn-${DRM_VER}-${STAMP}.kc"

/bin/rm -f "$TMPKC"
/usr/bin/kmutil create -n aux --no-variant-extension -z --force \
    -k "$KERNEL" -B "$BOOTKC" -S "$SYSKC" \
    -r /Library/Extensions -A "$TMPKC"

INSPECT=$(/usr/bin/kmutil inspect -A "$TMPKC" --no-variant-extension 2>/dev/null \
    | /usr/bin/awk -F'\t' 'NF>=3 && $1 ~ /^[a-zA-Z0-9]/ { printf "%-40s %-10s %s\n", $1, $2, $3 }')
echo "$INSPECT"

GOT_DRM=$(echo "$INSPECT" | /usr/bin/awk '$1=="com.lisuan.driver.LsDRM" {print $2}')
GOT_GOP=$(echo "$INSPECT" | /usr/bin/awk '$1=="com.lisuan.LsGopFB" {print $2}')

if [ "$GOT_DRM" != "$DRM_VER" ] || [ "$GOT_GOP" != "$GOP_VER" ]; then
    echo "!!! 校验失败：DRM=${GOT_DRM} GOP=${GOT_GOP}；系统 AuxKC 未改动" >&2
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
echo "✅ 安装完成（Vector 1 DPE 硬件 VSync + HPD 开机默认启用）："
echo "   LsDRM   ${DRM_VER} (UUID=${DRM_UUID})"
echo "   LsGopFB ${GOP_VER} (UUID=${GOP_UUID})"
echo ""
echo "⚠️  请执行冷启动：关机 → 拔掉主机 AC 电源 30 秒 → 重新开机。"
echo ""
echo "开机后一行验收（无需手动 sysctl -w）："
echo "  /usr/bin/kmutil showloaded --list-only | /usr/bin/grep -E 'LsDRM|LsAccel|LsGopFB|LsAudio'"
echo "  /usr/sbin/sysctl debug.lsdrm_irq_dpe_en debug.lsdrm_irq_dpe_sink debug.lsdrm_irq_dpe_detail debug.lsgopfb_dpe_bound debug.lsgopfb_hw_vsync debug.lsgopfb_hw_hpd debug.lsgopfb_hw_vbl_cnt debug.lsgopfb_vbl_fallbacks debug.lsdrm_irq_misc_spurious debug.lsdrm_irq_misc_storm debug.lsdrm_reset_count"

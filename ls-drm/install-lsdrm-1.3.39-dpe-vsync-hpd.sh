#!/bin/bash
#
# Vector 1 DPE 硬件 VSync / HPD 中断接入 LsGopFB 安装脚本
# 版本组合：LsDRM 1.3.39 + LsGopFB 1.2.18（搭配现有 LsAccel 1.1.14 + LsAudio 1.0.2）
#
# 改动摘要（开机默认关闭 DPE/HW-VSync/HW-HPD，零风险进桌面，支持免重启两段在线热切验收）：
#   1. LsDRM 1.3.39 (ls-drm/ls_hw_primitives.{h,c} + ls-drm/lsdrm.cpp + ls-drm/ls_drm_blit_abi.h)：
#      - 新增 DPE 硬件中断原语 ls_gf_dpe_set_intr_enable() 与 ls_gf_dpe_decode_vsync_hpd()：
#        仅 RMW 操作 Register_Intr_Mmio_0 (0xad20) 与 Mmio_1 (0xad24) 的 8 个目标位
#        (Vsynca..d = 0x000000f0 | Dpa..d_Hpd = 0x00111100 = 0x001111f0)，
#        严格不碰 Register_Intr_Mmio_2 (0xad28 MCU 掩码)、Int_Codec1 (LsAudio 独立 MSI) 与 Ephy/LT/Sgnt；
#        开启时按 2-vector 模式清 Register_Intr_Mmio_5[0] (En_Multi_Msi=0) 并 W1C 清 0xad2c；
#      - Vector 1 硬中断过滤器 miscInterruptFilter() 仅做 0xad2c W1C 读清 + 逐 Pipe/Port 原子计数 +
#        原子掩码合并（绝不持 IOLock、绝不直接回调 LsGopFB），唤醒 IOWorkLoop 后由 miscInterruptOccurred()
#        在不持有 gLock 状态下经 IOKit callPlatformFunction("LsGopFBDpeIrq") 通知已注册的 LsGopFB Head 0；
#      - 新增跨 kext 解耦注册 ABI "LsDRMRegisterDpeSink"（持有/释放 IOService 引用计数，零裸函数指针）；
#      - 新增 RO sysctl：debug.lsdrm_irq_dpe_vsync、debug.lsdrm_irq_dpe_hpd、debug.lsdrm_irq_dpe_sink、
#        debug.lsdrm_irq_dpe_detail；debug.lsdrm_irq_dpe_en 默认 0（支持在线热切与 -lsdpeirq 启动启用）；
#      - 风暴熔断与 disarm/stop 时同步关闭 0xad20/0xad24 对应位并保留 Vector 0 3D 围栏中断不受影响；
#      - sysctl 104/104 严格对称，NEW_EXT_SYMS=0 (393/393)，0 编译警告。
#   2. LsGopFB 1.2.18 (ls-gopfb/lsgopfb.cpp)：
#      - Head 0 启动及首次 HPD tick 自动查找 LsDRMDevice 并注册 "LsDRMRegisterDpeSink"，stop() 优先注销；
#      - 收到 "LsGopFBDpeIrq" 后：vsyncMask 在 debug.lsgopfb_hw_vsync=1 时向对应在线 Head 递送 VBL 并刷新时间戳，
#        hpdMask 在 debug.lsgopfb_hw_hpd=1 时立即唤醒既有 hpdPollFire 线程（不在 LsDRM WorkLoop 上做 DP AUX）；
#      - 保留既有 Rback_Vcounter 锁相 vblFire() 作为自动看门狗：硬件 VSync 活跃时静默跳过避免双发，
#        一旦超过 max(2.5 帧, 50 ms) 无硬件 VSync（如 DPMS/modeset/熔断/关开关）自动无缝切回软件锁相 VBL；
#      - 新增 RW sysctl debug.lsgopfb_hw_vsync / debug.lsgopfb_hw_hpd（默认 0），RO sysctl
#        debug.lsgopfb_dpe_bound / debug.lsgopfb_hw_vbl_cnt / debug.lsgopfb_hw_hpd_cnt / debug.lsgopfb_vbl_fallbacks；
#      - sysctl 38/38 严格对称，NEW_EXT_SYMS=0 (414/414)。
#
# 依据:
#   1. Linux 驱动源码（lisuangpu-dkms-262.2.0.56 / driver-analysis/patched-src）：
#      - display/register/disp_reg.h:37 (INTR_OFFSET = 0xad20)
#      - display/register/INTR_register.h:42-382 (Reg_Intr_Mmio_0..5 位定义)
#      - display/intr/disp_intr.c:95-194 (disp_intr_enable 写 0xad20+0xad24 不碰 0xad28；W1C 0xad2c；En_Multi_Msi 0xad34)
#      - gf_irq.c:351-360,416-450 (2-vector MSI 下 En_Multi_Msi=0 合并 VSync 至 Vector 1 DPE 0x40 与 HPD/VSync 分发)
#   2. 离线门禁：
#      - verify_hw_primitives：69/69 PASS（新增 0xad34/0xad2c/0xad20/0xad24 逐 MMIO 验证且断言 0xad28 零写入 + decode 验证）；
#      - test_render_core_offline：CHECK A-W 0 failures；
#      - KPI 外部符号审计：LsDRM NEW_EXT_SYMS=0 (393/393)、LsGopFB NEW_EXT_SYMS=0 (414/414)；
#      - sysctl 对称性：LsDRM 104/104、LsGopFB 38/38；plutil -lint OK。
#
# 风险等级：[低风险] 默认全关（debug.lsdrm_irq_dpe_en=0, debug.lsgopfb_hw_vsync=0, debug.lsgopfb_hw_hpd=0），
#   开机零额外硬件写；在线开启后带 Vector 1 双熔断 + LsGopFB 2.5 帧自动看门狗回退软件 VBL。
# 回退：
#   - 免重启瞬切：/usr/bin/sudo /usr/sbin/sysctl -w debug.lsgopfb_hw_vsync=0 debug.lsgopfb_hw_hpd=0 debug.lsdrm_irq_dpe_en=0
#   - 开机级急停：OpenCore boot-args 加 -lsnomiscirq（或 -lsnoirq）；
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

if [ "$DRM_VER" != "1.3.39" ] || [ "$GOP_VER" != "1.2.18" ]; then
    echo "!!! 版本不匹配：DRM=${DRM_VER}(exp 1.3.39) GOP=${GOP_VER}(exp 1.2.18)" >&2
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
TMPKC="/tmp/AuxKC-LsDpe-${DRM_VER}-${STAMP}.kc"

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
echo "✅ 安装完成（默认安全关闭，开机后免重启分阶段验收）："
echo "   LsDRM   ${DRM_VER} (UUID=${DRM_UUID})"
echo "   LsGopFB ${GOP_VER} (UUID=${GOP_UUID})"
echo ""
echo "⚠️  请执行冷启动：关机 → 拔掉主机 AC 电源 30 秒 → 重新开机。"
echo ""
echo "开机后两段验收命令："
echo "  # 0. 核对版本与绑定状态："
echo "  /usr/bin/kmutil showloaded --list-only | /usr/bin/grep -E 'LsDRM|LsAccel|LsGopFB|LsAudio'"
echo "  /usr/sbin/sysctl debug.lsdrm_irq_dpe_en debug.lsdrm_irq_dpe_sink debug.lsgopfb_dpe_bound debug.lsgopfb_hw_vsync debug.lsgopfb_hw_hpd"
echo ""
echo "  # 阶段 A（仅开硬件 DPE 中断计数探针，不切管）："
echo "  /usr/bin/sudo /usr/sbin/sysctl -w debug.lsdrm_irq_dpe_en=1"
echo "  /bin/sleep 3 && /usr/sbin/sysctl debug.lsdrm_irq_dpe debug.lsdrm_irq_dpe_vsync debug.lsdrm_irq_dpe_hpd debug.lsdrm_irq_dpe_detail debug.lsdrm_irq_misc_spurious debug.lsdrm_irq_misc_storm"
echo ""
echo "  # 阶段 B（确认频率准确且 0 伪中断/0 风暴后，热切 LsGopFB 硬件 VSync + HPD）："
echo "  /usr/bin/sudo /usr/sbin/sysctl -w debug.lsgopfb_hw_vsync=1 debug.lsgopfb_hw_hpd=1"
echo "  /bin/sleep 3 && /usr/sbin/sysctl debug.lsgopfb_hw_vbl_cnt debug.lsgopfb_hw_hpd_cnt debug.lsgopfb_vbl_fallbacks debug.lsgopfb_vbl_locks"
echo ""
echo "  # 一键免重启回退："
echo "  /usr/bin/sudo /usr/sbin/sysctl -w debug.lsgopfb_hw_vsync=0 debug.lsgopfb_hw_hpd=0 debug.lsdrm_irq_dpe_en=0"

#!/bin/bash
#
# LsDRM 1.3.28 安装脚本（7G100 MCU Boost Lock `debug.lsdrm_boost` + 软复位肇事 VM 封禁隔离）：
#
#   本版在 1.3.26（64 KiB 显存大页 MEM_TYPE_64KB + hw_limit=4 + 80 MiB 底部 CF/CL 压缩池 +
#   Ring1 GCE 独立拷贝环）基础上完成 2 项正交且经反汇编/离线端到端验证的升级（零探索项，均带热开关与启动急停）：
#     1. 7G100 MCU Mailbox Boost Lock（开机默认关闭 `debug.lsdrm_boost=0`，零启动行为改变）：
#        - 新增 `ls_gf_set_boost_lock(mmio, enable)`，向 BAR2 MCU Mailbox 写精确 4 次 MMIO：
#          `0x22e000 = 0x000C0100`（cmd=0x00, sub=0x01, len=12 B）、`0x22e004 = 0xFF`、
#          `0x22e008 = enable ? 3 : 0`、`0x22e080 = 0x1`（wait_flag=0）；
#        - `gMailboxLock` 保护 + `IOSleep(10)`；支持 boot-arg `lsboost=1` / `-lsboostoff`；
#        - GPU soft-reset 与 S3 唤醒后自动重下发；`LisuanMonitor` 同步展示 `[Boost=ON/OFF]` 与 `7G100⚡`。
#     2. GPU 软复位「肇事进程（VM）封禁隔离」（默认开启 `debug.lsdrm_ban_enable=1`，`threshold=1`）：
#        - 仅在自动 GPU hang 软复位前（S3 唤醒与手动 `debug.lsdrm_gpu_reset=1` 绝不误封），按 Ring0 FIFO
#          顺序定位 `job_q[]` / `gfx_flight[]` 中最老一条未完成作业（`fence > hw_fence`）的所属 VM；
#        - `WindowServer` 与内核 blit VM（`LS_BLIT_OWNER_ID`）硬豁免，永不封禁；
#        - 非 WindowServer 肇事 VM 的 `hang_count >= ban_threshold` 时置 `vm->banned = 1`；
#          其后续 `LS_GF_CS`、`LS_GF_SYNC_SIGNAL`、`LS_GF_SYNC_WAIT`、`LS_DRM_IOCTL_SYNCOBJ_WAIT`
#          与 VPU VCMD 提交在入环前直接返回 `-EIO`（不触碰 Ring0 硬件）；
#        - `drmSyncobjWait` 返回 `errno=EIO` 触发 `libvulkan_gf.so` 返回 `VK_ERROR_UNKNOWN (-13)`，
#          进而令 `NVMTLDriver` 立即仅在该肇事进程内熔断 `g_state = -1`，彻底阻止连环挂死拖垮桌面；
#        - 资源释放（`GEM_CLOSE` / `release_owner`）正常放行，关闭/重启应用即获全新健康 VM；
#        - 同步加入并发复位去重（`expectedReset`），避免同一场 hang 被多超时线程连续复位 2 次；
#        - 新增 sysctl：`debug.lsdrm_ban_enable`（RW 0/1，`-lsnoban` 锁关）、`debug.lsdrm_ban_threshold`（RW 1..16）、
#          `debug.lsdrm_banned_vms`（RO）、`debug.lsdrm_banned_rejects`（RO）、`debug.lsdrm_last_guilty`（RO 字符串）。
#
# 依据:
#   1. Windows 官方驱动 `LSGKMD.sys`（30.0.2260.896）x86-64 反汇编：
#      - `fsgk_send_mail_box_req` @ `0x14000faec..0x14000fc1a`
#      - Escape `cmd 0x300 / sub=1` @ `0x140027081..0x1400270cb`
#      - 初始化/恢复路径 @ `0x140014e52..0x140014ee8`
#   2. `libvulkan_gf.so` 反汇编与错误传播链验证：
#      - `os_submit_commands` @ `0x1aaf10..0x1ab035`：丢弃 `LS_GF_CS` 返回值固定返回 0；
#      - `vk_drm_syncobj_wait_many` @ `0x140635..0x140698`：`drmSyncobjWait` 返回 `errno != 0x3e (ETIME)`（如 `EIO=5`）
#        时立即返回 `VK_ERROR_UNKNOWN (-13)`；
#      - `ls-vk-bridge/drm_backend.c:917-927` 与 `ls-metal-plugin/src/nvmtl_vk.c:8765-8786`：收到 `-13` 立即熔断 `g_state=-1`。
#   3. 离线全量回归门禁通过：
#      - `ls-drm/verify_hw_primitives`：42 PASSED, 0 FAILED（含 `ls_gf_set_boost_lock` ON/OFF 4 次 MMIO 逐字节一致）；
#      - `ls-drm/test_render_core_offline`：CHECK A~R 全部 PASS（0 failures；`CHECK R` 在真实 `libvulkan_gf.so`
#        上实测验证肇事 VM 封禁、WindowServer 豁免、S3/手动复位零误封、threshold=2、热关解封与 `vkWaitForFences -> -13`）；
#      - `ls-drm/build.sh`：`-Wall -Werror` 零告警。
#
# 风险等级：[低风险] 正常无 hang 时零开销、Boost 默认关闭（0）、WindowServer 硬豁免。
# 回退：在线关闭 Boost `sudo sysctl -w debug.lsdrm_boost=0`；
#       在线关闭封禁并立即解封所有 VM `sudo sysctl -w debug.lsdrm_ban_enable=0`；
#       OpenCore boot-arg `-lsboostoff` / `-lsnoban`；
#       或恢复 `/Library/KernelCollections/LsKexts-bak-*` 与 `AuxiliaryKernelExtensions.kc.bak-*` 并冷启动（拔 AC 30 秒）。
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
DRM_SRC="$ROOT/ls-drm/build/LsDRM.kext"
DRM_DST="/Library/Extensions/LsDRM.kext"

if [ ! -e "$DRM_SRC" ]; then
    echo "找不到构建产物：$DRM_SRC（请先运行 bash ls-drm/build.sh）" >&2
    exit 1
fi
if [ "$(/usr/bin/id -u)" != "0" ]; then
    echo "需要 root：sudo bash $0" >&2
    exit 1
fi

DRM_VER=$(/usr/libexec/PlistBuddy -c "Print :CFBundleVersion" "$DRM_SRC/Contents/Info.plist")
DRM_UUID=$(dwarfdump --uuid "$DRM_SRC/Contents/MacOS/LsDRM" 2>/dev/null | awk '{print $2}')
STAMP=$(date +%Y%m%d-%H%M%S)

if [ "$DRM_VER" != "1.3.28" ]; then
    echo "!!! 版本不匹配：期望 LsDRM=1.3.28，实际 ${DRM_VER}" >&2
    exit 1
fi

BAK_DIR="/Library/KernelCollections/LsKexts-bak-${STAMP}"
mkdir -p "$BAK_DIR"
[ -d "$DRM_DST" ] && cp -Rp "$DRM_DST" "$BAK_DIR/LsDRM.kext"
echo "旧 kext 已备份：$BAK_DIR"

echo "=== [1/2] 安装 LsDRM v${DRM_VER} (UUID=${DRM_UUID}) ==="
rm -rf "$DRM_DST"
cp -R "$DRM_SRC" "$DRM_DST"
chown -R root:wheel "$DRM_DST"
chmod -R 755 "$DRM_DST"

echo "=== [2/2] 重建 Auxiliary Kernel Collection (AuxKC via kmutil create -n aux) ==="
KERNEL=/System/Library/Kernels/kernel
BOOTKC=/System/Library/KernelCollections/BootKernelExtensions.kc
SYSKC=/System/Library/KernelCollections/SystemKernelExtensions.kc
TARGET=/Library/KernelCollections/AuxiliaryKernelExtensions.kc
TMPKC="/tmp/AuxKC-LsDRM-${DRM_VER}-${STAMP}.kc"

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

if [ "$GOT_DRM" != "$DRM_VER" ] || [ -z "$GOT_ACC" ] || [ -z "$GOT_GOP" ]; then
    echo "!!! 校验失败：DRM=${GOT_DRM}(exp ${DRM_VER}) ACC=${GOT_ACC} GOP=${GOT_GOP}；系统 AuxKC 未改动" >&2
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
echo "✅ LsDRM ${DRM_VER} (${DRM_UUID}) 已安装完成！（LsAccel=${GOT_ACC}, LsGopFB=${GOT_GOP} 保持不变）"
echo "⚠️  请执行冷启动：关机 → 拔掉 AC 电源等待 30 秒 → 重新开机。"
echo ""
echo "开机后验收步骤（开机默认 debug.lsdrm_boost=0、debug.lsdrm_ban_enable=1）："
echo "  1) 核对版本与 UUID（期望 LsDRM 1.3.28 [${DRM_UUID}]）："
echo "     kmutil showloaded --list-only | grep -E 'LsDRM|LsAccel|LsGopFB'"
echo "  2) 核对封禁与 Boost 默认状态："
echo "     sysctl debug.lsdrm_boost debug.lsdrm_ban_enable debug.lsdrm_ban_threshold debug.lsdrm_banned_vms debug.lsdrm_banned_rejects debug.lsdrm_last_guilty debug.lsdrm_reset_count"
echo "  3) 验证 Boost Lock 升频与回落："
echo "     \"$ROOT/ls-gpu-monitor/build/LisuanMonitor.app/Contents/MacOS/LisuanMonitor\" --once"
echo "     sudo sysctl -w debug.lsdrm_boost=1 && \"$ROOT/ls-gpu-monitor/build/LisuanMonitor.app/Contents/MacOS/LisuanMonitor\" --once"
echo "     sudo sysctl -w debug.lsdrm_boost=0 && \"$ROOT/ls-gpu-monitor/build/LisuanMonitor.app/Contents/MacOS/LisuanMonitor\" --once"
echo "  4) 运行 Metal 3 合成回归测试："
echo "     \"$ROOT/ls-metal-plugin/stage2_metal_test\" --ws-preflight"

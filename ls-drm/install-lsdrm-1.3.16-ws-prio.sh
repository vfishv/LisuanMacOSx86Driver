#!/bin/bash
#
# LsDRM 1.3.16 安装脚本：
# WindowServer 高优门禁 + Ring0 hw_submission_limit=2 + 多进程防独占公平调度
# （0 新增硬件 MMIO 写入，不改动 userspace libvulkan_lisuan.dylib）
#
#   - LsDRM 1.3.16 (ls-drm/ls_render_core.{h,c}, ls-drm/lsdrm.cpp, ls-drm/Info.plist):
#     1. WindowServer / 扫描输出 Blit / Pageoff 高优直通与让路门禁：
#        - WindowServer GFX 提交（`ws_owner_id`）、内核 `LsDRMBlitSurface` / `LsDRMPageoffSurface`
#          以及 20 B `LS_GF_SYNC_SIGNAL` 完全绕过限流，绝不排队；
#        - WindowServer 进入 `LS_GF_CS` 或触发 `LsDRMBlitSurface` / `LsDRMPageoffSurface` 提交前
#          立即置位原子计数 `gHighPrioWaiters`（入环即释放，绝不在 GPU 等 fence 期间持有），
#          普通进程见 `gHighPrioWaiters > 0` 立即返回 `-EAGAIN` 并在 `gLock` 外退避 100 us 让出 Ring0。
#     2. Ring0 在途上限 `hw_submission_limit = 2` + 多进程防独占（anti-hogging）：
#        - 跟踪最近 16 条 GFX 提交在途 fence（`gfx_flight[16]`）与 250 ms 窗口内活跃进程（`sched_recent_owner[2]`）；
#        - 单进程独享时允许 2 个 GFX 在途槽（双缓冲不降速）；
#        - 存在其他活跃进程或 WindowServer（250 ms 内有提交）时，单个普通进程最多占 `limit/2`（默认 1）槽，
#          杜绝重型 WebGL/3D 应用（如 Chrome Saltline）向 FIFO Ring0 堆叠多个 30–60 ms 重绘阻塞桌面与 IDE；
#        - 超限时返回 `-EAGAIN` + 最早在途 fence，由 `lsdrm_backpressure_wait_unlocked` 在 `gLock` 外无锁等待。
#     3. 零重启热调优 / 秒级 A/B 回退与可观测性：
#        - 新增可写 sysctl：`debug.lsdrm_sched_prio`（1=启用/0=一键关闭，默认 1）、
#          `debug.lsdrm_hw_limit`（0..16，默认 2，0=关闭深度上限）；
#        - 新增只读观测计数器：`debug.lsdrm_sched_throttles`、`debug.lsdrm_sched_ws_yields`；
#        - `syncobj` `WAIT_SUBMIT > 5s` 单次诊断日志（不改变等待行为）。
#
# 依据:
#   1. Linux KMD 源码 (lisuangpu-dkms-262.2.0.56):
#      - lisuan_ring.c:110 (`lisuan_sched_init(sched, &gfx_sched_ops, 2, 2, ...)`，官方 GFX `hw_submission_limit = 2`)
#      - lisuan_sched_main.c:608-611 (`lisuan_sched_ready`: `atomic_read(&sched->hw_rq_count) < sched->hw_submission_limit`)
#      - lisuan_sched_main.c:84-118,632-648 (高优先级 runqueue 抢占普通队列 + 同优先级实体轮转防独占)
#   2. 实机采样与性能遥测证据 (2026-12-04 21:24, LsDRM 1.3.15 + Chrome Saltline 100% GPU):
#      - `debug.lsdrm_sensors`: `gpc=1809 MHz / cgm=1836 MHz / mhb=904 MHz / 101 W / 44-53 C`（GPU 满频无降频），
#        CPU 空闲 `92.5%`，`reset_count=0`，`syncobj_timeouts=0`（76 万次提交 / 37 万次 syncobj 等待零错误）；
#      - `LsVkProcSubmitter` 1 秒增量：Chrome GPU (`pid 649`) 占 `680.7 ms/s`、Antigravity GPU (`pid 3693`)
#        占 `165.8 ms/s`、WindowServer (`pid 177`) 占 `104.9 ms/s`；
#      - `sample 3693`（Antigravity GPU）：455/616 ms 阻塞在 `b_drmSyncobjWait` 等待单 FIFO Ring0 内排队的 Chrome 重绘。
#   3. 离线全量回归测试通过:
#      - `ls-drm/verify_hw_primitives`: 30 PASSED, 0 FAILED（与官方 `gf_hw_misc.o`/`gf_hw_cmds.o` 逐字节一致）；
#      - `ls-drm/test_render_core_offline`: CHECK A~K 全部 PASS（0 failures），含新增 `CHECK K`
#        （单进程 `hw_limit=2`、多进程防独占、WindowServer 绕过上限、`high_waiters` 让路与 `SYNC_SIGNAL` 豁免、热开关关闭）。
#
# 风险等级：[低风险] 0 新增硬件寄存器写入；不改动用户态 `libvulkan_lisuan.dylib`；
#           支持热开关 `sudo sysctl -w debug.lsdrm_sched_prio=0` 零重启秒级回退至 1.3.15 调度行为。
# 回退：热开关 `sudo sysctl -w debug.lsdrm_sched_prio=0`；或恢复自动备份的 AuxKC 并冷启动。
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
DRM_SRC="$ROOT/ls-drm/build/LsDRM.kext"
DRM_DST="/Library/Extensions/LsDRM.kext"

if [ ! -e "$DRM_SRC" ]; then
    echo "找不到构建产物：$DRM_SRC" >&2
    exit 1
fi
if [ "$(/usr/bin/id -u)" != "0" ]; then
    echo "需要 root：sudo bash $0" >&2
    exit 1
fi

DRM_VER=$(/usr/libexec/PlistBuddy -c "Print :CFBundleVersion" "$DRM_SRC/Contents/Info.plist")
DRM_UUID=$(dwarfdump --uuid "$DRM_SRC/Contents/MacOS/LsDRM" 2>/dev/null | awk '{print $2}')
STAMP=$(date +%Y%m%d-%H%M%S)

if [ "$DRM_VER" != "1.3.16" ]; then
    echo "!!! 版本不匹配：期望 1.3.16，实际 ${DRM_VER}" >&2
    exit 1
fi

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
echo "✅ LsDRM ${DRM_VER} (UUID=${DRM_UUID}) 已安装完成！（用户态 libvulkan_lisuan.dylib 无需改动）"
echo "⚠️  请执行冷启动：关机 → 拔掉 AC 电源等待 30 秒 → 重新开机。"
echo ""
echo "开机后核对："
echo "  1) 核对版本与 UUID（应见 com.lisuan.driver.LsDRM 1.3.16）："
echo "     kmutil showloaded --list-only | grep -E 'LsDRM|LsAccel|LsGopFB'"
echo "  2) 核对 1.3.16 调度参数与计数器（默认 sched_prio=1, hw_limit=2, reset_count=0）："
echo "     sysctl debug.lsdrm_sched_prio debug.lsdrm_hw_limit debug.lsdrm_sched_throttles debug.lsdrm_sched_ws_yields debug.lsdrm_syncobj_waits debug.lsdrm_syncobj_timeouts debug.lsdrm_reset_count"
echo "  3) 运行预检确认帧率与围栏无回退："
echo "     NVMTL_PERF_LOG=1 $ROOT/ls-metal-plugin/stage2_metal_test --ws-preflight"
echo "  4) 重负载下零重启即时 A/B 对比（或秒级回退）："
echo "     sudo sysctl -w debug.lsdrm_sched_prio=0   # 关闭新调度（退回 1.3.15 行为）"
echo "     sudo sysctl -w debug.lsdrm_sched_prio=1   # 开启新调度"
echo "     sudo sysctl -w debug.lsdrm_hw_limit=1     # 更激进低延迟（可选试验）"

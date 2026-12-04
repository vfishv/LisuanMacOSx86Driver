#!/bin/bash
#
# LsDRM 1.3.15 + libvulkan_lisuan.dylib 联合安装脚本：
# 修复高负载 WebGL/Metal 渲染触发死机重启与桌面卡顿的 4 项根因（无新增 MMIO 写路径）
#
#   - LsDRM 1.3.15 (ls-drm/ls_render_core.{h,c}, lsdrm.cpp, ls-vk-bridge/ls_drm_uapi.h):
#     A. Ring0 `mmio_head` (0x10004) 剩余空间与回绕保护（gf_ringbuffer.c:263-310）：
#        写包前读取 `ring0_mmio_head`，回绕需 `head <= tail && bytes < head`，线性推进需
#        `tail + bytes < head`，空间不足返回 `-EAGAIN` 并在 `gLock` 外无锁等待，杜绝套圈覆盖未执行命令。
#     B. `LS_GF_SYNC_SIGNAL` 监控围栏命令缓冲 `kcmd` 扩容至 64 KiB（2048 x 32 B 槽，lisuan_ring.c:72），
#        并维护逐槽 `kcmd_slot_fence[2048]` 回收检查，未退休槽不覆写、在 `gLock` 外无锁等待。
#     C. `vm_acquire_hw_procid()` 优先驱逐已空闲 LRU 槽（lisuan_procid.c:159-203）；全部 13 个硬件
#        `procid` 均在途时不再持 `gLock` 忙等 500 ms 且绝不强抢在途 `procid`，而是返回 `-EAGAIN` +
#        最早在途 fence，由 `lsdrm.cpp` 在 `gLock` 外无锁等待（超时 5 s 触发软复位）。
#     D. 完整实现真实 DRM `syncobj` 表（4096 槽 O(1) 哈希 + 进程退出自动清理 + 软复位全量退休），
#        接入 `LS_GF_CS` 的 `signal_objects` (+0x30..+0x47，含 `dma_count==0` 纯 fence 提交) 以及
#        `0xbf`/`0xc0`/`0xc3`/`0xc4`/`0xc5`/`0xca`/`0xcb`/`0xcc` 标准 ioctl；`WAIT`/`TIMELINE_WAIT`
#        全部在 `gLock` 外执行 deadline 感知的亚毫秒自适应等待，支持热开关 `debug.lsdrm_syncobj_wait=1/0`。
#   - libvulkan_lisuan.dylib (ls-vk-bridge/drm_backend.c, ls_drm_uapi.h):
#     1. 将 `drmSyncobjWait`/`TimelineWait`/`Reset`/`Signal`/`Query`/`TimelineSignal` 从空壳
#        `b_drmSyncobjZero` 替换为真实 ioctl，传入相对 `CLOCK_MONOTONIC` 超时（bit31 标记），
#        并将 Darwin `ETIMEDOUT(60)`/`ETIME(101)` 准确映射为 Linux `ETIME(62=0x3e)` 供 Mesa 判定 `VK_TIMEOUT`。
#     2. 遇到旧版 `LsDRM <= 1.3.14` 返回 `ENOTSUP` 时优雅回退返回 `0`，保证安装后、冷启前桌面不中断。
#
# 依据:
#   1. Linux KMD 源码 (lisuangpu-dkms-262.2.0.56):
#      - gf_ringbuffer.c:263-310 (`gf_get_rb_space` 读 `mmio_head` 与 `>=` 回绕条件)
#      - lisuan_ring.c:72 & lisuan_sync.c:248-291 (`kcommand` 缓冲与已分配节点回收)
#      - lisuan_procid.c:159-203 (`lisuan_procid_grab_idle` 仅抢占空闲 procid，全忙退避)
#      - include/lisuan_drm.h:186-219 (`lisuan_submit_cmd_info` `signal_objects` +0x30 / `wait_objects` +0x48)
#      - lisuan_context.c:124-228 & lisuan_sync.c:558-616 (`LS_GF_CS` 绑定二进制/时间线 `signal_objects`)
#   2. Linux Vulkan ICD 反汇编 (/Library/GPUBundles/nvmtl/linux/libvulkan_gf.so):
#      - `vk_drm_syncobj_wait_many` (0x1404d0..0x1407d0, 0x14066d `cmpl $0x3e, (%rax)` 检查 Linux `ETIME=62`)
#      - `sync_has_sync_file` (0x140400..0x140496, 0x14046c `cmpl $0x3e, (%rax)`)
#      - `vk_drm_syncobj_get_type` (0x140bb0..0x140d50, 依赖 `DRM_SYNCOBJ_CREATE_SIGNALED`)
#      - `os_time_get_nano` (0x155530 `clock_gettime(CLOCK_MONOTONIC)`)
#      - `cmd_queue_icdlinux_c::os_submit_commands` (0x1aaf10..0x1ab160 实证 `signal_objects` 在 `+0x30`)
#   3. 实机采样与日志证据 (2026-12-04):
#      - `NVMTL_PERF_LOG=1 stage2_metal_test --ws-preflight`: `pvkWaitForFences` 仅耗时 2.3~9.4 us（空壳），
#        41/42 次提交落入 `nvmtl_keep_verdict -> usleep(50)`（最长 6.17 ms）；
#      - Saltline 运行期 `sample 6624`（Chrome GPU 进程）：583/600 ms 阻塞在 `nvmtl_keep_verdict -> usleep(50)`。
#   4. 离线全量回归测试通过:
#      - `ls-drm/verify_hw_primitives`: 30 PASSED, 0 FAILED；
#      - `ls-drm/test_render_core_offline`: CHECK A~J（含新增 G/H/I/J 四项 A/B/C/D 专项回归）0 failures；
#      - `LS_VK_MOCK=1 ls-vk-bridge/test_icd_dlopen`: 实例/设备/计算管线通过。
#
# 风险等级：[低-中风险] 0 新增硬件寄存器写入；新增热开关 `sudo sysctl -w debug.lsdrm_syncobj_wait=0` 可秒级回退 syncobj 等待。
# 回退：热开关 `sudo sysctl -w debug.lsdrm_syncobj_wait=0`；或恢复自动备份的 AuxKC 与 `libvulkan_lisuan.dylib.bak-*` 并冷启动。
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
DRM_SRC="$ROOT/ls-drm/build/LsDRM.kext"
VK_SRC="$ROOT/ls-vk-bridge/libvulkan_lisuan.dylib"
DRM_DST="/Library/Extensions/LsDRM.kext"
VK_DST="/Library/GPUBundles/nvmtl/libvulkan_lisuan.dylib"

for p in "$DRM_SRC" "$VK_SRC"; do
    if [ ! -e "$p" ]; then
        echo "找不到构建产物：$p" >&2
        exit 1
    fi
done
if [ "$(/usr/bin/id -u)" != "0" ]; then
    echo "需要 root：sudo bash $0" >&2
    exit 1
fi

DRM_VER=$(/usr/libexec/PlistBuddy -c "Print :CFBundleVersion" "$DRM_SRC/Contents/Info.plist")
DRM_UUID=$(dwarfdump --uuid "$DRM_SRC/Contents/MacOS/LsDRM" 2>/dev/null | awk '{print $2}')
VK_UUID=$(dwarfdump --uuid "$VK_SRC" 2>/dev/null | awk '{print $2}')
STAMP=$(date +%Y%m%d-%H%M%S)

echo "=== [1/3] 安装 LsDRM v${DRM_VER} (UUID=${DRM_UUID}) ==="
rm -rf "$DRM_DST"
cp -R "$DRM_SRC" "$DRM_DST"
chown -R root:wheel "$DRM_DST"
chmod -R 755 "$DRM_DST"

echo "=== [2/3] 重建 Auxiliary Kernel Collection (AuxKC via kmutil create -n aux) ==="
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

echo "=== [3/3] 部署配套 libvulkan_lisuan.dylib (UUID=${VK_UUID}) ==="
if [ -f "$VK_DST" ]; then
    cp -p "$VK_DST" "${VK_DST}.bak-${STAMP}"
    echo "旧 libvulkan_lisuan.dylib 已备份：${VK_DST}.bak-${STAMP}"
fi
rm -f "$VK_DST"
cp "$VK_SRC" "$VK_DST"
install_name_tool -id "$VK_DST" "$VK_DST" 2>/dev/null || true
chown root:wheel "$VK_DST"
chmod 755 "$VK_DST"
codesign -f -s - "$VK_DST" >/dev/null 2>&1 || true

VK_INST_UUID=$(dwarfdump --uuid "$VK_DST" 2>/dev/null | awk '{print $2}')

echo ""
echo "✅ LsDRM ${DRM_VER} (UUID=${DRM_UUID}) + libvulkan_lisuan.dylib (UUID=${VK_INST_UUID}) 已安装完成！"
echo "⚠️  请执行冷启动：关机 → 拔掉 AC 电源等待 30 秒 → 重新开机。"
echo ""
echo "开机后核对："
echo "  1) 核对版本与 UUID："
echo "     kmutil showloaded --list-only | grep -E 'LsDRM|LsAccel|LsGopFB'"
echo "     dwarfdump --uuid /Library/GPUBundles/nvmtl/libvulkan_lisuan.dylib"
echo "  2) 检查新观测计数器（正常应有 syncobj_waits > 0，reset_count == 0）："
echo "     sysctl debug.lsdrm_syncobj_wait debug.lsdrm_syncobj_waits debug.lsdrm_syncobj_timeouts debug.lsdrm_syncobjs debug.lsdrm_ring_waits debug.lsdrm_kcmd_waits debug.lsdrm_procid_waits debug.lsdrm_reset_count"
echo "  3) 验证真实 Vulkan fence 生效（wit 应从 41/42 落入 keep_verdict 降至接近 0，pvkWaitForFences 耗时反映真实 GPU 执行）："
echo "     NVMTL_PERF_LOG=1 $ROOT/ls-metal-plugin/stage2_metal_test --ws-preflight"
echo "  4) 若需即时 A/B 对比或回退 syncobj 等待行为："
echo "     sudo sysctl -w debug.lsdrm_syncobj_wait=0"

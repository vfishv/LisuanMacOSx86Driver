#!/bin/bash
#
# LsDRM 1.3.10 + NVMTLDriver 性能优化与跨进程零拷贝收尾联合安装脚本：
# 消除 2.6-3.4 ms IOSleep(1) 尾部悬崖、gLock 线性扫描与 IOSurface 重复导入抖动，开机默认开启 surfshare=1
#
#   - LsDRM 1.3.10 (ls-drm/lsdrm.cpp, ls_render_core.c, Info.plist):
#     1. 默认开启跨进程 IOSurface 共享高 VRAM 零拷贝（gSurfShareEnabled=1），
#        使 WindowServer 及全部自启应用从开机即走共享 VRAM；保留 -lssurfshareoff 与运行时 debug.lsdrm_surfshare=0/1。
#     2. 统一 LS_GF_SYNC_WAIT / LsDRMBlitSurface / LsDRMPageoffSurface 为三段自适应无锁等待 (lsdrm_wait_fence)：
#        Stage 1: 0..200 us (10 x IODelay(20)) 覆盖 p50 短提交；
#        Stage 2: 0.2..4.2 ms (20 x clock_delay_until(+200 us), 官方 com.apple.kpi.mach, 0% CPU 自旋) 消除 IOSleep(1) 2.6-3.4 ms 尾部悬崖；
#        Stage 3: >4.2 ms 回退 IOSleep(1) 至原 2s/5s 超时。
#        新增运行时 A/B 开关 debug.lsdrm_fastwait=1/0 及只读计数 debug.lsdrm_wait_spin / _us / _ms。
#     3. 消除全局 gLock 下 O(N) 线性扫描与高频堆分配：
#        - UserBoMap 接入 16384 桶双键侵入式哈希链 ((task, boHandle) + (task, uaddr)) + O(1) 空闲链表，
#          GEM_CLOSE / MUNMAP_BO / MMAP_BO 从线性扫描 ~38,000 项降至 O(1)；
#        - d->syncs[] (LS_MAX_SYNCS=4096) 与 d->shared_surfs[] (LS_MAX_SHARED_SURFS=4096) 接入 4096 桶 O(1) 哈希；
#        - ring0_submit_dmas 对 rb_bytes <= 1024 B 使用栈缓冲，消除 ~1,100 次/秒 IOMalloc/IOFree。
#     4. 零硬件寄存器/中断改动（保持 boot_mmio_writes=0 与 LsGopFB 1.2.3 / LsAccel 1.1.8 不变）。
#   - NVMTLDriver.bundle (ls-metal-plugin/src/NVMTLDevice.m):
#     1. 对 0x4c54 显卡默认开启共享 VRAM 导入缓存 (NVMTL_SURF_IMPORT_CACHE 默认 1，保留 =0 覆盖)，
#        消除 WindowServer 每帧封装 IOSurface 重复走 SURF_OPEN/GEM_CLOSE/页表映射的 1.427 ms -> 0.007 ms (204x) 开销。
#
# 依据:
#   1. XNU 15.7.9 内核反汇编 (KDK_15.7.9_24G830.kdk/System/Library/Kernels/kernel):
#      - _IOSleep (0xffffff80009ce690) -> _delay_for_interval (0xffffff80002e5d20) -> _assert_wait_deadline
#        受 kern.timer_coalesce_tier1_ns_max=5000000 合并影响导致 1 ms 睡眠实测超睡 2.6-3.4 ms；
#      - _clock_delay_until (0xffffff80002e5b80, 官方 com.apple.kpi.mach) 在 >= _delay_spin_threshold 时走线程阻塞 (0% CPU)，
#        200 us 间隔使 coalescing 误差等比缩至 ~25-50 us。
#   2. 实机微基准实测 (LsDRM 1.3.9 + debug.lsdrm_surfshare=1):
#      - bench_latency (200 次): 2560x1440 clear sync p50=0.180ms / 1-2ms=0次 / >2ms=15次 (p95=2.778ms)；
#        2560x1440 IOSurf sync p50=0.249ms / p90=3.059ms / p95=3.424ms；10x seq p95=12.201ms；
#      - bench_gem (200 次): 1024x768 IOSurface wrap+destroy 在 IMPORT_CACHE=0 下 1.427 ms/次，=1 下 0.007 ms/次 (204x 加速)；
#      - sysctl 现场：debug.lsdrm_umaps=35489..38599，原 lsdrm.cpp:656/818 每次 GEM_CLOSE/MUNMAP_BO 持 gLock 线性扫描全表。
#   3. 源码与离线验证：
#      - ls-drm/lsdrm.cpp:656,818,940-954,1340-1346,1424-1429; ls-drm/ls_render_core.c:693,1184,1476,1877,1995;
#        ls-metal-plugin/src/NVMTLDevice.m:1614-1620,1796;
#      - test_render_core_offline (REAL libvulkan_gf.so + libSC.so): PASS (0 failures);
#      - test_surfshare_core: 9/9 断言全通（含 2000+2500 sync 与 1000 shared_surf 哈希压力、detach/ID复用与零泄漏）；
#      - test_umap_hash: 50k 插入 / 10k MUNMAP_BO / 26k multi-map GEM_CLOSE / 16384 桶与 262144 空闲链表完整校验 PASS。
#
# 风险等级：[低风险] 零硬件寄存器/中断改动；三项主要优化均带运行时热开关或环境变量回退。
# 回退：
#   - sudo sysctl -w debug.lsdrm_fastwait=0   （即时切回旧 100us+IOSleep(1)）
#   - sudo sysctl -w debug.lsdrm_surfshare=0  （即时关闭跨进程共享，或 boot-arg -lssurfshareoff）
#   - NVMTL_SURF_IMPORT_CACHE=0               （进程级关闭导入缓存）
#   - 或恢复自动备份的 AuxKC 与 /Library/GPUBundles/NVMTLDriver.bundle/...bak-*
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
DRM_SRC="$ROOT/ls-drm/build/LsDRM.kext"
MTL_SRC="$ROOT/ls-metal-plugin/build/NVMTLDriver.bundle/Contents/MacOS/NVMTLDriver"

DRM_DST="/Library/Extensions/LsDRM.kext"
MTL_DST="/Library/GPUBundles/NVMTLDriver.bundle/Contents/MacOS/NVMTLDriver"

for p in "$DRM_SRC" "$MTL_SRC"; do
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
MTL_UUID=$(dwarfdump --uuid "$MTL_SRC" 2>/dev/null | awk '{print $2}')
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

echo "=== [3/3] 部署配套用户态 NVMTLDriver.bundle (UUID=${MTL_UUID}) ==="
if [ -f "$MTL_DST" ]; then cp -p "$MTL_DST" "${MTL_DST}.bak-${STAMP}"; fi
rm -f "$MTL_DST"
cp "$MTL_SRC" "$MTL_DST"
chown root:wheel "$MTL_DST"
chmod 755 "$MTL_DST"
codesign -f -s - "$MTL_DST" >/dev/null 2>&1 || true

rm -f /tmp/nvmtl.log /private/tmp/nvmtl.log

echo ""
echo "✅ LsDRM ${DRM_VER} + NVMTLDriver 性能优化版已安装完成！"
echo "  LsDRM.kext         v${DRM_VER}  UUID=${DRM_UUID}"
echo "  LsAccel.kext       v${GOT_ACC}  (保留)"
echo "  LsGopFB.kext       v${GOT_GOP}  (保留)"
echo "  NVMTLDriver.bundle              UUID=${MTL_UUID}"
echo ""
echo "⚠️  请执行冷启动：关机 → 拔掉 AC 电源等待 30 秒 → 重新开机。"
echo ""
echo "开机后验收顺序："
echo "  1) 核对加载版本与默认开关："
echo "     kmutil showloaded --list-only | grep -E 'LsDRM|LsAccel|LsGopFB'"
echo "     dwarfdump --uuid /Library/GPUBundles/NVMTLDriver.bundle/Contents/MacOS/NVMTLDriver"
echo "     sysctl debug.lsdrm_surfshare debug.lsdrm_fastwait debug.lsdrm_wait_spin debug.lsdrm_wait_us debug.lsdrm_wait_ms"
echo "  2) 回归验证："
echo "     $ROOT/ls-metal-plugin/test_surfshare_2proc"
echo "     $ROOT/ls-metal-plugin/stage2_metal_test --ws-preflight"
echo "  3) A/B 验证 fastwait 尾部延迟（0=旧 IOSleep(1)，1=新亚毫秒等待）："
echo "     sudo sysctl -w debug.lsdrm_fastwait=0 && /Users/q/.gemini/antigravity/brain/41795095-4fff-4520-80ff-f3a810853500/scratch/bench_latency"
echo "     sudo sysctl -w debug.lsdrm_fastwait=1 && /Users/q/.gemini/antigravity/brain/41795095-4fff-4520-80ff-f3a810853500/scratch/bench_latency"
echo "  4) 观察双屏快速拖动窗口帧率与重影，并检查无泄漏："
echo "     sysctl debug.lsdrm_shared_surfs debug.lsdrm_unpins debug.lsaccel_surf_pins debug.lsaccel_surf_unpins debug.lsgopfb_flip_waits debug.lsgopfb_flip_wait_timeouts"

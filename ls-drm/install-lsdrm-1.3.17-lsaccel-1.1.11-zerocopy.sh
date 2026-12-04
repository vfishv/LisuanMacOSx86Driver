#!/bin/bash
#
# LsDRM 1.3.17 + LsAccel 1.1.11 + NVMTLDriver.bundle 联合安装脚本：
# 根治 debug.lsdrm_zerocopy=1 窗口拖动原位置残影 / 错位碎片（0 新增硬件 MMIO 写入）
#
#   - LsDRM 1.3.17 (ls-drm/ls_render_core.{h,c}, lsdrm.cpp, ls_drm_blit_abi.h, Info.plist):
#     1. `LS_DRM_IOCTL_SURF_PUBLISH (0x3d)` 扩展三态协议（同 32 B 结构体，向后兼容）：
#        `QUERY (0)` / `PUBLISH (1) | FLAG_SEED (1<<8)`（携带 `IOSurfaceGetSeed()`） /
#        `UNPUBLISH (2)`（清除 `sl.vramSurfs[]` 并排空+失效对应 VRAM blit 槽，杜绝释放后显存复用碎片）。
#     2. `LsDRMBlitReq` 扩展至 ABI v2（复用 `reserved` 传递 `surf_seed = IOSurface::getLockSeed()`，
#        兼容 v1）；`LsDRMBlitSurface` 命中 `sl.vramSurfs[]` 前校验 `surfSeed == req->surf_seed`，
#        发现外部 CPU 写入导致 seed 推进时自动作废旧 VRAM 槽并回退至 SysMem DMA（计数 `lsdrm_zc_seed_drops`）。
#     3. `LS_BLIT_SLOTS` 由 8 扩至 16（VA `[64..65 GiB)`），完整容纳双屏 × 3 缓冲 × 2 乒乓零拷贝槽位，
#        新增 `ls_render_blit_vram_invalidate()` 并在 `UNPUBLISH` / `SURF_OPEN` / `cleanup_task` 统一调用。
#     4. 开机仍默认 `debug.lsdrm_zerocopy=0`（零启动风险），进桌面后 `sudo sysctl -w debug.lsdrm_zerocopy=1`
#        下一帧立即生效，新增观测计数器 `debug.lsdrm_zc_seed_drops` / `debug.lsdrm_zc_unpublishes`。
#   - LsAccel 1.1.11 (ls-accel/lsaccel.cpp, Info.plist):
#     1. 声明 `IOSurface::getLockSeed() const`（`IOSurface.kext` `__ZNK9IOSurface11getLockSeedEv`），
#        在 `LsVkDisplayPipe::performTransaction` 中经 `LsDRMBlitReq` ABI v2 传入 `s->getLockSeed()`。
#   - NVMTLDriver.bundle (ls-metal-plugin/src/nvmtl_vk.{h,c}, NVMTLObjects.{h,m}, NVMTLEventSync.m):
#     1. `LS_ZC_SLOTS` 8 → 16 且每槽升级为双缓冲乒乓 `buf[2]`（含 `TRANSFER_SRC_BIT`，始终写非活跃槽、
#        完成后原子发布并切换 `active_idx`），彻底消除 `in_flight > 0` 回退与 GPU detile / Blit 读写竞争。
#     2. 新增片上 GDDR6 恢复 `nvmtl_ls_scanout_try_restore()`（`vkCmdCopyBufferToImage`）与单调世代 `_zcGen`：
#        当 WindowServer 弱缓存回收重建或使用不同 `pixelFormat`/`_fbo` 包装同一 scanout `IOSurface` 做局部脏区
#        `MTLLoadActionLoad` 合成时，直接从已发布 VRAM 恢复最新帧而非载入陈旧 CPU `IOSurface`，并等待异构包装器在途 CB。
#     3. 任何回退写 CPU `IOSurface` 或槽位淘汰/缩扩容释放 `VkBuffer` 前，先向 `LsDRM` 发 `UNPUBLISH`；
#        修复 `nvmtl_zc_ioctl()` 未校验 `scalarOutput[0]` 错误码的漏洞，并在 `fuse_end` 校验 `cur_seed == start_seed`。
#
# 依据:
#   1. 本机源码全链路审计 (2026-12-04):
#      - ls-metal-plugin/src/NVMTLDevice.m:1752,1776-1799 (`strongToWeakObjectsMapTable` 按 `pixelFormat`/`_fbo` 分键导致新建私有 `VkImage`)
#      - ls-metal-plugin/src/NVMTLObjects.m:1617,1707-1713 (`zerocopy` 跳过 CPU 写回但新包装器 `nvmtlSurfaceIn` 仍读陈旧 CPU `IOSurface`)
#      - ls-metal-plugin/src/nvmtl_vk.c:9704-9711,9748-9750,9862 (`nvmtl_zc_ioctl` 忽略 `errOut`；淘汰前未 `UNPUBLISH`；单槽 `in_flight>0` 回退未作废内核)
#      - ls-drm/lsdrm.cpp:1285-1320,1883-1899 (`sl.vramSurfs[]` 无 `UNPUBLISH`、无 `IOSurface` seed 校验)
#   2. KDK 15.7.9 `IOSurface.kext` 反汇编证据:
#      - `__ZN9IOSurface11lockSurfaceEjPj` (`0x84f3` `incl 0xc(%rax)`, `0x8506` 返回 `0xc(%rax)`)
#      - `__ZN9IOSurface13unlockSurfaceEjPj` (`0x89c8` 同样返回 `0xc(%rax)`)
#      - `__ZNK9IOSurface11getLockSeedEv` (`0xfbd8` 读 `0x178(%rdi)->+0xc`，与用户态 `IOSurfaceGetSeed()` 严格一致)
#   3. 离线全量回归测试通过:
#      - `ls-drm/verify_hw_primitives`: 30 PASSED, 0 FAILED；
#      - `ls-drm/test_render_core_offline`: CHECK A~L 全部 PASS（0 failures），含新增 `CHECK L`
#        （16 槽乒乓 VRAM blit 缓存命中 `l2=92==92` 与 `ls_render_blit_vram_invalidate` 重映射验证）；
#      - `nm -u LsAccel`: 精确解析 `__ZNK9IOSurface11getLockSeedEv`。
#
# 风险等级：[低-中风险] 0 新增硬件寄存器写入；开机默认 `debug.lsdrm_zerocopy=0` 零桌面启动风险，
#           热开 `sudo sysctl -w debug.lsdrm_zerocopy=1` 实测，异常可秒级 `=0` 回退。
# 回退：热开关 `sudo sysctl -w debug.lsdrm_zerocopy=0`；或恢复自动备份的 AuxKC 与 `NVMTLDriver.bak-*` 并冷启动。
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
DRM_SRC="$ROOT/ls-drm/build/LsDRM.kext"
ACC_SRC="$ROOT/ls-accel/build/LsAccel.kext"
MTL_SRC="$ROOT/ls-metal-plugin/build/NVMTLDriver.bundle/Contents/MacOS/NVMTLDriver"
DRM_DST="/Library/Extensions/LsDRM.kext"
ACC_DST="/Library/Extensions/LsAccel.kext"
MTL_DST="/Library/GPUBundles/NVMTLDriver.bundle/Contents/MacOS/NVMTLDriver"

for p in "$DRM_SRC" "$ACC_SRC" "$MTL_SRC"; do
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
ACC_VER=$(/usr/libexec/PlistBuddy -c "Print :CFBundleVersion" "$ACC_SRC/Contents/Info.plist")
DRM_UUID=$(dwarfdump --uuid "$DRM_SRC/Contents/MacOS/LsDRM" 2>/dev/null | awk '{print $2}')
ACC_UUID=$(dwarfdump --uuid "$ACC_SRC/Contents/MacOS/LsAccel" 2>/dev/null | awk '{print $2}')
MTL_UUID=$(dwarfdump --uuid "$MTL_SRC" 2>/dev/null | awk '{print $2}')
STAMP=$(date +%Y%m%d-%H%M%S)

if [ "$DRM_VER" != "1.3.17" ] || [ "$ACC_VER" != "1.1.11" ]; then
    echo "!!! 版本不匹配：期望 LsDRM=1.3.17 / LsAccel=1.1.11，实际 ${DRM_VER} / ${ACC_VER}" >&2
    exit 1
fi

echo "=== [1/3] 安装 LsDRM v${DRM_VER} (UUID=${DRM_UUID}) + LsAccel v${ACC_VER} (UUID=${ACC_UUID}) ==="
rm -rf "$DRM_DST" "$ACC_DST"
cp -R "$DRM_SRC" "$DRM_DST"
cp -R "$ACC_SRC" "$ACC_DST"
chown -R root:wheel "$DRM_DST" "$ACC_DST"
chmod -R 755 "$DRM_DST" "$ACC_DST"

echo "=== [2/3] 重建 Auxiliary Kernel Collection (AuxKC via kmutil create -n aux) ==="
KERNEL=/System/Library/Kernels/kernel
BOOTKC=/System/Library/KernelCollections/BootKernelExtensions.kc
SYSKC=/System/Library/KernelCollections/SystemKernelExtensions.kc
TARGET=/Library/KernelCollections/AuxiliaryKernelExtensions.kc
TMPKC="/tmp/AuxKC-LsDRM-${DRM_VER}-LsAccel-${ACC_VER}-${STAMP}.kc"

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

if [ "$GOT_DRM" != "$DRM_VER" ] || [ "$GOT_ACC" != "$ACC_VER" ] || [ -z "$GOT_GOP" ]; then
    echo "!!! 校验失败：DRM=${GOT_DRM}(exp ${DRM_VER}) ACC=${GOT_ACC}(exp ${ACC_VER}) GOP=${GOT_GOP}；系统 AuxKC 未改动" >&2
    exit 2
fi

if [ -f "$TARGET" ]; then
    cp -p "$TARGET" "${TARGET}.bak-${STAMP}"
    echo "旧 AuxKC 已备份：${TARGET}.bak-${STAMP}"
fi
mv "$TMPKC" "$TARGET"
chown root:wheel "$TARGET"
chmod 644 "$TARGET"

echo "=== [3/3] 部署配套 NVMTLDriver.bundle (UUID=${MTL_UUID}) ==="
if [ -f "$MTL_DST" ]; then
    cp -p "$MTL_DST" "${MTL_DST}.bak-${STAMP}"
    echo "旧 NVMTLDriver 已备份：${MTL_DST}.bak-${STAMP}"
fi
rm -f "$MTL_DST"
cp "$MTL_SRC" "$MTL_DST"
chown root:wheel "$MTL_DST"
chmod 755 "$MTL_DST"
codesign -f -s - "$MTL_DST" >/dev/null 2>&1 || true

MTL_INST_UUID=$(dwarfdump --uuid "$MTL_DST" 2>/dev/null | awk '{print $2}')

echo ""
echo "✅ LsDRM ${DRM_VER} (${DRM_UUID}) + LsAccel ${ACC_VER} (${ACC_UUID}) + NVMTLDriver (${MTL_INST_UUID}) 已安装完成！"
echo "⚠️  请执行冷启动：关机 → 拔掉 AC 电源等待 30 秒 → 重新开机。"
echo ""
echo "开机后核对与 zerocopy=1 实测验收："
echo "  1) 核对加载版本与 UUID："
echo "     kmutil showloaded --list-only | grep -E 'LsDRM|LsAccel|LsGopFB'"
echo "     dwarfdump --uuid /Library/GPUBundles/NVMTLDriver.bundle/Contents/MacOS/NVMTLDriver"
echo "  2) 热开 zerocopy=1 并快速连续拖动窗口 30 秒（双屏 + 跨屏拖动）："
echo "     sudo sysctl -w debug.lsdrm_zerocopy=1"
echo "     sysctl debug.lsdrm_zerocopy debug.lsdrm_zc_blits debug.lsdrm_zc_seed_drops debug.lsdrm_zc_unpublishes debug.lsdrm_reset_count"
echo "     判据：zc_blits 持续递增、拖动窗口原位置 0 残影 / 0 错位碎片、reset_count == 0。"
echo "  3) 运行预检："
echo "     NVMTL_PERF_LOG=1 $ROOT/ls-metal-plugin/stage2_metal_test --ws-preflight"
echo "  4) 若需立即关闭回退："
echo "     sudo sysctl -w debug.lsdrm_zerocopy=0"

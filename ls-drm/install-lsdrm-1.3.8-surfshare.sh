#!/bin/bash
#
# LsDRM 1.3.8 + LsAccel 1.1.6 + libvulkan_lisuan + NVMTLDriver 联合安装脚本：
# App -> WindowServer 跨进程 IOSurface VRAM 零拷贝 + 硬件 DMA Pageoff
#
#   - LsDRM 1.3.8 (ls-drm/ls_render_core.{h,c}, ls-drm/lsdrm.cpp):
#     1. 512 槽引用计数跨进程高 VRAM 共享表 ls_shared_surf (64 KiB 对齐，退出/崩溃经 ls_render_release_owner 自动回收)；
#     2. 新增 LS_DRM_IOCTL_SURF_OPEN (0x3b) 打开/创建共享高 VRAM BO，LS_DRM_IOCTL_SURF_DIRTY (0x3c) 在 gLock 外转发至 LsAccel；
#     3. 实现 LS_GF_GEM_QUERY_INFOS (0x0e) 完整填充 200 字节 allocation_info_s (size/align/domain=2/compress=0/is_tiled=0)；
#     4. 实现 LsDRMPageoffSurface 平台函数 (Ring0 raw_blit enable_gl2=true + ifence_wait enable_gl2=false 反向 VRAM->SysMem 硬件 DMA)；
#     5. LsDRMBlitSurface 扫描输出直通共享高 VRAM 零拷贝快速路径；
#     6. 运行时热开关 sysctl debug.lsdrm_surfshare（默认 0，分阶段灰度开启）+ 核级强制关闭开关 boot-arg `-lssurfshareoff` +
#        只读观测计数器 debug.lsdrm_shared_surfs / debug.lsdrm_pageoffs。
#   - LsAccel 1.1.6 (ls-accel/lsaccel.cpp):
#     1. 实现 LsAccelSurfDirty 平台函数：IOSurfaceRoot::lookupSurface + family lock + deviceCacheForIOSurface +
#        按需 IOAccelVidMemory::wire + IOSurfaceDeviceCache::setCurrent + valid[6]/valid[0] 标记 GPU 副本最新；
#     2. 实现 LsVkResource::pageoff：命中共享 VRAM 时调用 LsDRMPageoffSurface 将像素经 Ring0 DMA 写回主机内存并置 valid[0]|=1；
#     3. 新增只读计数器 debug.lsaccel_surf_dirty / debug.lsaccel_surf_dirty_refused / debug.lsaccel_pageoff_ok / debug.lsaccel_pageoff_fail。
#   - libvulkan_lisuan.dylib (ls-vk-bridge/drm_backend.c):
#     1. 导出 ls_nvk_stage_import / ls_nvk_surface_dirty；
#     2. 实现 b_drmPrimeFDToHandle -> LS_DRM_IOCTL_SURF_OPEN (0x3b) + b_lseek64 返回真实对齐字节大小 + 防失败路径重复 close(imp.fd)。
#   - NVMTLDriver.bundle (ls-metal-plugin/src/nvmtl_vk.c, NVMTLDevice.m):
#     1. 0x4c54 解析 ls_nvk_stage_import / ls_nvk_surface_dirty，动态 1 秒刷新 debug.lsdrm_surfshare（免注销/免重启热切换）；
#     2. 严格 256B 行对齐保护 (row % 256 == 0) + VK_IMAGE_TILING_LINEAR vkGetImageSubresourceLayout 实测行距一致性校验；
#     3. 修复 nvmtl_vk_surface_vram 遗漏 out->mtype1 = mt + 1；非 256B 对齐或关闭时无损回退至已验证的 Fused SurfaceOut + HOST_CACHED 路径。
#
# 依据:
#   1. Lisuan Linux KMD 源码 (lisuangpu-dkms-262.2.0.56):
#      - lisuan_gem.c:1293-1324 (lisuan_gem_query_infos_ioctl: copy_from_user -> 填充 size/align/domain/is_tiled -> copy_to_user)
#      - include/lisuan_drm.h:255-260 (struct lisuan_drm_query_gem_info)
#      - include/umd_kmd_share.h:170-203 (struct allocation_info_s, 200B 精确字段偏移 +0x00/+0x08/+0x18/+0x40/+0x6c)
#   2. 官方用户态 ICD 反汇编 (/Library/GPUBundles/nvmtl/linux/libvulkan_gf.so):
#      - 0x179e10..0x179ff5 (_ZN3pil17device_icdlinux_c15os_import_fd_cb): drmPrimeFDToHandle -> lseek64(SEEK_END/SET) ->
#        drmCommandWriteRead(0x0e, 0x10) 读取 0xc8B allocation_info_s -> handle_table_lookup -> create_gpu_memory -> close(fd)
#   3. NullMoth macOS 参考实现 (nvidia-macos-driver/kexts/NVRM/accel/nvrm-accel.cpp:1991-2361):
#      - family lock (nvFamLock/nvFamUnlock)、IOSurfaceDeviceCache::setCurrent、valid[6]/valid[0] 与 NVResource::pageoff 流程
#   4. macOS 15.7.9 KDK 符号核验 & 7G100 实机只读探针 (probe_linimg.c):
#      - 验证 IOAcceleratorFamily2 / IOSurface 导出符号；实测 VK_IMAGE_TILING_LINEAR 行距按 256B 对齐、mtBits=0xf
#
# 风险等级：[中低风险] 内核默认 debug.lsdrm_surfshare=0（开机零行为变更）；支持运行时热开关 0/1 与 boot-arg `-lssurfshareoff`。
# 回退：sudo sysctl -w debug.lsdrm_surfshare=0（即时生效）或恢复自动备份的 AuxKC 与 /Library/GPUBundles/*.bak-*。
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
DRM_SRC="$ROOT/ls-drm/build/LsDRM.kext"
ACC_SRC="$ROOT/ls-accel/build/LsAccel.kext"
VK_SRC="$ROOT/ls-vk-bridge/libvulkan_lisuan.dylib"
MTL_SRC="$ROOT/ls-metal-plugin/build/NVMTLDriver.bundle/Contents/MacOS/NVMTLDriver"

DRM_DST="/Library/Extensions/LsDRM.kext"
ACC_DST="/Library/Extensions/LsAccel.kext"
VK_DST="/Library/GPUBundles/nvmtl/libvulkan_lisuan.dylib"
MTL_DST="/Library/GPUBundles/NVMTLDriver.bundle/Contents/MacOS/NVMTLDriver"

for p in "$DRM_SRC" "$ACC_SRC" "$VK_SRC" "$MTL_SRC"; do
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
VK_UUID=$(dwarfdump --uuid "$VK_SRC" 2>/dev/null | awk '{print $2}')
MTL_UUID=$(dwarfdump --uuid "$MTL_SRC" 2>/dev/null | awk '{print $2}')
STAMP=$(date +%Y%m%d-%H%M%S)

echo "=== [1/4] 安装 LsDRM v${DRM_VER} (UUID=${DRM_UUID}) ==="
rm -rf "$DRM_DST"
cp -R "$DRM_SRC" "$DRM_DST"
chown -R root:wheel "$DRM_DST"
chmod -R 755 "$DRM_DST"

echo "=== [2/4] 安装 LsAccel v${ACC_VER} (UUID=${ACC_UUID}) ==="
rm -rf "$ACC_DST"
cp -R "$ACC_SRC" "$ACC_DST"
chown -R root:wheel "$ACC_DST"
chmod -R 755 "$ACC_DST"

echo "=== [3/4] 重建 Auxiliary Kernel Collection (AuxKC via kmutil create -n aux) ==="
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

echo "=== [4/4] 部署配套用户态库 (libvulkan_lisuan.dylib + NVMTLDriver.bundle) ==="
if [ -f "$VK_DST" ]; then cp -p "$VK_DST" "${VK_DST}.bak-${STAMP}"; fi
rm -f "$VK_DST"
cp "$VK_SRC" "$VK_DST"
install_name_tool -id "$VK_DST" "$VK_DST" 2>/dev/null || true
chown root:wheel "$VK_DST"
chmod 755 "$VK_DST"
codesign -f -s - "$VK_DST" >/dev/null 2>&1 || true

if [ -f "$MTL_DST" ]; then cp -p "$MTL_DST" "${MTL_DST}.bak-${STAMP}"; fi
rm -f "$MTL_DST"
cp "$MTL_SRC" "$MTL_DST"
chown root:wheel "$MTL_DST"
chmod 755 "$MTL_DST"
codesign -f -s - "$MTL_DST" >/dev/null 2>&1 || true

rm -f /tmp/nvmtl.log /private/tmp/nvmtl.log

echo ""
echo "✅ 跨进程 VRAM 零拷贝四件套已全部安装完成！"
echo "  LsDRM.kext              v${DRM_VER}  UUID=${DRM_UUID}"
echo "  LsAccel.kext            v${ACC_VER}  UUID=${ACC_UUID}"
echo "  libvulkan_lisuan.dylib             UUID=${VK_UUID}"
echo "  NVMTLDriver.bundle                 UUID=${MTL_UUID}"
echo ""
echo "⚠️  请执行冷启动：关机 → 拔掉 AC 电源等待 30 秒 → 重新开机。"
echo ""
echo "开机后分阶段验证顺序："
echo "  1) 核对加载版本 (默认 surfshare=0，桌面零风险)："
echo "     kmutil showloaded --list-only | grep -E 'LsDRM|LsAccel|LsGopFB'"
echo "     sysctl debug.lsdrm_surfshare debug.lsdrm_shared_surfs debug.lsdrm_pageoffs debug.lsaccel_surf_dirty debug.lsaccel_pageoff_ok"
echo "  2) 开启共享显存并跑双进程零拷贝 + pageoff 完整性测试："
echo "     sudo sysctl -w debug.lsdrm_surfshare=1"
echo "     $ROOT/ls-metal-plugin/test_surfshare_2proc"
echo "  3) 验证桌面截屏 (pageoff) 与回退："
echo "     screencapture -x /tmp/test_ss.png && ls -lh /tmp/test_ss.png"
echo "     (如遇任何异常可立即执行 sudo sysctl -w debug.lsdrm_surfshare=0 秒级关闭)"

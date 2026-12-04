#!/bin/bash
#
# LsDRM 1.3.9 + LsAccel 1.1.7 + NVMTLDriver 联合安装脚本：
# 修复跨进程 IOSurface VRAM 零拷贝桌面菜单栏花屏与拖动窗口闪烁
#
#   - LsDRM 1.3.9 (ls-drm/ls_drm_blit_abi.h, ls_render_core.{h,c}, lsdrm.cpp):
#     1. 将 shared_surfs[] VRAM 生命周期绑定至内核 IOSurface (kernel_pin=1)，
#        彻底根除瞬态 MTLTexture 释放导致 refcount 1->0 提前回收 VRAM 而 IOSurface 仍保留
#        NVMTLVramAt 标签引发的菜单栏/静态图层花屏；
#     2. 扩容 LS_MAX_SHARED_SURFS 512 -> 4096（动态 zalloc 分配），且分配大小取
#        max(req_size, IOSurface::getMemoryDescriptor()->getLength()) 避免子区域首包过小；
#     3. 新增 LsDRMUnpinSurface 平台函数（LsVkResource::free 时解钉并在残留濒死 BO 时
#        冲刷 blit_slots 并解绑 surface_id 防 ID 复用碰撞）及只读计数器 debug.lsdrm_unpins；
#     4. LsDRMBlitSurface 优先查询 shared_surfs[]（早于陈旧 sl.vramSurfs[]）且 SURF_OPEN
#        时清除同 surface_id 陈旧扫描槽；
#     5. 修复 ls_render_blit_vram_submit 传 enable_gl2=true 导致 ls_gf_hw_get_ifence_wait_cmds
#        提前 return 0 B 漏发 56 B 管线排空命令的问题（改为 false，确保 Flip 前 DMA 落地）。
#   - LsAccel 1.1.7 (ls-accel/lsaccel.cpp):
#     1. 新增 LsAccelSurfPin 平台函数（在 gLock 外由 LsDRM 调用，持 family lock 校验并写入
#        LsVkResource::fSharedSurfId，返回完整 md->getLength()）；
#     2. 重写 LsVkResource::free()：内核销毁 IOSurface 时自动调用 LsDRMUnpinSurface 解钉；
#     3. 新增只读观测计数器 debug.lsaccel_surf_pins / debug.lsaccel_surf_unpins。
#   - NVMTLDriver.bundle (ls-metal-plugin/src/NVMTLEventSync.m):
#     1. 为 0x4c54 非 WindowServer 进程的共享 VRAM (r->_vramOn) 写入启用 _scheduleAfterPublish=YES，
#        确保 App 在 Ring0 绘制 + SURF_DIRTY + NVMTLVramAt 全部完成后才触发 scheduled 回调交付
#        WindowServer，消除窗口拖动与跨进程高频重绘闪烁（保留 NVMTL_SCHEDULE_AFTER_SURFACE_WRITES=0 覆盖）。
#
# 依据:
#   1. NullMoth macOS 参考实现 (nvidia-macos-driver/kexts/NVRM/accel/nvrm-accel.cpp:1332-1336):
#      - 共享 IOSurface VRAM 必须绑定至内核 NVResource/IOSurface 生命周期，直到资源销毁才释放，
#        不能随单次用户态 MTLTexture / GEM BO 销毁而回收。
#   2. 本项目硬件命令编码实现 (ls-drm/ls_hw_primitives.c:792):
#      - ls_gf_hw_get_ifence_wait_cmds 在 enable_gl2==true 时直接 return（发射 0 字节），
#        ls_render_blit_vram_submit 必须传 false 才能发射 56 B 硬件 pipe-drain。
#   3. 本项目 Metal 用户态同步代码 (ls-metal-plugin/src/NVMTLEventSync.m:467-480, NVMTLDevice.m:1600-1706):
#      - 默认 NVMTL_SURF_IMPORT_CACHE 关闭，MTLTexture 释放即 GEM_CLOSE；且非 Chromium 应用
#        默认 after=3 不对 r->_vramOn 置 _scheduleAfterPublish=YES。
#   4. 离线核心单测验证 (scratch/test_surfshare_core.c):
#      - 7 组断言全通：覆盖 kernel_pin 跨 GEM_CLOSE/进程退出保活、幂等重开同 VRAM、pageoff、
#        VRAM 扫描 blit、unpin 归零回收与 ID 复用竞态隔离。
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
echo "✅ 跨进程 VRAM 零拷贝修复版四件套已全部安装完成！"
echo "  LsDRM.kext              v${DRM_VER}  UUID=${DRM_UUID}"
echo "  LsAccel.kext            v${ACC_VER}  UUID=${ACC_UUID}"
echo "  libvulkan_lisuan.dylib             UUID=${VK_UUID}"
echo "  NVMTLDriver.bundle                 UUID=${MTL_UUID}"
echo ""
echo "⚠️  请执行冷启动：关机 → 拔掉 AC 电源等待 30 秒 → 重新开机。"
echo ""
echo "开机后分阶段验证顺序："
echo "  1) 核对加载版本与 UUID："
echo "     kmutil showloaded --list-only | grep -E 'LsDRM|LsAccel|LsGopFB'"
echo "     dwarfdump --uuid /Library/GPUBundles/NVMTLDriver.bundle/Contents/MacOS/NVMTLDriver"
echo "  2) 开启共享显存并运行完整三项双进程回归测试（含 2560x38 瞬态释放保活）："
echo "     sudo sysctl -w debug.lsdrm_surfshare=1"
echo "     $ROOT/ls-metal-plugin/test_surfshare_2proc"
echo "  3) 观察桌面顶部栏与快速拖动窗口是否彻底消除花屏/闪烁，并核查钉住/解钉计数器："
echo "     sysctl debug.lsdrm_surfshare debug.lsdrm_shared_surfs debug.lsdrm_unpins debug.lsdrm_pageoffs debug.lsaccel_surf_pins debug.lsaccel_surf_unpins debug.lsaccel_surf_dirty debug.lsaccel_pageoff_ok"
echo "     (如遇任何异常可立即执行 sudo sysctl -w debug.lsdrm_surfshare=0 秒级关闭)"

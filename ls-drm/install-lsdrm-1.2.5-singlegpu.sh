#!/bin/bash
#
# LsDRM 1.2.5 + LsAccel 1.1.4 + libvulkan_lisuan.dylib 全应用单卡一体化安装脚本
#   - LsDRM 1.2.5：LS_MAX_BOS 16384 -> 65536（zalloc + O(1) handle 槽位直查）、
#     PT 池 8 MiB -> 32 MiB（8192 L2 / 1024 L1）、kMaxUserMaps 32768 -> 65536（含 high-water 优化）、
#     新增 LsDRMNewAccelClient 平台函数供 LsVkAccel 宿主 IOAccelLsDRMClient。
#   - LsAccel 1.1.4：LsVkAccel::newUserClient 拦截 0x4C530001，将 IOAccelLsDRMClient
#     挂载在 IOAccelerator 服务下，满足 macOS system.sb:213 沙箱策略，全应用免拒连。
#   - libvulkan_lisuan.dylib：优先通过 LsVkAccel (0x4C530001) 打开 IOAccelLsDRMClient，
#     失败时自动回退直连 LsDRMDevice。
#   - /Library/GPUBundles/nvmtl-allow.txt：写入 `-SecurityAgent` + `*`，开启全应用
#     Metal 加速（支持拔掉 AMD RX 6600 电源线纯单卡 7G100 日常使用）。
#
# 依据:
#   1. 沙箱直连 LsDRMDevice 被拒根因：/System/Library/Sandbox/Profiles/system.sb:213
#      仅放行 `(iokit-connection "IOAccelerator")`；参考 NullMoth nvrm-accel.cpp:731-770
#      将 DRM UserClient 经 IOGraphicsAccelerator2::newUserClient(0x4C530001) 代理挂载。
#   2. 16384 BO 池耗尽根因：实测每进程 vkCreateDevice 创建 1,033 个 GEM BO，16+ 进程并发
#      即触发 create_chip_image() NULL -> libvulkan_gf.so+0x1c17b4 SIGSEGV；
#      离线 45 进程 x 1033 BO = 46,485 BO 压测（77.5 ms）+ test_render_core_offline CHECK A..F
#      + verify_hw_primitives 19/19 全部 PASS（0 failures）。
#   3. SecurityAgent 登录框排除：DiagnosticReports/SecurityAgent 实测 SceneKit
#      SCNMTLMorphDeformer compute stage-in SIGFPE；先排除 `-SecurityAgent` 再放行 `*`。
#
# 风险等级：[低风险] 零 CRTC/PLL/显示寄存器改动；与已验证的 LsDRM 1.2.4 / LsAccel 1.1.3 同构扩容。
# 回退开关：
#   - 仅回退白名单：cp /Library/GPUBundles/nvmtl-allow.txt.bak-<STAMP> /Library/GPUBundles/nvmtl-allow.txt
#   - 运行时关闭硬件 Blit：sudo sysctl -w debug.lsaccel_hwblit=0
#   - 紧急启动期禁用：-lsdrmoff / -lsacceloff / -lsgopfboff
#
# 需要 root：sudo bash ~/WorkBuddy/2026-11-05-06-55-24/ls-drm/install-lsdrm-1.2.5-singlegpu.sh
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
DRM_SRC="$ROOT/ls-drm/build/LsDRM.kext"
ACC_SRC="$ROOT/ls-accel/build/LsAccel.kext"
VK_SRC="$ROOT/ls-vk-bridge/libvulkan_lisuan.dylib"
DRM_DST="/Library/Extensions/LsDRM.kext"
ACC_DST="/Library/Extensions/LsAccel.kext"
VK_DST="/Library/GPUBundles/nvmtl/libvulkan_lisuan.dylib"
ALLOW_DST="/Library/GPUBundles/nvmtl-allow.txt"

if [ "$(/usr/bin/id -u)" != "0" ]; then
    echo "需要 root：sudo bash $0" >&2
    exit 1
fi
for p in "$DRM_SRC" "$ACC_SRC" "$VK_SRC"; do
    if [ ! -e "$p" ]; then
        echo "缺少构建产物：$p" >&2
        exit 1
    fi
done

DRM_VER=$(/usr/libexec/PlistBuddy -c "Print :CFBundleVersion" "$DRM_SRC/Contents/Info.plist")
ACC_VER=$(/usr/libexec/PlistBuddy -c "Print :CFBundleVersion" "$ACC_SRC/Contents/Info.plist")
DRM_UUID=$(dwarfdump --uuid "$DRM_SRC/Contents/MacOS/LsDRM" 2>/dev/null | awk '{print $2}')
ACC_UUID=$(dwarfdump --uuid "$ACC_SRC/Contents/MacOS/LsAccel" 2>/dev/null | awk '{print $2}')
VK_UUID=$(dwarfdump --uuid "$VK_SRC" 2>/dev/null | awk '{print $2}')
STAMP=$(date +%Y%m%d-%H%M%S)

echo "=== [1/4] 部署用户态 libvulkan_lisuan.dylib (UUID=${VK_UUID}) ==="
cp "$VK_SRC" "$VK_DST"
chown root:wheel "$VK_DST"
chmod 755 "$VK_DST"
codesign -f -s - "$VK_DST" 2>/dev/null || true

echo "=== [2/4] 更新全应用白名单 ${ALLOW_DST} (-SecurityAgent + *) ==="
if [ -f "$ALLOW_DST" ]; then
    cp -p "$ALLOW_DST" "${ALLOW_DST}.bak-${STAMP}"
    echo "旧白名单已备份：${ALLOW_DST}.bak-${STAMP}"
fi
cat > "$ALLOW_DST" <<'EOF'
# LsDRM 1.2.5 + LsAccel 1.1.4 全应用单卡白名单
# 排除 SecurityAgent（SceneKit SCNMTLMorphDeformer compute stage-in SIGFPE），
# 其余所有 macOS 系统服务与第三方沙箱应用全部走 Lisuan 7G100 Metal 3 加速。
-SecurityAgent
*
EOF
chown root:wheel "$ALLOW_DST"
chmod 644 "$ALLOW_DST"

echo "=== [3/4] 安装内核态 LsDRM v${DRM_VER} (${DRM_UUID}) + LsAccel v${ACC_VER} (${ACC_UUID}) ==="
rm -rf "$DRM_DST" "$ACC_DST"
cp -R "$DRM_SRC" "$DRM_DST"
cp -R "$ACC_SRC" "$ACC_DST"
chown -R root:wheel "$DRM_DST" "$ACC_DST"
chmod -R 755 "$DRM_DST" "$ACC_DST"

echo "=== [4/4] 重建 Auxiliary Kernel Collection (AuxKC via kmutil create -n aux) ==="
KERNEL=/System/Library/Kernels/kernel
BOOTKC=/System/Library/KernelCollections/BootKernelExtensions.kc
SYSKC=/System/Library/KernelCollections/SystemKernelExtensions.kc
TARGET=/Library/KernelCollections/AuxiliaryKernelExtensions.kc
TMPKC="/tmp/AuxKC-LsDRM-1.2.5-${STAMP}.kc"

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

if [ "$GOT_DRM" != "$DRM_VER" ] || [ "$GOT_ACC" != "$ACC_VER" ]; then
    echo "!!! 校验失败：AuxKC 内版本为 LsDRM='${GOT_DRM}' (期望 ${DRM_VER}), LsAccel='${GOT_ACC}' (期望 ${ACC_VER})；系统 AuxKC 未改动" >&2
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
echo "=== 安装完成（重启后生效）==="
echo "  LsDRM.kext             : v${DRM_VER}  UUID=${DRM_UUID}"
echo "  LsAccel.kext           : v${ACC_VER}  UUID=${ACC_UUID}"
echo "  LsGopFB.kext           : v${GOT_GOP:-unknown}"
echo "  libvulkan_lisuan.dylib : UUID=${VK_UUID}"
echo "  nvmtl-allow.txt        : -SecurityAgent + * (全应用单卡模式)"
echo ""
echo "下一步："
echo "  1. 关机 -> 拔掉 AMD RX 6600 电源线（或先留着热重启验证，再断电拔 AMD）-> 冷启动开机"
echo "  2. 开机后核对："
echo "     kmutil showloaded --list-only | grep -E 'LsDRM|LsAccel|LsGopFB'"
echo "     sysctl debug.lsaccel_hwblit debug.lsaccel_hwblits debug.lsaccel_frames_ok debug.lsaccel_flips"

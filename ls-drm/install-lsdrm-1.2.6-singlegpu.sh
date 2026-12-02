#!/bin/bash
#
# LsDRM 1.2.6 + LsAccel 1.1.4 + libvulkan_lisuan.dylib 全应用单卡修正安装脚本
#   - LsDRM 1.2.6：修复 1.2.5 的 (bo_gen << 16)|slot 句柄编码导致 libvulkan_gf.so
#     handle_table_insert() 触发 11.68 GiB realloc 崩溃（0x17aba7）及 os_create_sync_object()
#     负 off_t mmap 返回 NULL 崩溃（0x17acdb）；回归 Linux DRM idr_alloc 紧凑句柄 [1..65536]
#     （最大 handle_table 仅 512 KiB，O(1) 直查 + 最低空闲槽位复用），并在 BAR0 可见显存池
#     为 LS_GF_SYNC_CREATE 保底预留 8 MiB。
#   - LsAccel 1.1.4：LsVkAccel::newUserClient(0x4C530001) 沙箱安全代理（已在 1.2.5 真机验证 0 沙箱拒绝）。
#   - libvulkan_lisuan.dylib：优先经 LsVkAccel(IOAccelerator) 打开 IOAccelLsDRMClient。
#   - /Library/GPUBundles/nvmtl-allow.txt：-SecurityAgent + * 全应用放行。
#
# 依据:
#   1. libvulkan_gf.so:0x17ab50-0x17aba7 (_Z19handle_table_insertP12handle_tablejPv)：
#      直接以 GEM handle 为扁平数组下标执行 realloc(align_up(handle + 1, 512) * 8)；
#      实测 WeChatAppEx/Chrome/Antigravity 崩溃寄存器 r15=11,680,792,576 B。
#   2. libvulkan_gf.so:0x17accd-0x17acdb (_ZN3pil22sync_object_icdlinux_c21os_create_sync_objectEv)：
#      将 (handle << 32) 作为有符号 off_t 传入 mmap，bo_gen >= 32768 时变负返回 NULL。
#   3. 离线回归：verify_hw_primitives 19/19 PASS；test_render_core_offline CHECK A..F PASS；
#      >108,000 次 BO 分配 + 500 个满 BAR0 sync 压测 PASS（max_handle=61980 <= 65536，handle_table <= 488 KiB）。
#
# 风险等级：[极低风险] 零硬件寄存器改动，仅修正软件 BO 句柄编码与 BAR0 sync 保底预留。
# 回退开关：
#   - 仅回退白名单：cp /Library/GPUBundles/nvmtl-allow.txt.bak-<STAMP> /Library/GPUBundles/nvmtl-allow.txt
#   - 紧急启动期禁用：-lsdrmoff / -lsacceloff / -lsgopfboff
#
# 需要 root：sudo bash ~/WorkBuddy/2026-11-05-06-55-24/ls-drm/install-lsdrm-1.2.6-singlegpu.sh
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

echo "=== [2/4] 确认全应用白名单 ${ALLOW_DST} (-SecurityAgent + *) ==="
if [ -f "$ALLOW_DST" ]; then
    cp -p "$ALLOW_DST" "${ALLOW_DST}.bak-${STAMP}"
    echo "旧白名单已备份：${ALLOW_DST}.bak-${STAMP}"
fi
cat > "$ALLOW_DST" <<'EOF'
# LsDRM 1.2.6 + LsAccel 1.1.4 全应用单卡白名单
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
TMPKC="/tmp/AuxKC-LsDRM-1.2.6-${STAMP}.kc"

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
echo "  1. 关机 -> 拔掉 AMD RX 6600 电源线、双显示器接 Lisuan 7G100 -> 断电 30 秒 -> 冷启动开机"
echo "  2. 开机后核对："
echo "     kmutil showloaded --list-only | grep -E 'LsDRM|LsAccel|LsGopFB'"
echo "     sysctl debug.lsaccel_hwblit debug.lsaccel_hwblits debug.lsaccel_frames_ok debug.lsaccel_flips"

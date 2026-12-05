#!/bin/bash
#
# LsDRM 1.3.21 安装脚本（CF/DCC 6-MHB gap_size 雪花屏根因修复 + LS_GF_CS 高 DMA/syncobj 上限与 WAIT_SUBMIT 40s 死机兜底，开机默认 cf_enable=0）：
#
#   一、针对 1.3.20 实测 `debug.lsdrm_cf_enable=1` 出现全屏 6 通道黑白棋盘格（雪花屏）的根因修正：
#     1. [根因修复] 严格按 Linux `lisuan_device.c:450-459,602-638` 在 12 GiB VRAM 顶部先预留 6-MHB/3-MHB
#        非 2 幂次通道交错物理死区 `gap_size`（6-MHB 12 GiB：`(((vram*4/132)>>20)+1)<<20 = 373 MiB = 0x17500000`，
#        不可寻址区间 `[0x2E8B00000..0x300000000)`），再于其下方 8 MiB 下对齐放置 64 MiB CF 压缩表：
#        `cf_off = 0x2E4800000`（`cl_base = 0x17240`，`cl_size = 4`，`MMIO 0x18034 = 0x04017240`，
#        6-MHB 物理映射 `[0x2FA5C0000..0x2FEC00000) < 0x300000000` 完全落在 12 GiB 物理 GDDR6 内，
#        不再落入 1.3.20 的 `0x2FB800000` 死区）；同步更新 `lsdrm.cpp` `invisVram = 0x2D4800000`（11,592 MiB）；
#     2. [次生修复 #1] `ring1_submit_cf_auto_clear` 改用 `fill_len = e_dpa - s_dpa` 匹配 `libvulkan_gf.so:0x33b218`
#        （`resource_c::auto_clear_cmd`），补齐 6-MHB `132/128` 尾部 3.125% 未清零区间，并将单批上限收紧为
#        `0x1dff00 B` 保证 `fill_len <= 0x1eeef8 B <= 16*0x1ffff B`（IDB <= 464 B <= 512 B 槽位）；
#     3. [次生修复 #2] 新增 1024 项 Ring0 fence 门控的延迟 CF 槽回收 FIFO（`LS_CF_DEFER_CAP=1024`），
#        `gem_close_bo_in_vm` 在 Ring0 仍有在途任务时暂缓归还槽位，避免同槽被新 BO 立即复用引发 Ring0/Ring1 竞态，
#        `cf_pool_alloc` / `ls_render_release_owner` / `ls_render_recover_gpu` 自动排空回收；
#     4. [次生加固 #3] `LS_GF_GEM_CREATE` 对压缩 VRAM BO 强制 `>= 64 KiB` 对齐与尺寸取整（`lisuan_gem.c:225-234`）；
#     5. [开机硬件回读日志] `Stage 1B HW init OK` 打印 `gap`、`cf_off`、`cl_base`、`mmio_18034`、`mmio_31801c`；
#        继续保持**开机默认 `debug.lsdrm_cf_enable=0`**，纯单卡安全进桌面后热开验证。
#
#   二、针对 `WindowServer` 40s watchdog（`syncobj WAIT_SUBMIT >5s pid=177 count=1 flags=0x3`）的根因修正与兜底：
#     6. [高 DMA/Syncobj 上限 + 内核栈减负] `ls_render_core.c`：`LS_MAX_DMA_PER_CS` 由 `64` 提至 `1000`
#        （单包 `rb_bytes <= 32,320 B < 32,768 B = LS_RING_SIZE/2`，保持 Linux 64 KiB Ring0 且数学上永不回绕死锁），
#        `LS_MAX_CS_SYNCOBJS` 由 `64` 提至 `256`；`dma_count > 16` 与 `sig_cnt > 16` 改 `zalloc/zfree`，
#        将内核栈占用从 ~7 KiB 降至 < 2 KiB；
#     7. [VPU 分发防误劫持] `lsdrm.cpp` `LS_GF_CS` (`dma_count == 0`) 仅在 `sig_cnt == 0` 且上下文 `rb_index ∈ {3,4,5,6}`
#        （`gf_hw_cmds.h:13-22`）时派发 VPU，杜绝 GFX 空 DMA fence 提交因栈垃圾跳过 `syncobj_bind_signal_batch`；
#     8. [错误可见性 + 5s 二进制兜底] `lsdrm.cpp` 对所有 `LS_GF_CS` 非零错误（含背压失败）限频打印 `rc/pid/ctx/dma_count/sig_cnt/ioc_len`；
#        对 `LS_SYNCOBJ_EVAL_WAIT_SUBMIT` 超过 `5s` 的二进制 syncobj（`!isTimeline`）先无锁排空 Ring0 `last_fence`（上限 2s），
#        标记 signaled 并打日志后返回 `0`，彻底消除 `WindowServer` 40s watchdog 死机。
#
# 依据:
#   1. Linux 官方驱动源码 (`~/Downloads/Lisuan/driver-analysis/patched-src/`):
#      - `lisuan_device.c:450-459` (6-MHB `gap_size = (((vram*4/(22*6))>>20)+1)<<20 = 373 MiB`; 3-MHB `(((vram/(43*3))>>20)+1)<<20`)
#      - `lisuan_device.c:602-638` (`gap_node` 顶置预留先于 `lisuan_init_cf_pool` 执行)
#      - `lisuan_vm.c:662-763` (`lisuan_init_cf_pool`: `cf_size + 1 MiB`, 8 MiB align -> `0x2E4800000`, `cl_base = 0x17240`)
#      - `lisuan_gem.c:225-266` (压缩 VRAM BO 64 KiB 对齐与尺寸取整 + Ring1 `auto_clear`)
#      - `lisuan_drv.c:482,1099-1109` (`gf_hw_mhb_init` -> `gf_map_cf_buffer` -> `gf_pci_mem_config_init`)
#      - `lisuan_context.c:166-190`, `gf_hw_cmds.h:13-22`, `gf_ringbuffer.c:27` (VPU `rb_index` 分发条件与 64 KiB Ring0 布局)
#   2. 官方二进制反汇编 (`libvulkan_gf.so` + `proprietary/{misc,cmds}.dis`):
#      - `libvulkan_gf.so:0x33b0d0..0x33b225` (`resource_c::calc_cl_dpa` + `auto_clear_cmd`: `0x33b218 sub %r13d, %r8d` -> `fill_len = e_dpa - s_dpa`)
#      - `libvulkan_gf.so:0x17a2b8..0x17a2e1` (`submit_command_buffer_cb` 调用 `LS_GF_CS` 后忽略返回值恒返 `0`)
#      - `misc.dis:0x0290` (`gf_hw_mhb_init`: `MMIO 0x18034 = (cl_size << 24) | cl_base = 0x04017240`)
#      - `misc.dis:0x1d70` (`gf_map_cf_buffer`: `0x31801c..0x3b801c |= 0x80000000`)
#   3. 离线逐字节校验与全量回归门禁通过:
#      - `ls-drm/verify_hw_primitives`: 40 PASSED, 0 FAILED；
#      - `ls-drm/test_render_core_offline`: CHECK A~O 全部 PASS（0 failures），含 `CHECK N`（CF gap=373MiB / 0x2e4800000 /
#        MMIO 0x18034=0x04017240 / DPA 264,528,2112 B / 延迟回收 FIFO）与 `CHECK O`（`dma_count=200 + sig_cnt=128` 堆路径、
#        6 次连续 `dma_count=1000` 64 KiB 环零回绕死锁、`ctx_rb=0/3/5` 校验）。
#
# 风险等级：[极低登录风险 / 低开启风险] 开机默认 `debug.lsdrm_cf_enable=0`，纯单卡登录与 1.3.19/1.3.20 等价；
#          进桌面后先检查内核日志确认 `mmio_18034=0x04017240`，再 `sudo sysctl -w debug.lsdrm_cf_enable=1` 实测。
# 回退：
#   1) 毫秒级在线关闭：`sudo sysctl -w debug.lsdrm_cf_enable=0`；
#   2) 启动级急停：OpenCore boot-args 加 `-lscfoff`；
#   3) 完整版本回退：恢复 `/Library/KernelCollections/LsKexts-bak-*` 与 `AuxiliaryKernelExtensions.kc.bak-*` 并冷启动。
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

if [ "$DRM_VER" != "1.3.21" ]; then
    echo "!!! 版本不匹配：期望 LsDRM=1.3.21，实际 ${DRM_VER}" >&2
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
echo "开机后核对与实测验收："
echo "  1) 核对版本与 UUID（期望 LsDRM 1.3.21 [${DRM_UUID}]）："
echo "     kmutil showloaded --list-only | grep -E 'LsDRM|LsAccel|LsGopFB'"
echo "  2) 核对开机 MMIO 回读（期望 gap=373MiB off=0x2e4800000 cl_base=0x17240 mmio_18034=0x04017240 mmio_31801c=0x8xxxxxxx）："
echo "     /usr/bin/log show --last 10m --predicate 'eventMessage CONTAINS \"Stage 1B HW init OK\"'"
echo "  3) 热开 CF/DCC 实测："
echo "     sudo sysctl -w debug.lsdrm_cf_enable=1"
echo "  4) 核对计数器（期望 cf_allocs>0, cf_clears>0, cf_fails=0, reset_count=0）："
echo "     sysctl debug.lsdrm_cf_enable debug.lsdrm_cf_allocs debug.lsdrm_cf_active debug.lsdrm_cf_cells_used debug.lsdrm_cf_clears debug.lsdrm_cf_fails debug.lsdrm_reset_count"

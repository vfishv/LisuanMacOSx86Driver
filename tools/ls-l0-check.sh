#!/bin/bash
# ls-l0-check.sh — Lisuan 卡插回后的只读体检（L0a → L0c + 环境快照）
#
# 依据：REF-MAP Y-75 §五（L0a/L0b/L0c 判据）、Y-74 §三（实例计数用 IOKitDiagnostics）、
#       Y-76（AGDP board-id 对照）、Y-72 §四（WS 准入候选）、Y-73（CA::OGL::SW 判据）
#
# 性质：**纯只读**。不写任何文件、不加载/卸载 kext、不碰硬件。
# 用法：bash tools/ls-l0-check.sh
#      bash tools/ls-l0-check.sh > /tmp/l0-$(date +%H%M).txt   # 留档

set -u
hr() { printf '%s\n' "------------------------------------------------------------"; }
say() { printf '%-34s %s\n' "$1" "$2"; }

echo "Lisuan L0 体检  $(date '+%Y-%m-%d %H:%M:%S')"
echo "机型 $(sw_vers -productVersion) / $(system_profiler SPHardwareDataType 2>/dev/null | awk -F': ' '/Model Identifier/{print $2}')"
hr

# ---------- L0a 设备是否被枚举 ----------
echo "[L0a] 设备枚举（必须 > 0，否则后面全部无意义）"
PCI=$(ioreg -p IOService -w0 -l 2>/dev/null | grep -c "pci4c54")
say "pci4c54 命中行数" "$PCI"
ioreg -p IOService -w0 -l 2>/dev/null | grep -o "pci4c54,[0-9a-f]*" | sort -u | sed 's/^/   /'
if [ "$PCI" -eq 0 ]; then
  echo "   >>> L0a 不成立：卡不在机器里或没枚举。插卡/换槽/查供电后再来。"
else
  echo "   >>> L0a OK"
fi
hr

# ---------- 设备在系统里的样子 ----------
if [ "$PCI" -gt 0 ]; then
  echo "[设备] SPDisplays 摘要"
  system_profiler SPDisplaysDataType 2>/dev/null | grep -E "Chipset Model|VRAM|Metal|Resolution" | sed 's/^/   /'
  hr
fi

# ---------- L0b / L0c 实例计数（IOKitDiagnostics，不是 ioreg -c） ----------
echo "[L0b/L0c] 类实例数（来源 IOKitDiagnostics.Classes —— 对 IOUserClient 也有效）"
ioreg -l 2>/dev/null | grep -o '"Ls[A-Za-z]*"=[0-9]*' | sort -u | sed 's/^/   /'
LSGPU=$(ioreg -l 2>/dev/null | grep -o '"LsGpu"=[0-9]*' | head -1 | cut -d= -f2)
LSACC=$(ioreg -l 2>/dev/null | grep -o '"LsAccel"=[0-9]*' | head -1 | cut -d= -f2)
say "LsGpu" "${LSGPU:-0}"
say "LsAccel" "${LSACC:-0}"
# Y-95 §四：notouch 档 LsGpu::probe 首句 return NULL ⇒ LsGpu=0 是正确形态，不是 attach 失败。
# 正确判据：LsAccel ≥ 1 即 accel 已 attach；LsGpu 只在非 notouch 档才有意义。
if [ -n "${LSACC:-}" ] && [ "${LSACC:-0}" -ge 1 ]; then
  echo "   >>> L0b/L0c OK：accel 已 attach（LsAccel=${LSACC}）"
else
  echo "   >>> L0c 不过：accel 未 arm（查闸门与准入）"
fi
if [ -n "${LSGPU:-}" ] && [ "${LSGPU:-0}" -eq 0 ]; then
  echo "   （LsGpu=0：notouch 档正常形态，见 Y-95 §四；非 notouch 档才需查）"
fi
hr

# ---------- kext 加载状态 ----------
echo "[kext] 加载与版本"
KEXTVER=$(defaults read /Library/Extensions/LsGpu.kext/Contents/Info CFBundleVersion 2>/dev/null || echo "未安装")
say "磁盘版本 /Library/Extensions" "$KEXTVER"
LOADED=$(kextstat 2>/dev/null | grep -i "lsgpu" | head -3)
if [ -n "$LOADED" ]; then printf '%s\n' "$LOADED" | sed 's/^/   /'; else echo "   kextstat: 未加载"; fi
kmutil showloaded --list-only 2>/dev/null | grep -i lsgpu | sed 's/^/   auxkc: /'
hr

# ---------- 加速器在 IO 注册表里的类名清单 ----------
echo "[L2 参照] 加速器类名清单（AMD 真加速桌面参照：2DContext 8 / Surface 20）"
ioreg -c IOAccelerator 2>/dev/null | grep -o "<class [^,]*" | sed 's/<class //' | grep -i "accel" | sort | uniq -c | sort -rn | sed 's/^/   /'
echo "   ---- Ls* 类（我们的）----"
ioreg -c IOAccelerator 2>/dev/null | grep -o "<class [^,]*" | sed 's/<class //' | grep -i "^Ls" | sort | uniq -c | sed 's/^/   /'
echo "   （上面 Ls* 若为空 = 我们的加速器没进 registry）"
hr

# ---------- 环境快照（AGDP / boot-args / 闸门） ----------
echo "[环境] 准入相关的四个变量"
say "SMBIOS model" "$(ioreg -l 2>/dev/null | grep -o '"model" = <"[^"]*">' | head -1 | sed 's/.*<"//; s/">//')"
say "board-id" "$(ioreg -l 2>/dev/null | grep -o '"board-id" = <"[^"]*">' | head -1 | sed 's/.*<"//; s/">//')"
say "boot-args" "$(nvram boot-args 2>/dev/null | sed 's/^boot-args[[:space:]]*//')"
say "ls-trial" "$(cat /var/db/ls-trial 2>/dev/null || echo 无)"
ls -la /var/db/ls-guard* 2>/dev/null | sed 's/^/   guard: /' || true
echo "   AGDP ConfigMap 是否含本机 board-id："
BID=$(ioreg -l 2>/dev/null | grep -o '"board-id" = <"[^"]*">' | head -1 | sed 's/.*<"//; s/">//')
if [ -n "${BID:-}" ]; then
  if plutil -p /System/Library/Extensions/AppleGraphicsControl.kext/Contents/PlugIns/AppleGraphicsDevicePolicy.kext/Contents/Info.plist 2>/dev/null | grep -q "$BID"; then
    echo "     命中 -> $(plutil -p /System/Library/Extensions/AppleGraphicsControl.kext/Contents/PlugIns/AppleGraphicsDevicePolicy.kext/Contents/Info.plist 2>/dev/null | grep "$BID" | head -1)"
  else
    echo "     未命中（$BID 不在 24 项 ConfigMap 里，见 Y-76）"
  fi
fi
hr

# ---------- WS 后端：是不是还在软件光栅化 ----------
echo "[L3] WindowServer 后端（Y-73 判据）"
D=/Library/Logs/DiagnosticReports
LATEST=$(ls -t "$D"/WindowServer_*.cpu_resource.diag 2>/dev/null | head -1)
if [ -n "$LATEST" ]; then
  say "最新 CPU 报告" "$(basename "$LATEST")"
  say "其中 CA::OGL::SW 命中" "$(grep -c "CA::OGL::SW" "$LATEST" 2>/dev/null)"
  echo "   （0 = 已换后端；>0 = 仍软件光栅化）"
else
  echo "   无 cpu_resource.diag"
fi

echo
echo "判读顺序（死的）：L0a > L0b > L0c > L1 探针 > L2 类名 > L3 WS 后端。"
echo "L0a 不过，后面的数字都不代表任何事。"

#!/bin/bash
#
# 为 DELL U2725QE (VendorID=0x10ac, ProductID=0x4362) 启用 macOS 原生 4K HiDPI 缩放档位
#   - 1920x1080 (HiDPI, 3840x2160 整数 2x Retina)
#   - 2304x1296 (HiDPI, 4608x2592)
#   - 2560x1440 (HiDPI, 5120x2880, 27" 4K 推荐档)
#   - 3008x1692 (HiDPI, 6016x3384)
#
# 风险等级：[极低风险] 仅写入 /Library/Displays/Contents/Resources/Overrides/，不修改任何 kext。
# 生效方式：注销重登（或拔插一下 DELL 显示器 DP 线）即可在“系统设置 -> 显示器”看到 HiDPI 档位。
# 卸载回退：sudo bash tools/enable-dell-u2725qe-hidpi.sh --uninstall
set -euo pipefail

if [ "$(/usr/bin/id -u)" != "0" ]; then
    echo "需要 root：sudo bash $0" >&2
    exit 1
fi

DIR="/Library/Displays/Contents/Resources/Overrides/DisplayVendorID-10ac"
PLIST="${DIR}/DisplayProductID-4362"

if [ "${1:-}" = "--uninstall" ]; then
    rm -f "$PLIST"
    echo "已移除 DELL U2725QE HiDPI 覆盖文件：$PLIST（注销重登后生效）"
    exit 0
fi

mkdir -p "$DIR"

/usr/bin/python3 - "$PLIST" << 'PYEOF'
import plistlib, struct, sys

# (logical_w, logical_h) -> macOS scale-resolutions expects backing 2x (w*2, h*2) with flags (1, 0x00200000)
modes = [
    (1920, 1080),
    (2304, 1296),
    (2560, 1440),
    (3008, 1692),
]

scale_res = []
for w, h in modes:
    scale_res.append(struct.pack(">IIII", w * 2, h * 2, 1, 0x00200000))
    scale_res.append(struct.pack(">IIII", w, h, 1, 0x00200000))

data = {
    "DisplayProductName": "DELL U2725QE",
    "DisplayVendorID": 0x10ac,
    "DisplayProductID": 0x4362,
    "scale-resolutions": scale_res,
}

with open(sys.argv[1], "wb") as f:
    plistlib.dump(data, f, fmt=plistlib.FMT_XML)
PYEOF

chown root:wheel "$PLIST"
chmod 644 "$PLIST"
plutil -lint "$PLIST"

defaults write /Library/Preferences/com.apple.windowserver DisplayResolutionEnabled -bool true

echo "=== DELL U2725QE 4K HiDPI 已配置完成 ==="
echo "  配置文件：$PLIST"
echo "  生效方式：注销重登（或拔插 DELL U2725QE 的 DP 线）后，在“系统设置 -> 显示器 -> DELL U2725QE”选择 2560x1440 (HiDPI) 或 1920x1080 (HiDPI)。"
echo "  回退命令：sudo bash $0 --uninstall"

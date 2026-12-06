#!/bin/bash
#
# Lisuan LX 7G100 macOS 15 (x86_64) Release Uninstaller
# Usage: sudo bash ./uninstall.sh
set -euo pipefail

if [ "$(/usr/bin/id -u)" != "0" ]; then
    echo "ERROR: Please run as root: sudo bash $0" >&2
    exit 1
fi

STAMP=$(date +%Y%m%d-%H%M%S)
echo "=== Uninstalling Lisuan LX 7G100 macOS 15 Driver ==="

rm -rf /Library/GPUBundles/NVMTLDriver.bundle \
       /Library/GPUBundles/nvmtl \
       /Library/GPUBundles/nvmtl-allow.txt \
       /Applications/LisuanMonitor.app

for k in LsDRM.kext LsGopFB.kext LsAudio.kext LsAccel.kext; do
    rm -rf "/Library/Extensions/$k"
done

TARGET=/Library/KernelCollections/AuxiliaryKernelExtensions.kc
if [ -f "$TARGET" ]; then
    cp -p "$TARGET" "${TARGET}.pre-uninstall-${STAMP}"
    echo "Backed up AuxKC -> ${TARGET}.pre-uninstall-${STAMP}"
fi

KERNEL=/System/Library/Kernels/kernel
BOOTKC=/System/Library/KernelCollections/BootKernelExtensions.kc
SYSKC=/System/Library/KernelCollections/SystemKernelExtensions.kc
TMPKC="/tmp/AuxKC-clean-${STAMP}.kc"

kmutil create -n aux --no-variant-extension -z --force \
    -k "$KERNEL" -B "$BOOTKC" -S "$SYSKC" \
    -r /Library/Extensions -A "$TMPKC"

mv "$TMPKC" "$TARGET"
chown root:wheel "$TARGET"
chmod 644 "$TARGET"

echo "✅ Lisuan driver removed and AuxKC rebuilt. Please shut down and reboot."

#!/bin/bash
# Run kudacc-vk parity suite strictly on headless AMD Radeon RX 6600 (MoltenVK).
# Zero contact with Lisuan 7G100 desktop GPU!
set -euo pipefail
DIR="$(cd "$(dirname "$0")" && pwd)"
export VK_ICD_FILENAMES="/usr/local/etc/vulkan/icd.d/MoltenVK_icd.json"
export KUDA_VK_DEVICE="RX 6600"
exec "$DIR/test_kuda_vk" "$DIR/ops_vk.kfatbin" "$@"

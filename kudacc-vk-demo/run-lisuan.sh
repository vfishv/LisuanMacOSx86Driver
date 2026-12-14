#!/bin/bash
# Run the exact same kudacc-compiled ops_vk.kfatbin on Lisuan 7G100 via native Vulkan ICD!
set -euo pipefail
DIR="$(cd "$(dirname "$0")" && pwd)"
export VK_ICD_FILENAMES="/Library/GPUBundles/nvmtl/lisuan_icd.json"
export KUDA_VK_DEVICE="7G100"
exec "$DIR/test_kuda_vk" "$DIR/ops_vk.kfatbin" "$@"

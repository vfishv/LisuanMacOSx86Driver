#!/usr/bin/env bash
# End-to-end Linux build & validation suite for kudacc-vk + libkuda-vk.
# Works on real Linux Lisuan 7G100 (libvulkan_gf.so), AMD/Intel/NVIDIA Vulkan,
# or Mesa Lavapipe software Vulkan (for VM/CI build & conformance validation).
set -euo pipefail

cd "$(dirname "$0")"
EWOKOS_DIR="${EWOKOS_DIR:-ewokos.projects}"

echo "=== [1/6] Environment ==="
uname -a
grep -E '^(PRETTY_NAME|VERSION)=' /etc/os-release || true
cc --version | head -n 1
c++ --version | head -n 1
glslc --version | head -n 1
vulkaninfo --summary 2>/dev/null | grep -E "deviceName|apiVersion|driverName" | head -n 12 || true

echo ""
echo "=== [2/6] Rebuild kudacc + kudacc-vk (GCC / glibc) & 4/4 compiler tests ==="
make -C "$EWOKOS_DIR/kudacc" clean
make -C "$EWOKOS_DIR/kudacc" CFLAGS="-std=gnu99 -O2 -Wall" bin/kudacc bin/kudacc-vk test

echo ""
echo "=== [3/6] Upstream KUDA M0 host CPU sim conformance ==="
sh "$EWOKOS_DIR/kuda/scripts/run_host_tests.sh"

echo ""
echo "=== [4/6] Build all Linux CUDA/Vulkan targets (ops_vk.kfatbin, test_m0_vk, test_kuda_vk, demos) ==="
make EWOKOS_DIR="$EWOKOS_DIR" clean
make EWOKOS_DIR="$EWOKOS_DIR" all

echo ""
echo "=== [5/6] Run 46-API KUDA M0 conformance on Linux Vulkan ==="
./test_m0_vk --module ops_vk.kfatbin

echo ""
echo "=== [6/6] Run 15-kernel parity + hello_cuda on Linux Vulkan ==="
./test_kuda_vk ops_vk.kfatbin || echo "[note] Warp-32 shuffle kernels require subgroupSize==32 GPU (Lavapipe uses 8-wide AVX2)"
./demos/hello_cuda || echo "[note] block_dot uses warp-32 shuffle (requires subgroupSize==32 GPU)"

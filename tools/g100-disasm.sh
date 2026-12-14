#!/usr/bin/env bash
# g100-disasm.sh - Pure-offline Lisuan 7G100 TrueGPU ISA compiler & disassembler.
#
# Accepts a GLSL compute shader (.comp/.glsl), SPIR-V (.spv), or raw 128-bit
# 7G100 machine code (.bin) and prints official TrueGPU assembly plus a CRF
# register-pressure / hardware occupancy summary. Zero GPU or kernel access!
#
# Usage:
#   tools/g100-disasm.sh <shader.comp|shader.spv|code.bin> [nbindings=4] [pc_bytes=64] [spec_bx,by,bz]
set -euo pipefail

if [ $# -lt 1 ]; then
    echo "Usage: $0 <shader.comp|shader.spv|code.bin> [nbindings=4] [pc_bytes=64] [spec_bx,by,bz]" >&2
    exit 2
fi

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
BUILD_DIR="$SCRIPT_DIR/build"
mkdir -p "$BUILD_DIR"

SPV2G100="$BUILD_DIR/spv2g100"
PE_ASMLANG="$BUILD_DIR/pe_asmlang"

if [ ! -x "$SPV2G100" ] || [ "$SCRIPT_DIR/spv2g100.c" -nt "$SPV2G100" ]; then
    VK_INC=""
    for d in /usr/local/Cellar/vulkan-headers/*/include /usr/local/include /opt/homebrew/include; do
        if [ -f "$d/vulkan/vulkan.h" ]; then VK_INC="$d"; break; fi
    done
    if [ -z "$VK_INC" ]; then
        echo "error: vulkan/vulkan.h not found" >&2
        exit 1
    fi
    clang -O2 -I"$VK_INC" "$SCRIPT_DIR/spv2g100.c" -o "$SPV2G100"
fi

if [ ! -x "$PE_ASMLANG" ] || [ "$SCRIPT_DIR/pe_asmlang.c" -nt "$PE_ASMLANG" ]; then
    clang -O2 "$SCRIPT_DIR/pe_asmlang.c" -o "$PE_ASMLANG"
fi

INPUT="$1"
NBIND="${2:-4}"
PC_BYTES="${3:-64}"
SPEC="${4:-}"

TMPDIR_WORK="$(mktemp -d "${TMPDIR:-/tmp}/g100disasm.XXXXXX")"
trap 'rm -rf "$TMPDIR_WORK"' EXIT

case "$INPUT" in
    *.comp|*.glsl)
        SPV="$TMPDIR_WORK/shader.spv"
        BIN="$TMPDIR_WORK/shader.bin"
        glslc --target-env=vulkan1.3 -O "$INPUT" -o "$SPV"
        if [ -n "$SPEC" ]; then
            "$SPV2G100" "$SPV" "$BIN" "$NBIND" "$PC_BYTES" "$SPEC"
        else
            "$SPV2G100" "$SPV" "$BIN" "$NBIND" "$PC_BYTES"
        fi
        ;;
    *.spv)
        BIN="$TMPDIR_WORK/shader.bin"
        if [ -n "$SPEC" ]; then
            "$SPV2G100" "$INPUT" "$BIN" "$NBIND" "$PC_BYTES" "$SPEC"
        else
            "$SPV2G100" "$INPUT" "$BIN" "$NBIND" "$PC_BYTES"
        fi
        ;;
    *.bin)
        BIN="$INPUT"
        ;;
    *)
        echo "error: unsupported extension (expected .comp, .glsl, .spv, or .bin): $INPUT" >&2
        exit 2
        ;;
esac

ASM="$TMPDIR_WORK/out.asm"
"$PE_ASMLANG" -q "$BIN" > "$ASM"
cat "$ASM"

python3 - "$ASM" <<'PY' >&2
import re, sys
from collections import Counter
txt = open(sys.argv[1]).read()
ops = Counter()
max_r = -1
n_insns = 0
for line in txt.splitlines():
    m = re.match(r"\s*0x[0-9a-fA-F]{4}\s+0x[0-9a-fA-F]{16}\s+0x[0-9a-fA-F]{16}\s+(.*)", line)
    if not m:
        continue
    n_insns += 1
    rest = m.group(1).strip()
    if rest.startswith("@"):
        _, rest = rest.split(None, 1)
    toks = rest.split(None, 1)
    base = toks[0].split(".")[0]
    ops[base] += 1
    for rm in re.finditer(r"\br(\d+)\b", rest):
        v = int(rm.group(1))
        if v > max_r:
            max_r = v
crfs = max_r + 1 if max_r >= 0 else 0
aligned = ((crfs + 3) // 4) * 4 if crfs > 3 else 4
occ = 8 if crfs <= 3 else (1 if aligned > 256 else min(8, 256 // aligned))
top = ", ".join(f"{k}:{v}" for k, v in ops.most_common(6))
print(f"[g100-disasm] insns={n_insns} ({n_insns*16} B) | max_r=r{max_r} (CRFs={crfs}, occ={occ}/8 warps = {occ*12.5:.1f}%) | top: {top}")
PY

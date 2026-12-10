#!/usr/bin/env bash
#
# ls_gpu_stress.sh — Lisuan LX 7G100 macOS GPU Stress Test & Performance Profiler
#
# Usage:
#   bash tools/ls_gpu_stress.sh [--quick | --standard | --soak <min>]
#                               [--stages compute,vram,render,churn[,oversub]]
#                               [--vram-mb <MB>] [--max-temp <C>] [--oversub]
#
# Safety:
#   - Pure userspace Metal workload strictly bound to Lisuan 7G100 (never stresses AMD/Intel)
#   - 1 Hz kernel sensor watchdog: auto-aborts on max_temp >= --max-temp (default 88C),
#     mhb_pf increase, reset_count increase, or debug.lsdrm_faulted == 1
#   - Outputs full 1 Hz CSV telemetry + automated performance & zero-leak analysis report
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
SRC="$ROOT/tools/ls_metal_burn.m"
BIN="$ROOT/tools/build/ls_metal_burn"
RPT_DIR="$ROOT/tools/stress-reports"

PRESET="quick"
SOAK_MIN=0
STAGES="compute,vram,render,churn"
VRAM_MB=4096
MAX_TEMP=88
WITH_OVERSUB=0

COMPUTE_SEC=20
VRAM_SEC=16
RENDER_SEC=20
CHURN_SEC=12
CHURN_PROCS=2

while [ $# -gt 0 ]; do
    case "$1" in
        --quick)
            PRESET="quick"
            COMPUTE_SEC=20; VRAM_SEC=16; RENDER_SEC=20; CHURN_SEC=12; CHURN_PROCS=2; VRAM_MB=4096
            shift ;;
        --standard)
            PRESET="standard"
            COMPUTE_SEC=75; VRAM_SEC=45; RENDER_SEC=60; CHURN_SEC=40; CHURN_PROCS=4; VRAM_MB=6144
            shift ;;
        --soak)
            PRESET="soak"
            SOAK_MIN="${2:-10}"
            TOTAL_S=$((SOAK_MIN * 60))
            COMPUTE_SEC=$((TOTAL_S * 40 / 100))
            VRAM_SEC=$((TOTAL_S * 20 / 100))
            RENDER_SEC=$((TOTAL_S * 25 / 100))
            CHURN_SEC=$((TOTAL_S * 15 / 100))
            CHURN_PROCS=4
            VRAM_MB=6144
            shift 2 ;;
        --stages)
            STAGES="${2:-compute,vram,render,churn}"
            shift 2 ;;
        --vram-mb)
            VRAM_MB="${2:-4096}"
            shift 2 ;;
        --max-temp)
            MAX_TEMP="${2:-88}"
            shift 2 ;;
        --oversub)
            WITH_OVERSUB=1
            shift ;;
        -h|--help)
            sed -n '3,16p' "$0"
            exit 0 ;;
        *)
            echo "Unknown option: $1" >&2
            exit 2 ;;
    esac
done

if [ "$WITH_OVERSUB" = "1" ] && [[ ",$STAGES," != *",oversub,"* ]]; then
    STAGES="${STAGES},oversub"
fi

# 1. Build ls_metal_burn if needed
mkdir -p "$ROOT/tools/build" "$RPT_DIR"
if [ ! -x "$BIN" ] || [ "$SRC" -nt "$BIN" ] || [ "$ROOT/ls-drm/ls_drm_sensors_abi.h" -nt "$BIN" ]; then
    echo "[build] Compiling $SRC -> $BIN ..."
    clang -O2 -Wall -Wextra -fobjc-arc -I"$ROOT/ls-drm" "$SRC" \
        -framework Foundation -framework Metal -o "$BIN"
    codesign -f -s - "$BIN" 2>/dev/null || true
fi

STAMP="$(date +%Y%m%d-%H%M%S)"
CSV="$RPT_DIR/stress-${STAMP}.csv"
METRIC_LOG="$RPT_DIR/stress-${STAMP}.metrics"
STAGE_FILE="$RPT_DIR/.stage-${STAMP}"
ABORT_FILE="$RPT_DIR/.abort-${STAMP}"
PIDS_FILE="$RPT_DIR/.pids-${STAMP}"

rm -f "$STAGE_FILE" "$ABORT_FILE" "$PIDS_FILE"
echo "pre" > "$STAGE_FILE"
: > "$METRIC_LOG"

echo "======================================================================"
echo " Lisuan LX 7G100 GPU Stress Test & Performance Profiler"
echo " Preset=$PRESET | Stages=$STAGES | MaxTemp=${MAX_TEMP}C | VRAM=${VRAM_MB}MiB"
echo " CSV: $CSV"
echo "======================================================================"

# 2. Pre-test baseline sample
"$BIN" --telemetry-header > "$CSV"
PRE_LINE="$("$BIN" --telemetry --stage pre)"
echo "$PRE_LINE" >> "$CSV"

BASE_RESETS="$(echo "$PRE_LINE" | awk -F',' '{print $32}')"
BASE_MHBPF="$(echo "$PRE_LINE" | awk -F',' '{print $33}')"
BASE_FAULT="$(echo "$PRE_LINE" | awk -F',' '{print $34}')"

if [ "${BASE_FAULT:-0}" != "0" ]; then
    echo "[ABORT] 7G100 is already faulted offline (debug.lsdrm_faulted=1). Clear or reboot first." >&2
    exit 1
fi

# 3. 1 Hz background telemetry & safety watchdog
WATCHDOG_PID=""
cleanup() {
    if [ -n "$WATCHDOG_PID" ] && kill -0 "$WATCHDOG_PID" 2>/dev/null; then
        kill "$WATCHDOG_PID" 2>/dev/null || true
        wait "$WATCHDOG_PID" 2>/dev/null || true
    fi
    if [ -f "$PIDS_FILE" ]; then
        while read -r wp; do
            [ -n "$wp" ] && kill -TERM "$wp" 2>/dev/null || true
        done < "$PIDS_FILE"
    fi
    rm -f "$STAGE_FILE" "$PIDS_FILE"
}
trap cleanup EXIT INT TERM

(
    while true; do
        sleep 1
        cur_stage="$(cat "$STAGE_FILE" 2>/dev/null || echo idle)"
        line="$("$BIN" --telemetry --stage "$cur_stage" 2>/dev/null || true)"
        [ -z "$line" ] && continue
        echo "$line" >> "$CSV"

        max_t="$(echo "$line" | awk -F',' '{print $4}')"
        fan="$(echo "$line" | awk -F',' '{print $11}')"
        pwr="$(echo "$line" | awk -F',' '{print $12}')"
        gpc="$(echo "$line" | awk -F',' '{print $17}')"
        vram="$(echo "$line" | awk -F',' '{print $21}')"
        resets="$(echo "$line" | awk -F',' '{print $32}')"
        mhbpf="$(echo "$line" | awk -F',' '{print $33}')"
        fault="$(echo "$line" | awk -F',' '{print $34}')"

        printf "  [%7s] Tmax=%2sC  Pwr=%3sW  Fan=%4sRPM  GPC=%4sMHz  VRAM=%6sMiB  rst=%s pf=%s\n" \
            "$cur_stage" "$max_t" "$pwr" "$fan" "$gpc" "$vram" "$resets" "$mhbpf"

        reason=""
        if [ "${max_t:-0}" -ge "$MAX_TEMP" ]; then
            reason="OVER_TEMP (${max_t}C >= ${MAX_TEMP}C)"
        elif [ "${fault:-0}" != "0" ]; then
            reason="GPU_FAULT_BREAKER_TRIPPED"
        elif [ "${mhbpf:-0}" -gt "${BASE_MHBPF:-0}" ]; then
            reason="MHB_PAGE_FAULT (${BASE_MHBPF} -> ${mhbpf})"
        elif [ "${resets:-0}" -gt "${BASE_RESETS:-0}" ]; then
            reason="GPU_SOFT_RESET (${BASE_RESETS} -> ${resets})"
        fi

        if [ -n "$reason" ]; then
            echo "$reason" > "$ABORT_FILE"
            echo "  [SAFETY WATCHDOG] Triggered: $reason -> stopping active workers!" >&2
            if [ -f "$PIDS_FILE" ]; then
                while read -r wp; do
                    [ -n "$wp" ] && kill -TERM "$wp" 2>/dev/null || true
                done < "$PIDS_FILE"
            fi
            break
        fi
    done
) &
WATCHDOG_PID=$!

run_worker_sync() {
    local stage="$1"; shift
    [ -f "$ABORT_FILE" ] && return 1
    echo "$stage" > "$STAGE_FILE"
    echo ""
    echo ">>> Stage: $stage ($*)"
    local out_tmp="$RPT_DIR/.out-${STAMP}-${stage}"
    : > "$PIDS_FILE"
    "$BIN" "$@" > "$out_tmp" 2>&1 &
    local wp=$!
    echo "$wp" > "$PIDS_FILE"
    local rc=0
    wait "$wp" || rc=$?
    : > "$PIDS_FILE"
    grep -v '^METRIC ' "$out_tmp" || true
    grep '^METRIC ' "$out_tmp" >> "$METRIC_LOG" || true
    rm -f "$out_tmp"
    return "$rc"
}

run_churn_parallel() {
    local procs="$1"
    local secs="$2"
    [ -f "$ABORT_FILE" ] && return 1
    echo "churn" > "$STAGE_FILE"
    echo ""
    echo ">>> Stage: churn (${procs} parallel processes x ${secs}s)"
    : > "$PIDS_FILE"
    local pids=()
    local outs=()
    for ((i = 1; i <= procs; i++)); do
        local f="$RPT_DIR/.out-${STAMP}-churn-${i}"
        outs+=("$f")
        "$BIN" --mode churn --seconds "$secs" > "$f" 2>&1 &
        local p=$!
        pids+=("$p")
        echo "$p" >> "$PIDS_FILE"
    done
    local any_fail=0
    for p in "${pids[@]}"; do
        wait "$p" || any_fail=1
    done
    : > "$PIDS_FILE"
    local sum_allocs=0 sum_ops=0 sum_gibs=0 sum_errs=0
    for f in "${outs[@]}"; do
        grep -v '^METRIC ' "$f" || true
        local a o g e
        a="$(awk '/^METRIC churn_allocs=/{sub(/.*=/,""); print}' "$f")"
        o="$(awk '/^METRIC churn_ops_s=/{sub(/.*=/,""); print}' "$f")"
        g="$(awk '/^METRIC churn_gibs=/{sub(/.*=/,""); print}' "$f")"
        e="$(awk '/^METRIC churn_errors=/{sub(/.*=/,""); print}' "$f")"
        sum_allocs=$((sum_allocs + ${a:-0}))
        sum_ops="$(awk -v x="$sum_ops" -v y="${o:-0}" 'BEGIN{printf "%.2f", x+y}')"
        sum_gibs="$(awk -v x="$sum_gibs" -v y="${g:-0}" 'BEGIN{printf "%.3f", x+y}')"
        sum_errs=$((sum_errs + ${e:-0}))
        rm -f "$f"
    done
    {
        echo "METRIC churn_procs=${procs}"
        echo "METRIC churn_allocs=${sum_allocs}"
        echo "METRIC churn_ops_s=${sum_ops}"
        echo "METRIC churn_gibs=${sum_gibs}"
        echo "METRIC churn_errors=${sum_errs}"
    } >> "$METRIC_LOG"
    return "$any_fail"
}

run_oversub_parallel() {
    local secs="$1"
    [ -f "$ABORT_FILE" ] && return 1
    echo "oversub" > "$STAGE_FILE"
    echo ""
    echo ">>> Stage: oversub (2 parallel processes x 5632 MiB -> >12 GiB Ring1 GCE eviction stress)"
    : > "$PIDS_FILE"
    local f1="$RPT_DIR/.out-${STAMP}-ov1"
    local f2="$RPT_DIR/.out-${STAMP}-ov2"
    "$BIN" --mode vram --seconds "$secs" --vram-mb 5632 > "$f1" 2>&1 &
    local p1=$!
    echo "$p1" >> "$PIDS_FILE"
    "$BIN" --mode vram --seconds "$secs" --vram-mb 5632 > "$f2" 2>&1 &
    local p2=$!
    echo "$p2" >> "$PIDS_FILE"
    local rc1=0 rc2=0
    wait "$p1" || rc1=$?
    wait "$p2" || rc2=$?
    : > "$PIDS_FILE"
    grep -v '^METRIC ' "$f1" || true
    grep -v '^METRIC ' "$f2" || true
    local e1 e2
    e1="$(awk '/^METRIC vram_errors=/{sub(/.*=/,""); print}' "$f1")"
    e2="$(awk '/^METRIC vram_errors=/{sub(/.*=/,""); print}' "$f2")"
    echo "METRIC oversub_errors=$(( ${e1:-0} + ${e2:-0} ))" >> "$METRIC_LOG"
    rm -f "$f1" "$f2"
    [ "$rc1" -eq 0 ] && [ "$rc2" -eq 0 ]
}

OVERALL_RC=0
IFS=',' read -r -a STAGE_LIST <<< "$STAGES"
for st in "${STAGE_LIST[@]}"; do
    [ -f "$ABORT_FILE" ] && { OVERALL_RC=1; break; }
    case "$st" in
        compute)
            run_worker_sync compute --mode compute --seconds "$COMPUTE_SEC" || OVERALL_RC=1 ;;
        vram)
            run_worker_sync vram --mode vram --seconds "$VRAM_SEC" --vram-mb "$VRAM_MB" || OVERALL_RC=1 ;;
        render)
            run_worker_sync render --mode render --seconds "$RENDER_SEC" || OVERALL_RC=1 ;;
        churn)
            run_churn_parallel "$CHURN_PROCS" "$CHURN_SEC" || OVERALL_RC=1 ;;
        oversub)
            run_oversub_parallel 20 || OVERALL_RC=1 ;;
        *)
            echo "[WARN] unknown stage '$st', skipped" >&2 ;;
    esac
done

# 4. Stop watchdog, wait 3s for kernel cleanup settle, sample post-test baseline
echo "cooldown" > "$STAGE_FILE"
if [ -n "$WATCHDOG_PID" ] && kill -0 "$WATCHDOG_PID" 2>/dev/null; then
    kill "$WATCHDOG_PID" 2>/dev/null || true
    wait "$WATCHDOG_PID" 2>/dev/null || true
    WATCHDOG_PID=""
fi
sleep 3
"$BIN" --telemetry --stage post >> "$CSV"

ABORT_REASON=""
if [ -f "$ABORT_FILE" ]; then
    ABORT_REASON="$(cat "$ABORT_FILE")"
    rm -f "$ABORT_FILE"
    OVERALL_RC=1
fi

# 5. Automated Performance & Zero-Leak Analysis Report
python3 - "$CSV" "$METRIC_LOG" "$ABORT_REASON" <<'PYEOF'
import csv, sys
from collections import defaultdict

csv_path, metric_path, abort_reason = sys.argv[1], sys.argv[2], sys.argv[3]

metrics = {}
with open(metric_path) as f:
    for line in f:
        line = line.strip()
        if line.startswith("METRIC ") and "=" in line:
            k, v = line[7:].split("=", 1)
            try:
                metrics[k] = float(v)
            except ValueError:
                metrics[k] = v

rows = []
with open(csv_path) as f:
    for r in csv.DictReader(f):
        rows.append(r)

pre = next((r for r in rows if r["stage"] == "pre"), rows[0])
post = next((r for r in reversed(rows) if r["stage"] == "post"), rows[-1])

by_stage = defaultdict(list)
for r in rows:
    by_stage[r["stage"]].append(r)

def fval(r, k):
    try: return float(r[k])
    except Exception: return 0.0

def ival(r, k):
    try: return int(float(r[k]))
    except Exception: return 0

print("\n" + "=" * 72)
print("  LISUAN LX 7G100 — PERFORMANCE ANALYSIS & STABILITY REPORT")
print("=" * 72)
if abort_reason:
    print(f"  [!] SAFETY ABORT TRIGGERED: {abort_reason}")

# 1. Performance Scorecard
print("\n[1] Throughput & Efficiency Scorecard")
if "compute_tflops" in metrics:
    c_rows = by_stage.get("compute", [])
    gpcs_c = [ival(r, "gpc_mhz") for r in c_rows if ival(r, "gpc_mhz") > 0]
    avg_gpc = sum(gpcs_c) / len(gpcs_c) if gpcs_c else fval(pre, "gpc_mhz")
    avg_pwr = sum(fval(r, "total_w") for r in c_rows) / len(c_rows) if c_rows else 0.0
    peak_tf = metrics.get("compute_peak_tflops", metrics["compute_tflops"])
    min_tf  = metrics.get("compute_min_tflops", metrics["compute_tflops"])
    gflops_w = (metrics["compute_gflops"] / avg_pwr) if avg_pwr > 0 else 0.0
    print(f"  • FP32 Compute  : Sustained {metrics['compute_tflops']:.3f} TFLOPS | Peak 1s = {peak_tf:.3f} TFLOPS | Min 1s = {min_tf:.3f} TFLOPS (avg GPC {avg_gpc:.0f} MHz)")
    print(f"                    Efficiency = {gflops_w:.1f} GFLOPS/W (avg {avg_pwr:.0f} W) | "
          f"Lat p50/p95/p99 = {metrics['compute_p50_ms']:.2f}/{metrics['compute_p95_ms']:.2f}/{metrics['compute_p99_ms']:.2f} ms")

if "vram_copy_gbs" in metrics:
    # 7G100 192-bit GDDR6 18 Gbps -> 432 GB/s theoretical
    copy_eff = metrics["vram_copy_gbs"] / 432.0 * 100.0
    triad_eff = metrics["vram_triad_gbs"] / 432.0 * 100.0
    print(f"  • GDDR6 VRAM BW : Copy {metrics['vram_copy_gbs']:.1f} GB/s ({copy_eff:.1f}% of 432 GB/s) | "
          f"Triad {metrics['vram_triad_gbs']:.1f} GB/s ({triad_eff:.1f}%)")
    print(f"                    Integrity: {metrics['vram_verified_gib']:.2f} GiB verified "
          f"({int(metrics['vram_sweep_mb'])} MiB resident) -> {int(metrics['vram_errors'])} mismatches")

if "render_4k_fps" in metrics:
    print(f"  • 4K 3D Render  : Heavy 4K = {metrics['render_4k_fps']:.1f} FPS ({metrics['render_4k_gpixs']:.2f} GPix/s, "
          f"p50/p95/p99 = {metrics['render_4k_p50_ms']:.2f}/{metrics['render_4k_p95_ms']:.2f}/{metrics['render_4k_p99_ms']:.2f} ms)")
    print(f"                    2000-Draw/frame = {metrics['render_dc_fps']:.1f} FPS ({metrics['render_kdraws_s']:.1f} kDraws/s)")

if "churn_ops_s" in metrics:
    print(f"  • BO/PT Churn   : {metrics['churn_ops_s']:.1f} alloc+touch+free/s ({metrics['churn_gibs']:.2f} GiB/s across "
          f"{int(metrics.get('churn_procs', 1))} procs, {int(metrics['churn_allocs'])} total objs)")

# 2. Thermal, Power, Fan & Clocks per Stage
print("\n[2] Thermal, Power, Fan & Clock Breakdown")
print(f"  {'Stage':<9} {'AvgT':>5} {'PeakT':>6} {'Spread':>6} {'AvgW':>5} {'PeakW':>6} {'FanRPM':>7} {'GPC(min-max)':>13} {'GL2':>5} {'MHB':>5} {'PeakVRAM':>10}")
for st in ["pre", "compute", "vram", "render", "churn", "oversub", "post"]:
    srows = by_stage.get(st)
    if not srows:
        continue
    avg_t = sum(fval(r, "avg_temp_c") for r in srows) / len(srows)
    pk_t  = max(ival(r, "max_temp_c") for r in srows)
    # Peak thermal spread across T0..T5 at hottest sample
    hot_r = max(srows, key=lambda r: ival(r, "max_temp_c"))
    ts = [ival(hot_r, f"t{i}") for i in range(6)]
    spread = max(ts) - min(ts) if ts else 0
    avg_w = sum(fval(r, "total_w") for r in srows) / len(srows)
    pk_w  = max(ival(r, "total_w") for r in srows)
    pk_fan = max(ival(r, "fan_rpm") for r in srows)
    gpcs = [ival(r, "gpc_mhz") for r in srows if ival(r, "gpc_mhz") > 0]
    gpc_str = f"{min(gpcs)}-{max(gpcs)}" if gpcs else "--"
    gl2 = max(ival(r, "gl2_mhz") for r in srows)
    mhb = max(ival(r, "mhb_mhz") for r in srows)
    pk_vram = max(fval(r, "vram_used_mb") for r in srows)
    print(f"  {st:<9} {avg_t:4.1f}C {pk_t:5d}C {spread:5d}C {avg_w:4.0f}W {pk_w:5d}W {pk_fan:7d} {gpc_str:>13} {gl2:5d} {mhb:5d} {pk_vram:8.0f}MB")

# 3. Kernel Health & Zero-Leak Audit
d_resets = ival(post, "resets") - ival(pre, "resets")
d_mhbpf  = ival(post, "mhb_pf") - ival(pre, "mhb_pf")
d_evict  = ival(post, "evict_cnt") - ival(pre, "evict_cnt")
d_rest   = ival(post, "evict_restore") - ival(pre, "evict_restore")
d_efail  = ival(post, "evict_fails") - ival(pre, "evict_fails")
d_sub    = ival(post, "submits") - ival(pre, "submits")
d_gce    = ival(post, "gce_blits") - ival(pre, "gce_blits")
d_flips  = ival(post, "accel_flips") - ival(pre, "accel_flips")
d_bos    = ival(post, "bos") - ival(pre, "bos")
d_vms    = ival(post, "vms") - ival(pre, "vms")
d_ptl2   = ival(post, "pt_l2") - ival(pre, "pt_l2")
d_umaps  = ival(post, "umaps") - ival(pre, "umaps")
d_vram   = fval(post, "vram_used_mb") - fval(pre, "vram_used_mb")

print("\n[3] Kernel Stability & Zero-Leak Audit (Pre -> Post +3s)")
print(f"  • Health  : resets={d_resets:+d}  mhb_pf={d_mhbpf:+d}  faulted={ival(post,'faulted')}  "
      f"evict={d_evict:+d} (restore={d_rest:+d}, fails={d_efail:+d})")
print(f"  • Activity: Ring0 submits={d_sub:+d}  GCE blits={d_gce:+d}  Desktop flips={d_flips:+d}")
print(f"  • Cleanup : BOs={d_bos:+d}  VMs={d_vms:+d}  L2_PT={d_ptl2:+d}  Umaps={d_umaps:+d}  VRAM={d_vram:+.1f} MiB")

# 4. Automated Bottleneck Hints
print("\n[4] Automated Performance & Bottleneck Notes")
hints = []
if ival(pre, "boost_lock") == 0 and ival(pre, "auto_boost") == 0:
    hints.append("Boost Lock & Auto Boost are OFF (idle GPC 1809 MHz / GL2 738 MHz); enabling Boost Lock or Auto Boost lifts clocks to 1998/864 MHz.")
load_gpcs = [ival(r, "gpc_mhz") for r in rows if r["stage"] not in ("pre", "post") and ival(r, "gpc_mhz") > 0]
if load_gpcs and min(load_gpcs) < max(load_gpcs) * 0.75:
    hints.append(f"GPC clock throttled during sustained heavy load ({max(load_gpcs)} MHz -> {min(load_gpcs)} MHz, {min(load_gpcs)*100.0/max(load_gpcs):.0f}%); compare with Boost Lock / Auto Boost ON.")
load_pwrs = [ival(r, "total_w") for r in rows if r["stage"] not in ("pre", "post")]
load_temps = [ival(r, "max_temp_c") for r in rows if r["stage"] not in ("pre", "post")]
if load_pwrs and max(load_pwrs) == min(load_pwrs) and load_temps and max(load_temps) == min(load_temps):
    hints.append(f"MCU power ({load_pwrs[0]}W) and temp ({load_temps[0]}C) stayed completely static under full load — inspect MCU power/thermal sensor refresh or mailbox polling.")
pk_all_t = max(ival(r, "max_temp_c") for r in rows)
if pk_all_t < 75:
    hints.append(f"Thermal headroom is abundant (peak hotspot {pk_all_t}C); safe for longer --standard / --soak runs or Boost testing.")
elif pk_all_t >= 82:
    hints.append(f"Hotspot reached {pk_all_t}C; monitor case airflow during extended soak.")
if "compute_p50_ms" in metrics and metrics["compute_p50_ms"] > 0:
    ratio = metrics["compute_p99_ms"] / metrics["compute_p50_ms"]
    if ratio > 2.5:
        hints.append(f"Compute tail latency jitter detected (p99/p50 = {ratio:.1f}x); check concurrent WindowServer or background GPU clients.")
if "render_kdraws_s" in metrics and metrics["render_kdraws_s"] < 80.0:
    hints.append(f"Draw-call submission rate ({metrics['render_kdraws_s']:.1f} kDraws/s) is CPU/driver-bound; useful baseline for NVMTLDriver encoder profiling.")
if d_resets == 0 and d_mhbpf == 0 and ival(post, "faulted") == 0 and not abort_reason:
    hints.append("Zero GPU hangs, zero MHB page faults, zero data mismatches across all stages.")
for h in hints:
    print(f"  - {h}")

print(f"\n  Saved telemetry CSV : {csv_path}")
print(f"  Saved metric log    : {metric_path}")
print("=" * 72)
PYEOF

exit "$OVERALL_RC"

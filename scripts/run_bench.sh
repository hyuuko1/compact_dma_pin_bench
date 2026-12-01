#!/usr/bin/env bash
set -euo pipefail

BASE_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
MOD_NAME="compact_dma_pin_bench"
PROC_DIR="/proc/${MOD_NAME}"
KO_PATH="${BASE_DIR}/kmod/${MOD_NAME}.ko"
HELPER_BIN="${BASE_DIR}/user/pin_helper"
LOG_DIR="${BASE_DIR}/logs"

default_pin_mb() {
    local mem_kb mem_mb target_mb
    mem_kb=$(awk '/^MemTotal:/ { print $2; exit }' /proc/meminfo)
    mem_mb=$((mem_kb / 1024))
    target_mb=$(( (mem_mb * 60 / 100) & ~1 ))
    if [[ "${target_mb}" -lt 64 ]]; then
        echo 64
    else
        echo "${target_mb}"
    fi
}

PIN_MB="${1:-$(default_pin_mb)}"
ALLOC_COUNT="${2:-50}"
TRIALS="${3:-1}"
FRAG_ROUNDS="${4:-5}"
TAG_SUFFIX=""
if [[ -n "${BENCH_TAG:-}" ]]; then
    TAG_SUFFIX="_${BENCH_TAG}"
fi

mkdir -p "${LOG_DIR}"
LOG_FILE="${LOG_DIR}/bench${TAG_SUFFIX}_$(date '+%Y%m%d_%H%M%S').log"
exec > >(tee -a "${LOG_FILE}") 2>&1

HELPER_PID=""
READY_FILE=""
HELPER_LOG=""
ORIG_PROACTIVENESS=""
MODULE_LOADED=0

log() {
    echo "[$(date '+%Y-%m-%d %H:%M:%S')] $*"
}

stop_helper() {
    if [[ -n "${HELPER_PID}" ]]; then
        if kill -0 "${HELPER_PID}" 2>/dev/null; then
            kill -TERM "${HELPER_PID}" 2>/dev/null || true
            wait "${HELPER_PID}" 2>/dev/null || true
        fi
        HELPER_PID=""
    fi
    if [[ -n "${READY_FILE}" ]]; then
        rm -f "${READY_FILE}"
        READY_FILE=""
    fi
    if [[ -n "${HELPER_LOG}" ]]; then
        rm -f "${HELPER_LOG}"
        HELPER_LOG=""
    fi
}

cleanup() {
    local rc=$?
    stop_helper
    if [[ -e "${PROC_DIR}/pin" ]]; then
        echo unpin > "${PROC_DIR}/pin" 2>/dev/null || true
    fi
    if [[ -e "${PROC_DIR}/kprobe" ]]; then
        echo 0 > "${PROC_DIR}/kprobe" 2>/dev/null || true
    fi
    if [[ -e "${PROC_DIR}/fragment" ]]; then
        echo 0 > "${PROC_DIR}/fragment" 2>/dev/null || true
    fi
    if [[ "${MODULE_LOADED}" -eq 1 ]] && lsmod | awk '{print $1}' | grep -qx "${MOD_NAME}"; then
        rmmod "${MOD_NAME}" 2>/dev/null || true
    fi
    if [[ -n "${ORIG_PROACTIVENESS}" ]] && [[ -w /proc/sys/vm/compaction_proactiveness ]]; then
        echo "${ORIG_PROACTIVENESS}" > /proc/sys/vm/compaction_proactiveness 2>/dev/null || true
    fi
    exit "${rc}"
}
trap cleanup EXIT

vmstat_val() {
    local key="$1"
    awk -v k="${key}" '$1 == k { print $2; found=1; exit } END { if (!found) print 0 }' /proc/vmstat
}

proc_kv() {
    local file="$1"
    local key="$2"
    awk -v k="${key}:" '$1 == k { print $2; exit }' "${file}"
}

total_order9_plus() {
    awk '{ for (i = 14; i <= NF; i++) sum += $i } END { print sum + 0 }' /proc/buddyinfo
}

ensure_fragmented() {
    local max_rounds="$1"
    local prev_anchored=0
    local i anchored compactible high_free

    for ((i = 1; i <= max_rounds; i++)); do
        echo 1 > "${PROC_DIR}/fragment"
        anchored=$(proc_kv "${PROC_DIR}/fragment" anchored_blocks)
        compactible=$(proc_kv "${PROC_DIR}/fragment" compactible_blocks)
        high_free=$(total_order9_plus)
        log "  fragment pass ${i}/${max_rounds}: anchored_blocks=${anchored} compactible_blocks=${compactible} order9+_free=${high_free}"
        if [[ "${compactible}" -eq 0 ]] && [[ "${high_free}" -eq 0 ]]; then
            break
        fi
        if [[ "${i}" -gt 1 ]] && [[ "${anchored}" -eq "${prev_anchored}" ]] && [[ "${high_free}" -eq 0 ]]; then
            break
        fi
        prev_anchored="${anchored}"
    done
}

if [[ "$(id -u)" -ne 0 ]]; then
    echo "ERROR: must run as root" >&2
    exit 1
fi

if [[ ! -f "${KO_PATH}" ]] || [[ ! -x "${HELPER_BIN}" ]]; then
    echo "ERROR: build artifacts missing under ${BASE_DIR}; compile first" >&2
    exit 1
fi

start_time=$SECONDS
log "=== Start ${MOD_NAME} (uname: $(uname -r), pin=${PIN_MB}MB, alloc_count=${ALLOC_COUNT}, trials=${TRIALS}, frag_rounds=${FRAG_ROUNDS}) ==="
dmesg -C 2>/dev/null || true

if [[ -r /proc/sys/vm/compaction_proactiveness ]]; then
    ORIG_PROACTIVENESS=$(cat /proc/sys/vm/compaction_proactiveness)
    log "Disable proactive compaction (was ${ORIG_PROACTIVENESS})"
    echo 0 > /proc/sys/vm/compaction_proactiveness
fi

if ! insmod "${KO_PATH}" 2>/dev/null; then
    log "insmod failed (likely vermagic mismatch), retrying with insmod -f"
    insmod -f "${KO_PATH}"
fi
MODULE_LOADED=1

sync
echo 3 > /proc/sys/vm/drop_caches

log "Initial fragmentation before pinning:"
ensure_fragmented "${FRAG_ROUNDS}"
sed 's/^/  /' "${PROC_DIR}/fragment"

READY_FILE="/tmp/${MOD_NAME}_ready_$$"
HELPER_LOG="/tmp/${MOD_NAME}_helper_$$.log"
rm -f "${READY_FILE}" "${HELPER_LOG}"

"${HELPER_BIN}" --size-mb "${PIN_MB}" --proc-pin "${PROC_DIR}/pin" --ready-file "${READY_FILE}" \
    </dev/null >"${HELPER_LOG}" 2>&1 &
HELPER_PID=$!

waited=0
while [[ ! -s "${READY_FILE}" ]]; do
    if ! kill -0 "${HELPER_PID}" 2>/dev/null; then
        log "ERROR: pin_helper exited unexpectedly:"
        cat "${HELPER_LOG}" || true
        exit 1
    fi
    sleep 0.1
    waited=$((waited + 1))
    if [[ "${waited}" -ge 600 ]]; then
        log "ERROR: timed out waiting for pin_helper"
        exit 1
    fi
done

log "Pinned shmem status:"
sed 's/^/  /' "${PROC_DIR}/pin"
grep -E "^(MemTotal|MemFree|MemAvailable|AnonPages|Shmem):" /proc/meminfo | sed 's/^/  /'
if [[ -r "/proc/${HELPER_PID}/smaps_rollup" ]]; then
    grep -E "^(Rss|AnonHugePages|ShmemPmdMapped):" "/proc/${HELPER_PID}/smaps_rollup" | sed 's/^/  /' || true
fi

sum_ns=0
sum_succ=0
sum_fail=0
sum_stall=0
sum_cfail=0
sum_csucc=0
sum_mscan=0
sum_fscan=0
sum_iso=0
sum_pgok=0
sum_pgfail=0

for ((t = 1; t <= TRIALS; t++)); do
    log "--- Trial ${t}/${TRIALS}: ensuring fragmentation before alloc_2m ---"
    sync
    echo 1 > /proc/sys/vm/drop_caches
    ensure_fragmented "${FRAG_ROUNDS}"
    sed 's/^/  /' "${PROC_DIR}/fragment"
    log "Buddyinfo before alloc_2m:"
    sed 's/^/  /' /proc/buddyinfo

    echo 1 > "${PROC_DIR}/kprobe"
    echo reset > "${PROC_DIR}/kprobe"

    s_stall_b=$(vmstat_val compact_stall)
    s_fail_b=$(vmstat_val compact_fail)
    s_succ_b=$(vmstat_val compact_success)
    s_mscan_b=$(vmstat_val compact_migrate_scanned)
    s_fscan_b=$(vmstat_val compact_free_scanned)
    s_iso_b=$(vmstat_val compact_isolated)
    s_pgok_b=$(vmstat_val pgmigrate_success)
    s_pgfail_b=$(vmstat_val pgmigrate_fail)

    echo "${ALLOC_COUNT}" > "${PROC_DIR}/alloc_2m"

    s_stall_a=$(vmstat_val compact_stall)
    s_fail_a=$(vmstat_val compact_fail)
    s_succ_a=$(vmstat_val compact_success)
    s_mscan_a=$(vmstat_val compact_migrate_scanned)
    s_fscan_a=$(vmstat_val compact_free_scanned)
    s_iso_a=$(vmstat_val compact_isolated)
    s_pgok_a=$(vmstat_val pgmigrate_success)
    s_pgfail_a=$(vmstat_val pgmigrate_fail)

    echo 0 > "${PROC_DIR}/kprobe"

    log "alloc_2m result:"
    sed 's/^/  /' "${PROC_DIR}/alloc_2m"
    log "kprobe stats:"
    sed 's/^/  /' "${PROC_DIR}/kprobe"

    alloc_ns=$(proc_kv "${PROC_DIR}/alloc_2m" alloc_ns)
    alloc_ok=$(proc_kv "${PROC_DIR}/alloc_2m" succeeded)
    alloc_fail=$(proc_kv "${PROC_DIR}/alloc_2m" failed)

    d_stall=$((s_stall_a - s_stall_b))
    d_cfail=$((s_fail_a - s_fail_b))
    d_csucc=$((s_succ_a - s_succ_b))
    d_mscan=$((s_mscan_a - s_mscan_b))
    d_fscan=$((s_fscan_a - s_fscan_b))
    d_iso=$((s_iso_a - s_iso_b))
    d_pgok=$((s_pgok_a - s_pgok_b))
    d_pgfail=$((s_pgfail_a - s_pgfail_b))

    log "vmstat deltas: compact_stall=${d_stall} compact_fail=${d_cfail} compact_success=${d_csucc} compact_migrate_scanned=${d_mscan} compact_free_scanned=${d_fscan} compact_isolated=${d_iso} pgmigrate_success=${d_pgok} pgmigrate_fail=${d_pgfail}"

    sum_ns=$((sum_ns + alloc_ns))
    sum_succ=$((sum_succ + alloc_ok))
    sum_fail=$((sum_fail + alloc_fail))
    sum_stall=$((sum_stall + d_stall))
    sum_cfail=$((sum_cfail + d_cfail))
    sum_csucc=$((sum_csucc + d_csucc))
    sum_mscan=$((sum_mscan + d_mscan))
    sum_fscan=$((sum_fscan + d_fscan))
    sum_iso=$((sum_iso + d_iso))
    sum_pgok=$((sum_pgok + d_pgok))
    sum_pgfail=$((sum_pgfail + d_pgfail))
done

log "=== Summary (mean over ${TRIALS} trial(s)) ==="
awk -v n="${TRIALS}" \
    -v ns="${sum_ns}" -v ok="${sum_succ}" -v fl="${sum_fail}" \
    -v stl="${sum_stall}" -v cfl="${sum_cfail}" -v csk="${sum_csucc}" \
    -v msc="${sum_mscan}" -v fsc="${sum_fscan}" \
    -v iso="${sum_iso}" -v pgok="${sum_pgok}" -v pgfl="${sum_pgfail}" \
    'BEGIN {
        printf "  alloc_ms                : %.3f ms\n", (ns / n) / 1e6;
        printf "  alloc_succeeded         : %.1f\n", ok / n;
        printf "  alloc_failed            : %.1f\n", fl / n;
        printf "  compact_stall           : %.1f\n", stl / n;
        printf "  compact_fail            : %.1f\n", cfl / n;
        printf "  compact_success         : %.1f\n", csk / n;
        printf "  compact_migrate_scanned : %.1f\n", msc / n;
        printf "  compact_free_scanned    : %.1f\n", fsc / n;
        printf "  compact_isolated        : %.1f\n", iso / n;
        printf "  pgmigrate_success       : %.1f\n", pgok / n;
        printf "  pgmigrate_fail          : %.1f\n", pgfl / n;
    }'

log "Checking dmesg for kernel warnings/bugs..."
if dmesg | grep -E -q "kernel BUG|WARNING:|Oops|BUG:|Call Trace:|KASAN:|lockdep"; then
    log "ERROR: Kernel warning or crash detected in dmesg!"
    dmesg -l warn,err
    exit 1
fi

duration=$((SECONDS - start_time))
log "=== Benchmark finished cleanly in ${duration}s (log: ${LOG_FILE}) ==="

#!/usr/bin/env bash
set -euo pipefail

# ==============================================================================
# WebR Binary Size, Symbol Whitelist & Dependency Gate Script
# RFC-0001 §6, RFC-0005 §2 & §5, CHECKLIST §0.4
#
# Usage:
#   ./scripts/check_size.sh <build_dir> [--milestone m0|m1|m2|m3|portable]
# ==============================================================================

usage() {
    cat >&2 <<EOF
Usage: $0 <build_dir> [--milestone m0|m1|m2|m3|portable]

Options:
  --milestone <stage>   Size gate profile (default: m3, or WEBR_MILESTONE env):
                          m0       : libwebr.so <= 1.35 MB, webrd <= 1.50 MB
                          m1       : libwebr.so <= 1.65 MB, webrd <= 1.75 MB
                          m2       : libwebr.so <= 1.80 MB, webrd <= 1.90 MB
                          m3       : libwebr.so <= 2.00 MB (warn 1.70 MB),
                                     webrd      <= 2.10 MB (warn 1.80 MB)
                          portable : webrd      <= 2.90 MB (warn 2.65 MB)
EOF
    exit 2
}

if [[ $# -lt 1 ]]; then
    usage
fi

BUILD_DIR="$1"
shift

MILESTONE="${WEBR_MILESTONE:-m3}"

while [[ $# -gt 0 ]]; do
    case "$1" in
        --milestone|-m)
            [[ $# -ge 2 ]] || usage
            MILESTONE="$2"
            shift 2
            ;;
        -h|--help)
            usage
            ;;
        *)
            echo "[check_size] Unknown argument: $1" >&2
            usage
            ;;
    esac
done

case "${MILESTONE}" in
    m0|M0)
        SO_WARN_BYTES=1258291    # 1.20 MiB
        SO_FAIL_BYTES=1415578    # 1.35 MiB
        BIN_WARN_BYTES=1415578   # 1.35 MiB
        BIN_FAIL_BYTES=1572864   # 1.50 MiB
        ;;
    m1|M1)
        SO_WARN_BYTES=1572864    # 1.50 MiB
        SO_FAIL_BYTES=1730150    # 1.65 MiB
        BIN_WARN_BYTES=1677722   # 1.60 MiB
        BIN_FAIL_BYTES=1835008   # 1.75 MiB
        ;;
    m2|M2)
        SO_WARN_BYTES=1782579    # 1.70 MiB
        SO_FAIL_BYTES=1887437    # 1.80 MiB
        BIN_WARN_BYTES=1887437   # 1.80 MiB
        BIN_FAIL_BYTES=1992294   # 1.90 MiB
        ;;
    m3|M3)
        SO_WARN_BYTES=1782579    # 1.70 MiB
        SO_FAIL_BYTES=2097152    # 2.00 MiB
        BIN_WARN_BYTES=1887437   # 1.80 MiB
        BIN_FAIL_BYTES=2202010   # 2.10 MiB
        ;;
    portable|PORTABLE)
        SO_WARN_BYTES=2778726    # 2.65 MiB
        SO_FAIL_BYTES=3040870    # 2.90 MiB
        BIN_WARN_BYTES=2778726   # 2.65 MiB
        BIN_FAIL_BYTES=3040870   # 2.90 MiB
        ;;
    *)
        echo "[check_size] Invalid milestone '${MILESTONE}'" >&2
        usage
        ;;
esac

LIBWEBR_SO="${BUILD_DIR}/libwebr.so"
WEBRD_BIN="${BUILD_DIR}/webrd"

if [[ ! -f "${LIBWEBR_SO}" ]]; then
    echo "[check_size] ERROR: ${LIBWEBR_SO} not found" >&2
    exit 1
fi
if [[ ! -f "${WEBRD_BIN}" ]]; then
    echo "[check_size] ERROR: ${WEBRD_BIN} not found" >&2
    exit 1
fi

TMP_DIR="$(mktemp -d /tmp/webr_size_check.XXXXXX)"
trap 'rm -rf "${TMP_DIR}"' EXIT

STRIP_SO="${TMP_DIR}/libwebr.so"
STRIP_BIN="${TMP_DIR}/webrd"

cp -L "${LIBWEBR_SO}" "${STRIP_SO}"
cp -L "${WEBRD_BIN}" "${STRIP_BIN}"

strip --strip-all \
      --remove-section=.comment \
      --remove-section=.note.gnu.gold-version \
      "${STRIP_SO}" "${STRIP_BIN}"

fmt_mib() {
    awk -v b="$1" 'BEGIN { printf "%.3f MiB (%.1f KiB)", b / 1048576.0, b / 1024.0 }'
}

RAW_SO_BYTES="$(stat -c%s "${LIBWEBR_SO}")"
STRIP_SO_BYTES="$(stat -c%s "${STRIP_SO}")"
RAW_BIN_BYTES="$(stat -c%s "${WEBRD_BIN}")"
STRIP_BIN_BYTES="$(stat -c%s "${STRIP_BIN}")"

FAILURES=0

echo "================================================================================"
echo "WebR Binary Size & ABI Report (milestone=${MILESTONE})"
echo "================================================================================"
printf "libwebr.so : raw=%10d B | stripped=%10d B  [%s]  (gate <= %d B / %s)\n" \
    "${RAW_SO_BYTES}" "${STRIP_SO_BYTES}" "$(fmt_mib "${STRIP_SO_BYTES}")" \
    "${SO_FAIL_BYTES}" "$(fmt_mib "${SO_FAIL_BYTES}")"
printf "webrd      : raw=%10d B | stripped=%10d B  [%s]  (gate <= %d B / %s)\n" \
    "${RAW_BIN_BYTES}" "${STRIP_BIN_BYTES}" "$(fmt_mib "${STRIP_BIN_BYTES}")" \
    "${BIN_FAIL_BYTES}" "$(fmt_mib "${BIN_FAIL_BYTES}")"

echo ""
echo "--- size -A (stripped libwebr.so) ---"
size -A "${STRIP_SO}"

echo ""
echo "--- size -A (stripped webrd) ---"
size -A "${STRIP_BIN}"

echo ""
echo "--- Top-20 largest symbols in libwebr.so (nm --size-sort) ---"
nm --size-sort --reverse-sort --radix=d "${LIBWEBR_SO}" 2>/dev/null | head -n 20 || true

echo ""
echo "--- Top-20 largest symbols in webrd (nm --size-sort) ---"
nm --size-sort --reverse-sort --radix=d "${WEBRD_BIN}" 2>/dev/null | head -n 20 || true

if command -v bloaty >/dev/null 2>&1; then
    echo ""
    echo "--- bloaty Top-20 symbols (libwebr.so) ---"
    bloaty -d symbols -n 20 "${LIBWEBR_SO}" || true
fi

echo ""
echo "--- ldd dependency check ---"
check_ldd() {
    local label="$1"
    local target="$2"
    local ldd_out
    ldd_out="$(ldd "${target}" 2>&1 || true)"
    echo "[${label}]"
    echo "${ldd_out}"
    if grep -qE 'libstdc\+\+|libc\+\+' <<<"${ldd_out}"; then
        echo "[FAIL] ${label}: C++ standard library dependency detected!" >&2
        FAILURES=$((FAILURES + 1))
    else
        echo "[PASS] ${label}: zero C++ runtime (libstdc++/libc++) dependencies"
    fi
}

check_ldd "libwebr.so" "${STRIP_SO}"
check_ldd "webrd" "${STRIP_BIN}"

echo ""
echo "--- Exported symbol whitelist check (libwebr.so: only webr_*) ---"
EXPORTED_SYMS="$(nm -D --defined-only "${STRIP_SO}" || true)"
echo "${EXPORTED_SYMS}"

BAD_SYMS="$(awk '
{
    # Format: [address] <type> <name>
    if (NF == 3) {
        sym_type = $2
        sym_name = $3
    } else if (NF == 2) {
        sym_type = $1
        sym_name = $2
    } else {
        next
    }
    # Strip optional ELF symbol version suffix (e.g., foo@@WEBR_1.0)
    sub(/@.*$/, "", sym_name)

    # Check global defined function/object symbols (skip absolute/local markers)
    if (sym_type ~ /^[TWDBRVGSiIu]$/) {
        # Ignore standard ELF linker-injected markers
        if (sym_name == "_edata" || sym_name == "__bss_start" || sym_name == "_end" ||
            sym_name == "_init"  || sym_name == "_fini"       || sym_name == "__gmon_start__") {
            next
        }
        if (sym_name !~ /^webr_/) {
            print sym_type " " sym_name
        }
    }
}
' <<<"${EXPORTED_SYMS}")"

if [[ -n "${BAD_SYMS}" ]]; then
    echo "[FAIL] libwebr.so exports non-webr_* global symbols:" >&2
    echo "${BAD_SYMS}" >&2
    FAILURES=$((FAILURES + 1))
else
    WEBR_COUNT="$(awk '
    {
        sym_type = (NF == 3 ? $2 : $1)
        sym_name = (NF == 3 ? $3 : $2)
        sub(/@.*$/, "", sym_name)
        if (sym_type ~ /^[TWDBRVGSiIu]$/ && sym_name ~ /^webr_/) c++
    }
    END { print c + 0 }
    ' <<<"${EXPORTED_SYMS}")"
    if [[ "${WEBR_COUNT}" -eq 0 ]]; then
        echo "[FAIL] libwebr.so exports 0 webr_* symbols!" >&2
        FAILURES=$((FAILURES + 1))
    else
        echo "[PASS] libwebr.so exports ${WEBR_COUNT} webr_* symbol(s) and 0 leaked symbols"
    fi
fi

echo ""
echo "--- Size gate enforcement (${MILESTONE}) ---"
if [[ "${STRIP_SO_BYTES}" -gt "${SO_FAIL_BYTES}" ]]; then
    echo "[FAIL] libwebr.so (${STRIP_SO_BYTES} B) exceeds ${MILESTONE} hard gate (${SO_FAIL_BYTES} B)" >&2
    FAILURES=$((FAILURES + 1))
elif [[ "${STRIP_SO_BYTES}" -gt "${SO_WARN_BYTES}" ]]; then
    echo "[WARN] libwebr.so (${STRIP_SO_BYTES} B) exceeds ${MILESTONE} warning threshold (${SO_WARN_BYTES} B), within hard gate (${SO_FAIL_BYTES} B)"
else
    echo "[PASS] libwebr.so (${STRIP_SO_BYTES} B) <= ${MILESTONE} gate (${SO_FAIL_BYTES} B)"
fi

if [[ "${STRIP_BIN_BYTES}" -gt "${BIN_FAIL_BYTES}" ]]; then
    echo "[FAIL] webrd (${STRIP_BIN_BYTES} B) exceeds ${MILESTONE} hard gate (${BIN_FAIL_BYTES} B)" >&2
    FAILURES=$((FAILURES + 1))
elif [[ "${STRIP_BIN_BYTES}" -gt "${BIN_WARN_BYTES}" ]]; then
    echo "[WARN] webrd (${STRIP_BIN_BYTES} B) exceeds ${MILESTONE} warning threshold (${BIN_WARN_BYTES} B), within hard gate (${BIN_FAIL_BYTES} B)"
else
    echo "[PASS] webrd (${STRIP_BIN_BYTES} B) <= ${MILESTONE} gate (${BIN_FAIL_BYTES} B)"
fi

echo "================================================================================"
if [[ "${FAILURES}" -gt 0 ]]; then
    echo "[check_size] FAILED with ${FAILURES} error(s)." >&2
    exit 1
fi
echo "[check_size] ALL CHECKS PASSED."

#!/usr/bin/env bash
set -euo pipefail

ROOT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
THIRD_PARTY_DIR="${ROOT_DIR}/third_party"

FETCH_PORTABLE=0
FETCH_NODE_API=0

while [[ $# -gt 0 ]]; do
    case "$1" in
        --portable)
            FETCH_PORTABLE=1
            shift
            ;;
        --node-api)
            FETCH_NODE_API=1
            shift
            ;;
        --all)
            FETCH_PORTABLE=1
            FETCH_NODE_API=1
            shift
            ;;
        -h|--help)
            cat >&2 <<EOF
Usage: $0 [--portable] [--node-api] [--all]

Options:
  --portable  Also fetch mbedTLS and miniz for WEBR_PROFILE=portable
  --node-api  Also fetch nodejs/node-api-headers for WEBR_BUILD_NODE_ADDON=ON
  --all       Fetch portable + node-api dependencies
EOF
            exit 0
            ;;
        *)
            echo "[fetch_deps] Unknown argument: $1" >&2
            exit 2
            ;;
    esac
done

mkdir -p "${THIRD_PARTY_DIR}"

fetch_repo() {
    local name="$1"
    local url="$2"
    local tag="$3"
    local dest="${THIRD_PARTY_DIR}/${name}"

    if [[ -d "${dest}/.git" ]]; then
        if git -C "${dest}" tag --points-at HEAD 2>/dev/null | grep -Fxq "${tag}"; then
            echo "[fetch_deps] ${name} (${tag}) already present at ${dest}"
            return 0
        fi
        local current_tag
        current_tag="$(git -C "${dest}" describe --tags --exact-match 2>/dev/null || true)"
        echo "[fetch_deps] ${name} exists at ${dest} (current='${current_tag:-detached}'), fetching pinned tag ${tag}..."
        git -C "${dest}" fetch --depth 1 origin "refs/tags/${tag}:refs/tags/${tag}"
        git -C "${dest}" checkout --force "tags/${tag}"
        return 0
    fi

    if [[ -e "${dest}" ]]; then
        echo "[fetch_deps] ERROR: ${dest} exists and is not a git repository." >&2
        exit 1
    fi

    echo "[fetch_deps] Cloning ${name} @ ${tag} from ${url}..."
    git clone --depth 1 --branch "${tag}" -c advice.detachedHead=false "${url}" "${dest}"
}

DEPS=(lexbor quickjs-ng yyjson)
fetch_repo "lexbor"     "https://github.com/lexbor/lexbor.git"       "v3.0.1"
fetch_repo "quickjs-ng" "https://github.com/quickjs-ng/quickjs.git"  "v0.19.0"
fetch_repo "yyjson"     "https://github.com/ibireme/yyjson.git"      "0.13.0"

if [[ "${FETCH_PORTABLE}" -eq 1 ]]; then
    DEPS+=(mbedtls miniz)
    fetch_repo "mbedtls" "https://github.com/Mbed-TLS/mbedtls.git" "v3.6.8"
    fetch_repo "miniz"   "https://github.com/richgel999/miniz.git" "3.0.2"
fi

if [[ "${FETCH_NODE_API}" -eq 1 ]]; then
    DEPS+=(node-api-headers)
    fetch_repo "node-api-headers" "https://github.com/nodejs/node-api-headers.git" "v1.9.0"
fi

echo "[fetch_deps] All dependencies fetched successfully:"
for dep in "${DEPS[@]}"; do
    commit="$(git -C "${THIRD_PARTY_DIR}/${dep}" rev-parse --short HEAD)"
    tag="$(git -C "${THIRD_PARTY_DIR}/${dep}" describe --tags --exact-match 2>/dev/null || echo 'unknown')"
    echo "  - ${dep}: tag=${tag} commit=${commit}"
done

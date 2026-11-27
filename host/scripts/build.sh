#!/usr/bin/env bash
# Build cross-platform single-file binaries for esp32-usbtx-host.
# For Windows targets, automatically downloads and SHA-256 verifies the official
# Microsoft WHLK-signed usbip-win2 v0.9.8.1 installer and embeds it into the .exe.
#
# Usage:
#   ./host/scripts/build.sh              # Build all 4 targets (linux/windows x amd64/arm64)
#   ./host/scripts/build.sh windows/amd64
#   EMBED_DRIVER=0 ./host/scripts/build.sh windows/amd64  # Lightweight build without embedded driver
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
HOST_DIR="$(cd "${SCRIPT_DIR}/.." && pwd)"
REPO_ROOT="$(cd "${HOST_DIR}/.." && pwd)"
DIST_DIR="${DIST_DIR:-${HOST_DIR}/dist}"
ASSETS_DIR="${HOST_DIR}/internal/driver/assets"
EMBED_DRIVER="${EMBED_DRIVER:-1}"

USBIP_X64_NAME="USBip-0.9.8.1-x64.exe"
USBIP_X64_URL="https://github.com/vadimgrn/usbip-win2/releases/download/v.0.9.8.1/${USBIP_X64_NAME}"
USBIP_X64_SHA="38cad6d4432b52d5bb9409d9ad03b72fdffc4ada4cd3a48fbeca1a2752a8518a"

USBIP_ARM64_NAME="USBip-0.9.8.1-arm64.exe"
USBIP_ARM64_URL="https://github.com/vadimgrn/usbip-win2/releases/download/v.0.9.8.1/${USBIP_ARM64_NAME}"
USBIP_ARM64_SHA="cab7ff97f79275eeb5c5b8bb2eb3111ff6b6c4eead07d9bec9be5bd1e3a35800"

VERSION="${VERSION:-$(git -C "${REPO_ROOT}" describe --tags --always --dirty 2>/dev/null || echo dev)}"
COMMIT="$(git -C "${REPO_ROOT}" rev-parse --short HEAD 2>/dev/null || echo unknown)"
LDFLAGS="-s -w -X main.version=${VERSION} -X main.commitSHA=${COMMIT}"

sha256_file() {
    if command -v shasum >/dev/null 2>&1; then
        shasum -a 256 "$1" | awk '{print $1}'
    else
        sha256sum "$1" | awk '{print $1}'
    fi
}

ensure_driver_asset() {
    local arch="$1"
    local name url expected
    if [ "${arch}" = "amd64" ]; then
        name="${USBIP_X64_NAME}"
        url="${USBIP_X64_URL}"
        expected="${USBIP_X64_SHA}"
    elif [ "${arch}" = "arm64" ]; then
        name="${USBIP_ARM64_NAME}"
        url="${USBIP_ARM64_URL}"
        expected="${USBIP_ARM64_SHA}"
    else
        echo "Unsupported Windows arch for embedded driver: ${arch}" >&2
        exit 1
    fi

    mkdir -p "${ASSETS_DIR}"
    local target="${ASSETS_DIR}/${name}"
    if [ -f "${target}" ]; then
        local cur
        cur="$(sha256_file "${target}")"
        if [ "${cur}" = "${expected}" ]; then
            echo "[OK] Driver asset cached & verified: ${name}"
            return 0
        fi
        echo "[WARN] Cached ${name} SHA-256 mismatch; re-downloading..."
        rm -f "${target}"
    fi

    echo "[DL] Fetching ${name} from GitHub Releases..."
    curl -fL --retry 3 -o "${target}.tmp" "${url}"
    local got
    got="$(sha256_file "${target}.tmp")"
    if [ "${got}" != "${expected}" ]; then
        rm -f "${target}.tmp"
        echo "[ERR] SHA-256 mismatch for ${name}: got ${got}, expected ${expected}" >&2
        exit 1
    fi
    mv "${target}.tmp" "${target}"
    echo "[OK] Verified ${name} (SHA-256: ${got})"
}

build_target() {
    local goos="$1"
    local goarch="$2"
    local ext=""
    local tags=""
    local suffix=""
    if [ "${goos}" = "windows" ]; then
        ext=".exe"
        if [ "${EMBED_DRIVER}" = "1" ]; then
            ensure_driver_asset "${goarch}"
            tags="-tags embed_driver"
            suffix="-allinone"
        fi
    fi

    local out="${DIST_DIR}/esp32-usbtx-host-${goos}-${goarch}${suffix}${ext}"
    mkdir -p "${DIST_DIR}"
    echo "[BUILD] ${goos}/${goarch} -> ${out}"
    (
        cd "${HOST_DIR}"
        CGO_ENABLED=0 GOOS="${goos}" GOARCH="${goarch}" \
            go build ${tags} -trimpath -ldflags "${LDFLAGS}" \
            -o "${out}" ./cmd/esp32-usbtx-host
    )
    ls -lh "${out}"
}

if [ "$#" -eq 0 ]; then
    TARGETS=("linux/amd64" "linux/arm64" "windows/amd64" "windows/arm64")
else
    TARGETS=("$@")
fi

for t in "${TARGETS[@]}"; do
    IFS='/' read -r goos goarch <<< "${t}"
    build_target "${goos}" "${goarch}"
done

#!/usr/bin/env bash
# =============================================================================
# setup_wsl.sh - One-command setup for Ubuntu / Debian (including WSL2)
#
# Installs build tools + graphics/audio libraries, builds raylib 5.5 if it is
# not already available, then compiles the chat project.
#
# Usage (inside Ubuntu WSL):
#   bash setup_wsl.sh
# =============================================================================
set -euo pipefail

REPO_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
cd "$REPO_DIR"

log()  { printf '\033[1;32m[setup]\033[0m %s\n' "$*"; }
warn() { printf '\033[1;33m[warn]\033[0m %s\n' "$*"; }
die()  { printf '\033[1;31m[error]\033[0m %s\n' "$*" >&2; exit 1; }

# --- Sanity checks ----------------------------------------------------------
if [ ! -f /etc/os-release ]; then
    die "Cannot detect the Linux distribution (/etc/os-release missing)."
fi
# shellcheck disable=SC1091
. /etc/os-release
case "${ID:-}" in
    ubuntu|debian|linuxmint|pop) ;;
    *) die "This script targets Ubuntu/Debian. Detected: ${PRETTY_NAME:-unknown}" ;;
esac

SUDO=""
if [ "$(id -u)" -ne 0 ]; then
    command -v sudo >/dev/null 2>&1 || die "sudo not found. Run this script as root."
    SUDO="sudo"
fi

case "$REPO_DIR" in
    /mnt/*) warn "You are building inside the Windows drive ($REPO_DIR)."
            warn "It works but is slower. For best results copy the folder into your Linux home (~) and rerun." ;;
esac

# --- 1. System packages -----------------------------------------------------
log "Installing build tools and libraries (sudo may ask for your password)..."
$SUDO apt-get update -y
$SUDO apt-get install -y --no-install-recommends \
    build-essential git pkg-config ca-certificates \
    libasound2-dev libx11-dev libxrandr-dev libxi-dev \
    libgl1-mesa-dev libglu1-mesa-dev libxcursor-dev libxinerama-dev \
    libwayland-dev libxkbcommon-dev

# --- 2. raylib --------------------------------------------------------------
raylib_ready() {
    # Prefer pkg-config, but require a 5.x release (raygui 5.0 needs raylib 5+).
    if pkg-config --exists raylib 2>/dev/null; then
        local v major
        v="$(pkg-config --modversion raylib 2>/dev/null || echo 0)"
        major="${v%%.*}"
        if [ "${major:-0}" -ge 5 ] 2>/dev/null; then
            return 0
        fi
    fi
    # Fallback: a manual install under /usr/local (static or shared).
    if [ -f /usr/local/include/raylib.h ]; then
        if ls /usr/local/lib/libraylib.* >/dev/null 2>&1; then
            return 0
        fi
    fi
    return 1
}

if raylib_ready; then
    log "raylib is already installed - skipping the raylib build."
else
    log "Building raylib 5.5 from source (one-time, takes a few minutes)..."
    TMP_DIR="$(mktemp -d)"
    trap 'rm -rf "$TMP_DIR"' EXIT
    git clone --depth 1 --branch 5.5 https://github.com/raysan5/raylib.git "$TMP_DIR/raylib"
    make -C "$TMP_DIR/raylib/src" PLATFORM=PLATFORM_DESKTOP -j"$(nproc)"
    $SUDO make -C "$TMP_DIR/raylib/src" install
    $SUDO ldconfig
fi

# --- 3. Build the project ---------------------------------------------------
log "Compiling the project..."
make clean
make -j"$(nproc)"

for exe in build/server build/client build/shm_chat; do
    [ -x "$exe" ] || die "Build finished but '$exe' is missing. Scroll up for compiler errors."
done

# --- 4. WSLg (GUI) check ----------------------------------------------------
if [ -n "${WSL_DISTRO_NAME:-}" ] || [ -e /mnt/wslg ]; then
    if [ -z "${DISPLAY:-}" ] && [ -z "${WAYLAND_DISPLAY:-}" ]; then
        warn "WSLg display not detected, so GUI windows may not open."
        warn "In Windows PowerShell (as Administrator) run:  wsl --update  then  wsl --shutdown"
    fi
fi

log "Done! Start a demo with:"
printf '\n    ./run.sh\n\n'

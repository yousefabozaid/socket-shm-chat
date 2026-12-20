#!/usr/bin/env bash
# =============================================================================
# run.sh - Friendly launcher for the chat project
#
# Usage:
#   ./run.sh                 Interactive menu
#   ./run.sh socket [port]   TCP demo: server + 2 clients (default port 5000)
#   ./run.sh shm             Shared-memory demo: 2 clients
#   ./run.sh reset           Clean up shared-memory IPC objects
#   ./run.sh build           Rebuild everything
# =============================================================================
set -euo pipefail

REPO_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
cd "$REPO_DIR"
BUILD="$REPO_DIR/build"

die()  { printf '\033[1;31m[error]\033[0m %s\n' "$*" >&2; exit 1; }
need() { [ -x "$BUILD/$1" ] || die "Missing $BUILD/$1 - run ./setup_wsl.sh first."; }

socket_demo() {
    need server; need client
    local port="${1:-5000}"
    printf '\033[1;32m[run]\033[0m Starting TCP server on port %s...\n' "$port"
    ./build/server "$port" &
    local srv=$!
    trap 'kill "$srv" 2>/dev/null || true' EXIT INT TERM
    sleep 0.5
    ./build/client 127.0.0.1 Alice "$port" &
    local c1=$!
    ./build/client 127.0.0.1 Bob "$port" &
    local c2=$!
    printf '\033[1;32m[run]\033[0m Two chat windows opened. Close both to stop.\n'
    wait "$c1" "$c2" 2>/dev/null || true
    kill "$srv" 2>/dev/null || true
}

shm_demo() {
    need shm_chat
    ./build/shm_chat Alice &
    local a=$!
    ./build/shm_chat Bob &
    local b=$!
    printf '\033[1;32m[run]\033[0m Two shared-memory chat windows opened. Close both to stop.\n'
    wait "$a" "$b" 2>/dev/null || true
}

reset_shm() {
    need shm_chat
    ./build/shm_chat --reset
}

menu() {
    printf '\n'
    printf '  Chat Project Launcher\n'
    printf '  ---------------------\n'
    printf '  1) TCP socket chat demo (server + 2 clients)\n'
    printf '  2) Shared-memory chat demo (2 clients)\n'
    printf '  3) Reset shared memory\n'
    printf '  4) Rebuild project\n'
    printf '  q) Quit\n'
    printf '\n'
    local choice
    read -rp "Choose [1-4/q]: " choice
    case "$choice" in
        1) socket_demo 5000 ;;
        2) shm_demo ;;
        3) reset_shm ;;
        4) ./setup_wsl.sh ;;
        q|Q) exit 0 ;;
        *) die "Invalid choice." ;;
    esac
}

case "${1:-menu}" in
    socket) socket_demo "${2:-5000}" ;;
    shm)    shm_demo ;;
    reset)  reset_shm ;;
    build)  ./setup_wsl.sh ;;
    menu)   menu ;;
    -h|--help|help)
        cat <<'EOF'
Usage:
  ./run.sh                 Interactive menu
  ./run.sh socket [port]   TCP demo: server + 2 clients (default port 5000)
  ./run.sh shm             Shared-memory demo: 2 clients
  ./run.sh reset           Clean up shared-memory IPC objects
  ./run.sh build           Rebuild everything
EOF
        ;;
    *) die "Unknown command '$1'. Try: ./run.sh --help" ;;
esac

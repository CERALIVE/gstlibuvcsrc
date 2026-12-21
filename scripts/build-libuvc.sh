#!/usr/bin/env bash
#
# build-libuvc.sh — single source of truth for the libuvc dependency.
#
# Docker and CMake share this pinned CeraLive fork build.
#
# Usage:
#   scripts/build-libuvc.sh [--prefix=<dir>]
#                           [--src-dir=<dir>] [--jobs=<n>]
#                           [--no-install] [--ldconfig]
#
#   --prefix=<dir>  install prefix (default /usr/local). Produces
#                   <prefix>/lib/libuvc.so* and <prefix>/include/libuvc/*.h.
#   --src-dir=<dir> checkout/build directory (default: a fresh mktemp dir).
#   --jobs=<n>      parallel make jobs (default: nproc).
#   --no-install    build only; skip `make install`.
#   --ldconfig      run ldconfig after install (needs root; for the Docker image).
#
set -euo pipefail

# --- Pinned coordinates — the ONLY place the pin lives ----------------
FORK_URL="https://github.com/CeraLive/libuvc.git"
FORK_SHA="6143e9b3c593bc42e7420ca8a684aac45f68de1f"      # main: notify polling callers when the last transfer ends
log() { printf '[build-libuvc] %s\n' "$*"; }
die() { printf '[build-libuvc] ERROR: %s\n' "$*" >&2; exit 1; }

usage() {
	sed -n '3,/^set -e/{ /^#/p; }' "${BASH_SOURCE[0]}" | sed 's/^# \{0,1\}//'
}

# --- Defaults ----------------------------------------------------------------
PREFIX="/usr/local"
SRC_DIR=""
JOBS="$(nproc 2>/dev/null || echo 2)"
DO_INSTALL=1
RUN_LDCONFIG=0

# --- Parse args --------------------------------------------------------------
for arg in "$@"; do
	case "$arg" in
		--prefix=*)   PREFIX="${arg#*=}" ;;
		--src-dir=*)  SRC_DIR="${arg#*=}" ;;
		--jobs=*)     JOBS="${arg#*=}" ;;
		--no-install) DO_INSTALL=0 ;;
		--ldconfig)   RUN_LDCONFIG=1 ;;
		-h|--help)    usage; exit 0 ;;
		*) die "unknown argument: '${arg}' (try --help)" ;;
	esac
done

if [ -z "$SRC_DIR" ]; then
	SRC_DIR="$(mktemp -d)/libuvc"
fi

command -v git   >/dev/null 2>&1 || die "git not found on PATH"
command -v cmake >/dev/null 2>&1 || die "cmake not found on PATH"
log "prefix=${PREFIX} src=${SRC_DIR} jobs=${JOBS}"
log "source ${FORK_URL} @ ${FORK_SHA}"

# Fetch the immutable commit rather than a branch or tag.
mkdir -p "$SRC_DIR"
cd "$SRC_DIR"
if [ ! -d .git ]; then
	git init -q .
fi
if git remote get-url origin >/dev/null 2>&1; then
	git remote set-url origin "$FORK_URL"
else
	git remote add origin "$FORK_URL"
fi
git fetch --depth 1 origin "$FORK_SHA"
git checkout -q -f FETCH_HEAD

# --- Configure + build + install --------------------------------------------
# CMAKE_POLICY_VERSION_MINIMUM=3.5: the fork keeps
# cmake_minimum_required(VERSION 3.1), which CMake 4.x hard-errors on without
# this. CMAKE_BUILD_TYPE=Release matches the production image's optimisation.
cmake . \
	-DCMAKE_POLICY_VERSION_MINIMUM=3.5 \
	-DCMAKE_BUILD_TYPE=Release \
	-DBUILD_SHARED_LIBS=ON \
	-DBUILD_EXAMPLE=OFF \
	-DBUILD_TEST=OFF \
	-DCMAKE_INSTALL_PREFIX="$PREFIX"
make -j"$JOBS"

if [ "$DO_INSTALL" -eq 1 ]; then
	make install
	log "installed libuvc to ${PREFIX}"
fi
if [ "$RUN_LDCONFIG" -eq 1 ]; then
	ldconfig
fi

log "done"

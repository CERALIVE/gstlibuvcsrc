#!/usr/bin/env bash
set -euo pipefail
cd "$(dirname "$0")/.."

# This older fork has the other three capabilities but cannot request an exact interval.
old=f3eda761b69acdfa6c0ffc02119b2bda172b9d46
scratch=$(mktemp -d)
trap 'rm -rf "$scratch"' EXIT
adr=libuvch264src/docs/notes/libuvc-fork-adr.md
mkdir -p "$scratch/scripts" "$scratch/$(dirname "$adr")"
cp CMakeLists.txt Dockerfile "$scratch/"
cp scripts/check-libuvc-fork.sh "$scratch/scripts/"
sed -E "s/^FORK_SHA=\"[0-9a-f]{40}\"/FORK_SHA=\"$old\"/" scripts/build-libuvc.sh >"$scratch/scripts/build-libuvc.sh"
sed -E "/Tag\\/HEAD commit SHA|^[[:space:]]*GIT_TAG/s/[0-9a-f]{40}/$old/" "$adr" >"$scratch/$adr"

rc=0
bash "$scratch/scripts/check-libuvc-fork.sh" >"$scratch/result" 2>&1 || rc=$?
cat "$scratch/result"
test "$rc" = 1
grep -Fq "PASS pin integrity: build-libuvc.sh SHA matches ADR ($old)" "$scratch/result"
grep -Fq 'FAIL MISSING capability: uvc_get_stream_ctrl_format_size_interval' "$scratch/result"
grep -Fq 'SUMMARY: 1 CHECK(S) FAILED' "$scratch/result"
echo 'PASS: matching pins without exact frame intervals are rejected'

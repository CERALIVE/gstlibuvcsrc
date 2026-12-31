#!/usr/bin/env bash
#
# check-libuvc-fork.sh — fork pin-integrity + capability-presence CI guard.
#
# Task 23 (harden-v2). Fails LOUDLY (non-zero exit) if EITHER:
#
#   1. PIN INTEGRITY: the pinned fork SHA in the build config drifts from the SHA
#      recorded in the ADR (libuvch264src/docs/notes/libuvc-fork-adr.md).
#
#      Post-Task-22 the fork SHA lives in exactly ONE build location —
#      scripts/build-libuvc.sh (FORK_SHA=...) — which the Dockerfile and the
#      top-level CMakeLists.txt both call. So the build-side pin is read from
#      that single source of truth, and CMakeLists.txt / Dockerfile are asserted
#      to delegate to the script (i.e. NOT carry a second, drift-prone SHA).
#
#   2. CAPABILITY PRESENCE: the fork at the pinned SHA is MISSING any of the
#      twelve capabilities checked here. The fork merges upstream's release tags
#      and keeps its own changes on top (see the ADR), so this checks what the
#      pinned commit provides, not how far it is from upstream:
#        a. UVC_FRAME_FORMAT_H265            in include/  (H.265 format enum)
#        b. 0x0150                           in src/      (UVC 1.5 bcdUVC case)
#        c. LIBUVC_AUTO_DETACH_KERNEL_DRIVER in CMakeLists.txt (configurable
#                                                          auto-detach option)
#        d. uvc_get_stream_ctrl_format_size_interval in public header and source
#        e. UVC_STREAM_NOTIFY_LOSS (0x02)    in public header and source
#        f. uvc_get_spec_version             in public header and source
#        g. project version 0.0.10           in CMakeLists.txt
#        h. whole compressed pictures        tests/whole_picture_assertions.c
#        i. video endpoint cleared on stop   libusb_clear_halt() in src/stream.c
#        j. time limit on setup requests     LIBUVC_SETUP_TIMEOUT_MS in src/stream.c
#        k. uvc_check_response               in public header and source
#        l. video check after stops and failed isochronous starts
#
# The fork is PUBLIC (ADR: fork-visibility PUBLIC) — the clone uses NO
# credentials, deploy keys, or tokens. A failure to clone without auth is itself
# a guard failure (the ADR's no-credential requirement).
#
# Usage:
#   scripts/check-libuvc-fork.sh
#
# Exit codes:
#   0  all checks passed
#   1  a check failed (pin drift, missing capability, or unauthenticated clone)
#   2  a precondition is missing (tool/file not found)
#
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "${SCRIPT_DIR}/.." && pwd)"

BUILD_SCRIPT="${REPO_ROOT}/scripts/build-libuvc.sh"
ADR="${REPO_ROOT}/libuvch264src/docs/notes/libuvc-fork-adr.md"
CMAKELISTS="${REPO_ROOT}/CMakeLists.txt"
DOCKERFILE="${REPO_ROOT}/Dockerfile"

FORK_URL="https://github.com/CeraLive/libuvc.git"

PASS_MARK="PASS"
FAIL_MARK="FAIL"
fail_count=0

log()  { printf '[check-fork] %s\n' "$*"; }
ok()   { printf '[check-fork]   %s %s\n' "${PASS_MARK}" "$*"; }
bad()  { printf '[check-fork]   %s %s\n' "${FAIL_MARK}" "$*" >&2; fail_count=$((fail_count + 1)); }
die()  { printf '[check-fork] PRECONDITION ERROR: %s\n' "$*" >&2; exit 2; }

command -v git    >/dev/null 2>&1 || die "git not found on PATH"
command -v grep   >/dev/null 2>&1 || die "grep not found on PATH"
[ -f "${BUILD_SCRIPT}" ] || die "build script not found: ${BUILD_SCRIPT}"
[ -f "${ADR}" ]          || die "ADR not found: ${ADR}"
[ -f "${CMAKELISTS}" ]   || die "CMakeLists.txt not found: ${CMAKELISTS}"

# A 40-char lowercase-hex git object id (ERE — consumed by grep -oE).
SHA_RE='[0-9a-f]{40}'

# --- 1. PIN INTEGRITY -------------------------------------------------------
log "=== 1. Pin integrity (build config SHA vs ADR SHA) ==="

# 1a. Build-side pin: the single FORK_SHA in scripts/build-libuvc.sh.
BUILD_SHA="$(grep -oE 'FORK_SHA="[0-9a-f]{40}"' "${BUILD_SCRIPT}" | head -1 | grep -oE '[0-9a-f]{40}' || true)"
if [ -z "${BUILD_SHA}" ]; then
	bad "could not extract FORK_SHA from ${BUILD_SCRIPT#"${REPO_ROOT}/"}"
else
	log "build-libuvc.sh FORK_SHA = ${BUILD_SHA}"
fi

# 1b. ADR-side pin: the SHA on the GIT_TAG pin line in the ADR's build-pin block,
#     cross-checked against the "Tag/HEAD commit SHA" provenance line. Both must
#     agree and both must equal the build-side pin.
ADR_GITTAG_SHA="$(grep -E '^[[:space:]]*GIT_TAG' "${ADR}" | grep -oE "${SHA_RE}" | head -1 || true)"
ADR_HEAD_SHA="$(grep -iE 'Tag/HEAD commit SHA' "${ADR}" | grep -oE "${SHA_RE}" | head -1 || true)"

if [ -z "${ADR_GITTAG_SHA}" ]; then
	bad "could not extract GIT_TAG pin SHA from ADR"
else
	log "ADR GIT_TAG pin SHA      = ${ADR_GITTAG_SHA}"
fi
if [ -z "${ADR_HEAD_SHA}" ]; then
	bad "could not extract 'Tag/HEAD commit SHA' from ADR"
else
	log "ADR Tag/HEAD SHA         = ${ADR_HEAD_SHA}"
fi

# 1c. Internal ADR consistency: GIT_TAG pin == documented HEAD SHA.
if [ -n "${ADR_GITTAG_SHA}" ] && [ -n "${ADR_HEAD_SHA}" ]; then
	if [ "${ADR_GITTAG_SHA}" = "${ADR_HEAD_SHA}" ]; then
		ok "ADR internally consistent (GIT_TAG pin == Tag/HEAD SHA)"
	else
		bad "ADR self-disagreement: GIT_TAG ${ADR_GITTAG_SHA} != Tag/HEAD ${ADR_HEAD_SHA}"
	fi
fi

# 1d. The core pin-integrity assertion: build pin == ADR pin.
if [ -n "${BUILD_SHA}" ] && [ -n "${ADR_GITTAG_SHA}" ]; then
	if [ "${BUILD_SHA}" = "${ADR_GITTAG_SHA}" ]; then
		ok "pin integrity: build-libuvc.sh SHA matches ADR (${BUILD_SHA})"
	else
		bad "PIN DRIFT: build-libuvc.sh ${BUILD_SHA} != ADR ${ADR_GITTAG_SHA}"
	fi
fi

# 1e. Single-source guard: CMakeLists.txt and Dockerfile must NOT carry a second
#     hardcoded FORK SHA — they delegate to scripts/build-libuvc.sh. A stray fork
#     SHA in either file is a drift vector even if build-libuvc.sh is correct.
if [ -n "${BUILD_SHA}" ]; then
	if grep -q "${BUILD_SHA}" "${CMAKELISTS}"; then
		bad "CMakeLists.txt hardcodes the fork SHA — must delegate to build-libuvc.sh"
	else
		ok "CMakeLists.txt carries no second fork SHA (delegates to build-libuvc.sh)"
	fi
	if [ -f "${DOCKERFILE}" ]; then
		if grep -q "${BUILD_SHA}" "${DOCKERFILE}"; then
			bad "Dockerfile hardcodes the fork SHA — must delegate to build-libuvc.sh"
		else
			ok "Dockerfile carries no second fork SHA (delegates to build-libuvc.sh)"
		fi
	fi
	if grep -q 'scripts/build-libuvc.sh' "${CMAKELISTS}"; then
		ok "CMakeLists.txt references scripts/build-libuvc.sh (single-source build)"
	else
		bad "CMakeLists.txt does not reference scripts/build-libuvc.sh"
	fi
fi

PIN_SHA="${BUILD_SHA:-${ADR_GITTAG_SHA:-}}"
[ -n "${PIN_SHA}" ] || die "no usable pinned SHA resolved; cannot run capability check"

# --- 2. CAPABILITY PRESENCE -------------------------------------------------
log "=== 2. Capability presence (fork @ ${PIN_SHA}) ==="

WORK="$(mktemp -d)"
trap 'rm -rf "$WORK"' EXIT

# SHA-pinned, unauthenticated, shallow fetch (PUBLIC fork — no credentials). The
# git init + fetch --depth 1 + checkout FETCH_HEAD idiom is required: a bare SHA
# cannot be passed to `git clone --branch`. Disable any ambient credential helper
# so the no-auth requirement is actually exercised, not masked by a cached token.
log "cloning ${FORK_URL} @ ${PIN_SHA} (no credentials)"
if ! (
	cd "${WORK}"
	git init -q .
	git remote add origin "${FORK_URL}"
	git \
		-c credential.helper= \
		-c http.https://github.com/.extraheader= \
		fetch -q --depth 1 origin "${PIN_SHA}"
	git checkout -q -f FETCH_HEAD
); then
	bad "unauthenticated clone of fork @ ${PIN_SHA} FAILED (network or pin error)"
	log "=== SUMMARY: ${fail_count} failure(s) ==="
	exit 1
fi
ok "unauthenticated clone of fork @ ${PIN_SHA} succeeded"

# Confirm the checked-out tree is exactly the pinned commit.
GOT_SHA="$(cd "${WORK}" && git rev-parse HEAD)"
if [ "${GOT_SHA}" = "${PIN_SHA}" ]; then
	ok "checked-out HEAD == pinned SHA"
else
	bad "checked-out HEAD ${GOT_SHA} != pinned ${PIN_SHA}"
fi

# 2a. H.265 format enum in the public header.
if grep -rq 'UVC_FRAME_FORMAT_H265' "${WORK}/include"; then
	ok "capability: UVC_FRAME_FORMAT_H265 present in include/"
else
	bad "MISSING capability: UVC_FRAME_FORMAT_H265 not found in include/"
fi

# 2b. UVC 1.5 bcdUVC case in the source. Match 0x0150 case-insensitively so
#     0x0150 / 0x0150u and either letter case all count.
if grep -riq '0x0150' "${WORK}/src"; then
	ok "capability: UVC 1.5 case (0x0150) present in src/"
else
	bad "MISSING capability: UVC 1.5 case (0x0150) not found in src/"
fi

# 2c. Configurable auto-detach option in the fork's CMakeLists.txt.
if [ -f "${WORK}/CMakeLists.txt" ] && grep -q 'LIBUVC_AUTO_DETACH_KERNEL_DRIVER' "${WORK}/CMakeLists.txt"; then
	ok "capability: LIBUVC_AUTO_DETACH_KERNEL_DRIVER option present in fork CMakeLists.txt"
else
	bad "MISSING capability: LIBUVC_AUTO_DETACH_KERNEL_DRIVER not found in fork CMakeLists.txt"
fi

# 2d. Check the pinned source independently of the host libuvc.
interval='^[[:space:]]*uvc_error_t[[:space:]]+uvc_get_stream_ctrl_format_size_interval[[:space:]]*\('
if grep -Eq "$interval" "${WORK}/include/libuvc/libuvc.h" &&
   grep -Eq "$interval" "${WORK}/src/stream.c"; then
	ok "capability: uvc_get_stream_ctrl_format_size_interval in header and source"
else
	bad "MISSING capability: uvc_get_stream_ctrl_format_size_interval in header or source"
fi

# 2e. The element starts every stream with this flag, so its value is part of the contract.
notice='^#define[[:space:]]+UVC_STREAM_NOTIFY_LOSS[[:space:]]+0x02([[:space:]]|$)'
if grep -Eq "$notice" "${WORK}/include/libuvc/libuvc.h" &&
   grep -q 'UVC_STREAM_NOTIFY_LOSS' "${WORK}/src/stream.c"; then
	ok "capability: UVC_STREAM_NOTIFY_LOSS (0x02) in header and source"
else
	bad "MISSING capability: UVC_STREAM_NOTIFY_LOSS (0x02) in header or source"
fi

# 2f. Upstream added this one after v0.0.7, so it shows that the merge is in the pin.
spec='^[[:space:]]*uint16_t[[:space:]]+uvc_get_spec_version[[:space:]]*\('
if grep -Eq "$spec" "${WORK}/include/libuvc/libuvc.h" &&
   grep -Eq "$spec" "${WORK}/src/device.c"; then
	ok "capability: uvc_get_spec_version in header and source"
else
	bad "MISSING capability: uvc_get_spec_version in header or source"
fi

# 2g. The version names the library file that tests/package-contract.sh expects.
if grep -Eq '^[[:space:]]*VERSION[[:space:]]+0\.0\.10[[:space:]]*$' "${WORK}/CMakeLists.txt"; then
	ok "capability: project version 0.0.10 in fork CMakeLists.txt"
else
	bad "MISSING capability: project version 0.0.10 not found in fork CMakeLists.txt"
fi

# 2h. No API names this fix, so look for the library's own test of it.
if [ -f "${WORK}/tests/whole_picture_assertions.c" ]; then
	ok "capability: whole compressed pictures (tests/whole_picture_assertions.c)"
else
	bad "MISSING capability: whole compressed pictures"
fi

# 2i. Without this, some bulk cameras give no picture at the next start.
if grep -Eq 'libusb_clear_halt[[:space:]]*\(' "${WORK}/src/stream.c"; then
	ok "capability: video endpoint cleared on stop (libusb_clear_halt in src/stream.c)"
else
	bad "MISSING capability: video endpoint cleared on stop"
fi

# 2j. Without this, starting a camera that answers nothing never returns.
if grep -q 'LIBUVC_SETUP_TIMEOUT_MS' "${WORK}/src/stream.c"; then
	ok "capability: time limit on setup requests (LIBUVC_SETUP_TIMEOUT_MS in src/stream.c)"
else
	bad "MISSING capability: time limit on setup requests"
fi

# 2k. The element asks every camera once whether it answers, before anything else.
question='^[[:space:]]*uvc_error_t[[:space:]]+uvc_check_response[[:space:]]*\('
if grep -Eq "$question" "${WORK}/include/libuvc/libuvc.h" &&
   grep -Eq "$question" "${WORK}/src/device.c"; then
	ok "capability: uvc_check_response in header and source"
else
	bad "MISSING capability: uvc_check_response in header or source"
fi

# 2l. A successful endpoint clear does not mean the video controls work.
if grep -Fq 'devh->stream_stopped = 1;' "${WORK}/src/stream.c" &&
   grep -Fq 'devh->stream_stopped = 0;' "${WORK}/src/stream.c" &&
   grep -Fq 'devh->unanswered || devh->stream_stopped' "${WORK}/src/device.c" &&
   grep -Fq 'check_stream_closes()' "${WORK}/tests/teardown_assertions.c" &&
   grep -Fq 'config.interface = &bulk;' "${WORK}/tests/teardown_assertions.c" &&
   grep -Fq 'config.interface = &iso;' "${WORK}/tests/teardown_assertions.c"; then
	if grep -A3 -F '} while (ret != UVC_SUCCESS && attempts < 3);' "${WORK}/src/stream.c" |
	   grep -Fq 'strmh->devh->unanswered = 1;' &&
	   grep -Fq 'failed_iso_start();' "${WORK}/tests/frame_assertions.c"; then
		ok "capability: video check after stops and failed isochronous starts"
	else
		bad "MISSING capability: video check after failed isochronous starts"
	fi
else
	bad "MISSING capability: video check after bulk and isochronous stops"
fi

# --- Summary ----------------------------------------------------------------
if [ "${fail_count}" -eq 0 ]; then
	log "=== SUMMARY: ALL CHECKS PASSED (pin integrity + 12 capabilities) ==="
	exit 0
else
	log "=== SUMMARY: ${fail_count} CHECK(S) FAILED ==="
	exit 1
fi

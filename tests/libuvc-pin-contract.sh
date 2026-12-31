#!/usr/bin/env bash
set -euo pipefail
cd "$(dirname "$0")/.."

scratch=$(mktemp -d)
trap 'rm -rf "$scratch"' EXIT
adr=libuvch264src/docs/notes/libuvc-fork-adr.md

# Run the guard on a copy that builds one commit and documents another. It must fail.
guard() {
	local build=$1 documented=$2 failures=$3
	rm -rf "$scratch/tree"
	mkdir -p "$scratch/tree/scripts" "$scratch/tree/$(dirname "$adr")"
	cp CMakeLists.txt Dockerfile "$scratch/tree/"
	cp scripts/check-libuvc-fork.sh "$scratch/tree/scripts/"
	sed -E "s/^FORK_SHA=\"[0-9a-f]{40}\"/FORK_SHA=\"$build\"/" scripts/build-libuvc.sh >"$scratch/tree/scripts/build-libuvc.sh"
	sed -E "/Tag\\/HEAD commit SHA|^[[:space:]]*GIT_TAG/s/[0-9a-f]{40}/$documented/" "$adr" >"$scratch/tree/$adr"

	local rc=0
	bash "$scratch/tree/scripts/check-libuvc-fork.sh" >"$scratch/result" 2>&1 || rc=$?
	cat "$scratch/result"
	test "$rc" = 1
	grep -Fq "SUMMARY: $failures CHECK(S) FAILED" "$scratch/result"
}

reject() {
	local old=$1 failures=$2
	shift 2
	guard "$old" "$old" "$failures"
	grep -Fq "PASS pin integrity: build-libuvc.sh SHA matches ADR ($old)" "$scratch/result"
	grep -Fq 'FAIL MISSING capability: video check after bulk and isochronous stops' "$scratch/result"
	for capability in "$@"; do
		grep -Fq "FAIL MISSING capability: $capability" "$scratch/result"
	done
}

previous=e6620fa0ba59caa74c21aa180eab0b2b21adaf2b
cut=01bb4afc9ebf6a4345654549293b551320601822
uncleared=9f9e0a5bd7e3445032164ec57ba96ca9c147024b
unlimited=19d257b0ea81b6a9490b507e01d95ef65ac50210
unasked=0d07b78b0a86d855bfcc0ba7d11127b0d6cfa7cb
before_bulk_check=62eaabdc6b8b84d3230e77ce0c212b9d2b7dfcbf
before_iso_check=a6599678df4a3772e95432f45cdbda741d155ec0
before_start_check=6dfb045884d126c6f6eca032a7ddf96c96f07842

guard "$before_start_check" "$before_start_check" 1
grep -Fq "PASS pin integrity: build-libuvc.sh SHA matches ADR ($before_start_check)" "$scratch/result"
grep -Fq 'FAIL MISSING capability: video check after failed isochronous starts' "$scratch/result"
echo 'PASS: matching pins that miss a failed isochronous start are rejected'

reject "$before_iso_check" 1
echo 'PASS: matching pins that check video only after bulk stops are rejected'

# This one asks at open, but a successful endpoint clear hides silent video at close.
reject "$before_bulk_check" 1
echo 'PASS: matching pins without the video check after bulk stop are rejected'

# This older fork has the first three capabilities but none of the later ones.
reject f3eda761b69acdfa6c0ffc02119b2bda172b9d46 9 \
	uvc_get_stream_ctrl_format_size_interval UVC_STREAM_NOTIFY_LOSS \
	uvc_get_spec_version 'project version 0.0.10' \
	'whole compressed pictures' 'video endpoint cleared on stop' \
	'time limit on setup requests' uvc_check_response
echo 'PASS: matching pins without exact frame intervals are rejected'

# This one requests exact intervals but cannot tell a callback its stream is lost.
reject 6143e9b3c593bc42e7420ca8a684aac45f68de1f 8 UVC_STREAM_NOTIFY_LOSS \
	uvc_get_spec_version 'project version 0.0.10' \
	'whole compressed pictures' 'video endpoint cleared on stop' \
	'time limit on setup requests' uvc_check_response
echo 'PASS: matching pins without the lost-stream notice are rejected'

# The previous pin has every change of ours but not upstream's 0.0.10.
reject "$previous" 7 uvc_get_spec_version 'project version 0.0.10' \
	'whole compressed pictures' 'video endpoint cleared on stop' \
	'time limit on setup requests' uvc_check_response
echo 'PASS: matching pins from before libuvc 0.0.10 are rejected'

# This one cuts a picture at the size the camera states.
reject "$cut" 5 'whole compressed pictures' 'video endpoint cleared on stop' \
	'time limit on setup requests' uvc_check_response
echo 'PASS: matching pins that cut large pictures are rejected'

# This one stops a bulk camera without clearing its video endpoint.
reject "$uncleared" 4 'video endpoint cleared on stop' 'time limit on setup requests' uvc_check_response
echo 'PASS: matching pins that leave the video endpoint uncleared are rejected'

# With this one, starting a camera that answers nothing never returns.
reject "$unlimited" 3 'time limit on setup requests' uvc_check_response
echo 'PASS: matching pins that wait for a silent camera without a limit are rejected'

# This one cannot tell in time whether a camera answers.
reject "$unasked" 2 uvc_check_response
echo 'PASS: matching pins that cannot ask a camera whether it answers are rejected'

pin=$(sed -nE 's/^FORK_SHA="([0-9a-f]{40})".*/\1/p' scripts/build-libuvc.sh)
guard "$pin" "$previous" 1
grep -Fq "FAIL PIN DRIFT: build-libuvc.sh $pin != ADR $previous" "$scratch/result"
echo 'PASS: a stale ADR commit is rejected'

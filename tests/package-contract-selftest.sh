#!/usr/bin/env bash
# Break the library links of a checked package. package-contract.sh must notice.
set -euo pipefail
deb=$(realpath "${1:?Usage: package-contract-selftest.sh package.deb}")
cd "$(dirname "$0")/.."

scratch=$(mktemp -d)
trap 'rm -rf "$scratch"' EXIT

reject() {
	local link=$1 target=$2 path rc=0
	rm -rf "$scratch/tree"
	dpkg-deb -R "$deb" "$scratch/tree"
	path=$(find "$scratch/tree/usr/lib" -name "$link" -type l)
	test -n "$path"
	ln -sfn "$target" "$path"
	dpkg-deb --root-owner-group --build "$scratch/tree" "$scratch/broken.deb" >/dev/null
	bash tests/package-contract.sh "$scratch/broken.deb" >"$scratch/result" 2>&1 || rc=$?
	cat "$scratch/result"
	test "$rc" = 1
	grep -Fxq "$link does not resolve to libuvc.so.0.0.10" "$scratch/result"
}

reject libuvc.so.0 libuvc.so.0.0.7
reject libuvc.so.0 gstreamer-1.0/libgstlibuvch264src.so
reject libuvc.so libuvc.so.0.0.7
echo 'PASS: packages with a broken libuvc link are rejected'

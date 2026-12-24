#!/usr/bin/env bash
set -euo pipefail
deb=${1:?Usage: package-contract.sh package.deb}
test "$(dpkg-deb -f "$deb" Package)" = gstreamer1.0-libuvcsrc
version=$(dpkg-deb -f "$deb" Version)
test "$(dpkg-deb -f "$deb" Provides)" = "gstreamer1.0-libuvch264src (= $version)"
test "$(dpkg-deb -f "$deb" Replaces)" = gstreamer1.0-libuvch264src
test "$(dpkg-deb -f "$deb" Conflicts)" = gstreamer1.0-libuvch264src
depends='libgstreamer1.0-0 (>= 1.26), libgstreamer-plugins-base1.0-0 (>= 1.26), libusb-1.0-0, libjpeg62-turbo, libc6 (>= 2.41)'
test "$(dpkg-deb -f "$deb" Depends)" = "$depends" || { echo 'Unexpected Depends' >&2; exit 1; }
case "$(dpkg-deb -f "$deb" Architecture)" in
  arm64) triplet=aarch64-linux-gnu ;;
  amd64) triplet=x86_64-linux-gnu ;;
  *) exit 1 ;;
esac
actual=$(dpkg-deb --fsys-tarfile "$deb" | tar -tf - | grep -v '/$' | sort)
expected=$(printf '%s\n' \
  "./usr/lib/$triplet/gstreamer-1.0/libgstlibuvch264src.so" \
  "./usr/lib/$triplet/libuvc.so" \
  "./usr/lib/$triplet/libuvc.so.0" \
  "./usr/lib/$triplet/libuvc.so.0.0.10" | sort)
test "$actual" = "$expected" || { echo 'Unexpected payload' >&2; exit 1; }
# The names alone would also pass with links that lead nowhere or to another file.
unpacked=$(mktemp -d)
trap 'rm -rf "$unpacked"' EXIT
dpkg-deb -x "$deb" "$unpacked"
lib="$unpacked/usr/lib/$triplet"
test ! -L "$lib/libuvc.so.0.0.10" || { echo 'libuvc.so.0.0.10 is a link' >&2; exit 1; }
for link in libuvc.so.0 libuvc.so; do
  if ! test -L "$lib/$link" || ! test "$lib/$link" -ef "$lib/libuvc.so.0.0.10"; then
    echo "$link does not resolve to libuvc.so.0.0.10" >&2
    exit 1
  fi
done
printf 'PASS: package identity, compatibility, Trixie dependency, exact payload and library links\n'

#!/usr/bin/env bash
set -euo pipefail

pattern='^uvc_quality_'
picture=(-R "$pattern" -j 4)
capture=(-E "$pattern" -j 8)
case "${1-}:$#" in
  picture:1) args=("${picture[@]}") ;;
  capture:1) args=("${capture[@]}") ;;
  *) echo 'usage: bash tests/ci-suite.sh <picture|capture>' >&2; exit 2 ;;
esac

scratch=$(mktemp -d "$PWD/build/$1.XXXXXXXX")
trap 'rm -rf "$scratch"' EXIT
list() { ctest --test-dir build --show-only=json-v1 "$@"; }
python3 -B tests/ci_results_test.py
list > "$scratch/full.json"
python3 tests/ci_inventory.py < "$scratch/full.json"
list "${picture[@]}" > "$scratch/picture.json"
list "${capture[@]}" > "$scratch/capture.json"
python3 tests/ci_results.py "$scratch"
ctest --test-dir build "${args[@]}" --output-on-failure --no-tests=error \
  --output-junit "$scratch/results.xml"
python3 tests/ci_results.py "$scratch" "$1"

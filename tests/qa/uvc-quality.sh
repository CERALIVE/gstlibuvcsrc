#!/usr/bin/env bash
set -euo pipefail
umask 077
cd "$(dirname "${BASH_SOURCE[0]}")/../.."
exec timeout -k 5 240 python3 -EBs tests/qa/quality.py "$@"

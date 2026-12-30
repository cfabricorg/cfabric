#!/usr/bin/env bash
# Run the cfpkg package cases sequentially with the freshly built cfabric/cfpkg.
# Unlike compiling the Rust test harness with Cargo, every package in these
# cases is compiled by cfpkg using cfabric.  Keep going after a failure so the
# complete failing set is visible in one run.
set -uo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
cd "$ROOT"

LOG_DIR="${LOG_DIR:-$ROOT/target/host/dev/cfpkg-compile-all}"
LOG="$LOG_DIR/tests.log"
mkdir -p "$LOG_DIR"

if [[ "${SKIP_BUILD:-0}" != "1" ]]; then
  echo "== building cfabric/cfpkg =="
  if ! ./cfpkg task build >"$LOG_DIR/build.log" 2>&1; then
    echo "FAIL build (see $LOG_DIR/build.log)"
    tail -n 40 "$LOG_DIR/build.log"
    exit 1
  fi
fi

BIN_DIR="$ROOT/target/host/dev/bin"
export CFPKG_TEST_BIN_DIR="$BIN_DIR"
export CFABRIC="${CFABRIC:-$BIN_DIR/cfabric}"
export CFPKG="${CFPKG:-$BIN_DIR/cfpkg}"
export CFPKG_OFFLINE="${CFPKG_OFFLINE:-1}"

echo "== cfpkg compile cases (cfabric: $CFABRIC) =="
python3 tests/cfpkg/test_cfpkg.py --keep-going 2>&1 | tee "$LOG"
status=${PIPESTATUS[0]}

if (( status != 0 )); then
  echo "FAIL cfpkg compile cases (see $LOG)"
  exit "$status"
fi

echo "PASS cfpkg compile cases"

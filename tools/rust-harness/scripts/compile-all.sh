#!/usr/bin/env bash
# Compile every Rust test-harness crate sequentially and unattended.
set -uo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../../.." && pwd)"
cd "$ROOT"

MANIFEST="tools/rust-harness/Cargo.toml"
LOG_DIR="${LOG_DIR:-$ROOT/target/host/dev/compile-all}"
mkdir -p "$LOG_DIR"

CRATES=(
  cf-harness-support
  cf-harness-snapshots
  cf-harness-inline
  cf-harness-proptest
  cf-harness-cfpkg-snap
  cf-harness-cfpkg-proptest
  cf-harness-cfpkg-files
  cf-harness-oracle
  cf-harness-cfpkg-oracle
)

if [[ "${CLEAN:-0}" == "1" ]]; then
  echo "== cleaning Rust harness target =="
  cargo clean --manifest-path "$MANIFEST" >/dev/null 2>&1 || true
fi

if [[ "${SKIP_BUILD:-0}" != "1" ]]; then
  echo "== building cfabric/cfpkg =="
  if ! ./cfpkg task build >"$LOG_DIR/build.log" 2>&1; then
    echo "FAIL build (see $LOG_DIR/build.log)"
    tail -n 40 "$LOG_DIR/build.log"
    exit 1
  fi
fi

export CFABRIC="${CFABRIC:-$ROOT/target/host/dev/bin/cfabric}"
export CFPKG="${CFPKG:-$ROOT/target/host/dev/bin/cfpkg}"
export CARGO_TARGET_DIR="${CARGO_TARGET_DIR:-$ROOT/target/host/dev/rust-harness}"
export CARGO_TERM_COLOR="${CARGO_TERM_COLOR:-never}"
if [[ "${OFFLINE:-0}" == "1" ]]; then
  export CARGO_NET_OFFLINE=true
fi

if [[ "${RUN:-0}" == "1" ]]; then
  echo "Mode: compile + run tests ($MANIFEST)"
else
  echo "Mode: compile only ($MANIFEST)"
fi

passed=()
failed=()

for crate in "${CRATES[@]}"; do
  echo "== $crate =="
  log="$LOG_DIR/$crate.log"
  if [[ "${RUN:-0}" == "1" ]]; then
    cmd=(cargo test --locked --manifest-path "$MANIFEST" -p "$crate")
  else
    cmd=(cargo test --locked --manifest-path "$MANIFEST" -p "$crate" --no-run)
  fi
  if "${cmd[@]}" >"$log" 2>&1; then
    echo "PASS $crate"
    passed+=("$crate")
  else
    echo "FAIL $crate (see $log)"
    tail -n 30 "$log" | sed 's/^/  /'
    failed+=("$crate")
    if [[ "${FAIL_FAST:-0}" == "1" ]]; then
      break
    fi
  fi
done

echo
echo "== summary =="
echo "passed: ${#passed[@]}"
for crate in "${passed[@]}"; do echo "  PASS $crate"; done
echo "failed: ${#failed[@]}"
for crate in "${failed[@]}"; do echo "  FAIL $crate"; done

if (( ${#failed[@]} > 0 )); then
  exit 1
fi

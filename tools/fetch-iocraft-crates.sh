#!/bin/sh
# Build cfpkg, import a scratch copy of iocraft, fetch its external crates
# online into CFPKG_HOME, and attempt a check.
#
# Environment overrides:
#   IOCRAFT_SRC=/tmp/iocraft-test          upstream iocraft checkout
#   IOCRAFT_WORK=/tmp/iocraft-cfpkg-work   scratch cfpkg workspace
#   CFPKG_HOME=$HOME/.cache/cfpkg          cfpkg cache directory
#   CFPKG_USE_CARGO_CACHE=1                reuse existing Cargo caches read-only
set -eu

REPO=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
IOCRAFT_SRC=${IOCRAFT_SRC:-/tmp/iocraft-test}
WORK=${IOCRAFT_WORK:-/tmp/iocraft-cfpkg-work}
CFPKG_HOME=${CFPKG_HOME:-$HOME/.cache/cfpkg}

if [ ! -f "$IOCRAFT_SRC/packages/iocraft/Cargo.toml" ] ||
   [ ! -d "$IOCRAFT_SRC/packages/iocraft-macros" ]; then
    echo "fetch-iocraft-crates: iocraft checkout not found at '$IOCRAFT_SRC'" >&2
    echo "Set IOCRAFT_SRC to the ccbrown/iocraft checkout directory." >&2
    exit 1
fi

export CFPKG_HOME
export CFPKG_OFFLINE=0
export CFPKG_USE_CARGO_CACHE=${CFPKG_USE_CARGO_CACHE:-1}

echo "==> Building cfpkg"
make -C "$REPO" cfpkg

echo "==> Preparing scratch workspace at $WORK"
mkdir -p "$WORK"
# Preserve the generated lockfile and target directory across refreshes so
# incremental cfpkg/cfabric checks can reuse build and per-crate check caches.
preserve_target="$WORK/.preserve-target"
preserve_lock="$WORK/.preserve-lock"
rm -rf "$preserve_target" "$preserve_lock"
if [ -z "${IOCRAFT_CLEAN:-}" ]; then
    if [ -d "$WORK/packages/iocraft/target" ]; then
        mv "$WORK/packages/iocraft/target" "$preserve_target"
    fi
    if [ -f "$WORK/packages/iocraft/cfpkg.lock" ]; then
        cp "$WORK/packages/iocraft/cfpkg.lock" "$preserve_lock"
    fi
fi
rm -rf "$WORK/packages"
cp -R "$IOCRAFT_SRC/packages" "$WORK/packages"
if [ -d "$preserve_target" ]; then
    mv "$preserve_target" "$WORK/packages/iocraft/target"
fi
if [ -f "$preserve_lock" ]; then
    cp "$preserve_lock" "$WORK/packages/iocraft/cfpkg.lock"
fi
rm -rf "$preserve_target" "$preserve_lock"

echo "==> Importing iocraft Cargo manifest"
"$REPO/cfpkg" import-cargo --best-effort \
    "$WORK/packages/iocraft/Cargo.toml"

cd "$WORK/packages/iocraft"

echo "==> Fetching non-default-feature dependency graph"
"$REPO/cfpkg" tree --no-default-features

echo "==> Fetching default-feature dependency graph"
"$REPO/cfpkg" tree

echo "==> Attempting cfpkg check (frontend gaps may still fail)"
set +e
"$REPO/cfpkg" check --no-default-features
check_status=$?
set -e
if [ "$check_status" -ne 0 ]; then
    echo "==> cfpkg check exited with status $check_status" >&2
    echo "    Downloaded crates are cached under $CFPKG_HOME." >&2
fi

echo "==> Done. cfpkg workspace: $WORK"
echo "==> Crate cache: $CFPKG_HOME"

#!/usr/bin/env bash
# Configures, builds and tests the given presets (default: asan and release).
# Presets are built one after another; tests within a preset run in parallel.
set -euo pipefail
cd "$(dirname "$0")/.."

if [ $# -eq 0 ]; then
  set -- asan release
fi
for preset in "$@"; do
  echo "== $preset"
  cmake --preset "$preset"
  cmake --build --preset "$preset"
  ctest --preset "$preset" -j 8
done

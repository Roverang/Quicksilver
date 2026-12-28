#!/usr/bin/env bash
# Unpacks the archive in dist/ and tests the binary that users would get.
set -euo pipefail
cd "$(dirname "$0")/.."

(cd dist && sha256sum -c SHA256SUMS)
directory=$(mktemp -d)
trap 'rm -rf "$directory"' EXIT
tar -x -C "$directory" -f dist/quicksilver-*.tar.gz
export QUICKSILVER_BIN
QUICKSILVER_BIN=$(echo "$directory"/quicksilver-*/quicksilver)

"$QUICKSILVER_BIN" --help >/dev/null
echo "Newest glibc symbol: $(objdump -T "$QUICKSILVER_BIN" | grep -oE 'GLIBC_[0-9.]+' | sort -V | tail -1)"
python3 scripts/demo.py "$QUICKSILVER_BIN" | tail -1
for test in server stress expiration memory; do
  python3 -B "tests/integration/${test}_test.py" 2>&1 | tail -3
done

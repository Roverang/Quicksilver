#!/usr/bin/env bash
# Builds the Linux x86-64 release archive and its checksum in dist/. Needs Docker.
#
#   scripts/build_release.sh VERSION
#
# The binary is built twice in new containers, and the script fails unless both
# archives are identical. The old base system keeps the binary usable on every
# distribution with glibc 2.35 or later; the C++ runtime is linked statically.
set -euo pipefail
cd "$(dirname "$0")/.."

version=${1:?usage: scripts/build_release.sh VERSION}
image=ubuntu:22.04@sha256:f8094bc50f643efc04935a4bc01e4050c7e117cfaefc6653c8215aa876f7762f
name=quicksilver-$version-linux-x86_64
epoch=$(git log -1 --format=%ct)  # Archive dates come from the commit, not the clock.

build() {  # build OUTPUT_DIRECTORY
  mkdir -p "$1"
  git archive HEAD | docker run --rm -i --platform linux/amd64 -e NAME="$name" -e EPOCH="$epoch" \
    "$image" bash -euc '
      exec 3>&1 >&2
      export DEBIAN_FRONTEND=noninteractive
      mkdir /src && tar -x -C /src
      apt-get update -qq
      apt-get install -y -qq --no-install-recommends cmake g++ ninja-build >/dev/null
      cmake -S /src -B /build -G Ninja -DCMAKE_BUILD_TYPE=Release -DQUICKSILVER_BUILD_TESTS=OFF \
        -DCMAKE_EXE_LINKER_FLAGS="-static-libstdc++ -static-libgcc"
      cmake --build /build --target quicksilver
      g++ --version | head -1
      mkdir -p "/out/$NAME"
      strip -o "/out/$NAME/quicksilver" /build/quicksilver
      cp /src/LICENSE /src/README.md "/out/$NAME"
      chmod 755 "/out/$NAME/quicksilver"
      tar -C /out --sort=name --mtime="@$EPOCH" --owner=0 --group=0 --numeric-owner \
        -c "$NAME" | gzip -9n >&3
    ' >"$1/$name.tar.gz"
}

rm -rf dist
build dist
build dist/second
cmp "dist/$name.tar.gz" "dist/second/$name.tar.gz"
rm -r dist/second
(cd dist && sha256sum "$name.tar.gz" >SHA256SUMS && cat SHA256SUMS)
echo "Both builds are identical."

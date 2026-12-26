#!/usr/bin/env bash
# Build the release files of the libretro core for the Allwinner H700. Needs aarch64 Linux: see the packages in
# .github/workflows/h700.yml. usage: build.sh <version> <output folder>
#   flycast-h700-<version>-aarch64.tar.gz   flycast_libretro.so, LICENSE
#   flycast-h700-<version>-source.tar.gz    the complete source of that file
set -euo pipefail
version="$1"; mkdir -p "$2"; out="$(cd "$2" && pwd)"
[[ "$(uname -m)" == aarch64 ]] || { echo "build this on aarch64" >&2; exit 1; }
here="$(cd "$(dirname "$0")" && pwd)"
time="$(git -C "$here" show -s --format=%ct HEAD)"
work=/tmp/flycast-h700-build # always the same, because the core contains paths
rm -rf "$work"; mkdir "$work"

# Build from the source archive, so that it is known to be complete
source="$("$here/make-source.sh" "$work")"
mv "$source" "$out/flycast-h700-$version-source.tar.gz"
mkdir "$work/src"; tar -xzf "$out/flycast-h700-$version-source.tar.gz" -C "$work/src" --strip-components=1

flags='-mcpu=cortex-a53 -O3 -DNDEBUG'
cmake -S "$work/src" -B "$work/build" -DLIBRETRO=ON -DUSE_GLES=ON -DCMAKE_BUILD_TYPE=Release \
  -DCMAKE_C_FLAGS_RELEASE="$flags" -DCMAKE_CXX_FLAGS_RELEASE="$flags"
cmake --build "$work/build" --parallel "$(nproc)"

mkdir "$work/dist"
strip --strip-unneeded -o "$work/dist/flycast_libretro.so" "$work/build/flycast_libretro.so"
cp "$work/src/LICENSE" "$work/dist/"
chmod 644 "$work"/dist/*
tar --owner=0 --group=0 --numeric-owner --mtime="@$time" -C "$work/dist" -c flycast_libretro.so LICENSE |
  gzip -n9 >"$out/flycast-h700-$version-aarch64.tar.gz"
cd "$out"; sha256sum "flycast-h700-$version"-*.tar.gz | tee SHA256SUMS

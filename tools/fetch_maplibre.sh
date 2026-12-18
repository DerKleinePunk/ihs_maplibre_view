#!/bin/sh
# Downloads the pinned MapLibre Native packages (maplibre-native-ffi release)
# for one architecture and unpacks them into third_party/maplibre/<arch>/,
# with include/ and lib/ as native/CMakeLists.txt expects (MLN_DIR).
#
#   tools/fetch_maplibre.sh arm64|x64
#
# Upstream v0.202612.5, whose C library is mln-rs (the Rust
# rewrite of MapLibre Native) instead of the C++ engine. It goes to
# third_party/maplibre-mln-rs/<arch>/, so the pinned C++ build of main stays
# untouched; pass -DMLN_DIR=<that dir> to cmake.
#
# The archives are checked against the SHA-256 sums below. Nothing of it is
# committed.
set -eu

VERSION=v0.202612.5
BASE=https://github.com/maplibre/maplibre-native-ffi/releases/download/$VERSION

arch=${1:?usage: $0 arm64|x64}
case $arch in
  arm64)
    C_SUM=8e57cbd387e9a4d90013ef176e5058eccde7d13ab355b734562463a2f998ffba
    G_SUM=cb3566e4c3c665d656429d86de6155b35756eac31c9c3c6518ba325e7662a88f ;;
  x64)
    C_SUM=026ec83ebbc60e524801a36be8bd8fdaa6e336cfd296f21774dadb5ce354ebbb
    G_SUM=af53941e5dbe89458e40784545967eaf9e457ff16b83cec28a30430403331376 ;;
  *) echo "unknown architecture: $arch" >&2; exit 2 ;;
esac

root=$(cd "$(dirname "$0")/.." && pwd)
out=$root/third_party/maplibre-mln-rs/$arch
dl=$root/third_party/maplibre-mln-rs/download/$VERSION
mkdir -p "$out" "$dl"

fetch() {
  base=$1 name=$2 sum=$3
  if [ ! -f "$dl/$name" ]; then
    curl -fL --retry 3 -o "$dl/$name.part" "$base/$name"
    mv "$dl/$name.part" "$dl/$name"
  fi
  echo "$sum  $dl/$name" | sha256sum -c -
}

c=maplibre-native-c-linux-gnu-$arch.tar.gz
g=maplibre-native-ffi-gobject-linux-gnu-$arch.tar.gz
fetch "$BASE" "$c" "$C_SUM"
fetch "$BASE" "$g" "$G_SUM"

tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
tar -xzf "$dl/$c" -C "$tmp"
tar -xzf "$dl/$g" -C "$out"
cp "$tmp"/maplibre-native-c-linux-gnu-$arch/lib/libmaplibre-native-c.so "$out/lib/"
mkdir -p "$out/share/licenses"
cp -r "$tmp"/maplibre-native-c-linux-gnu-$arch/share/maplibre-native-c/licenses/. "$out/share/licenses/"
echo "MapLibre Native $VERSION / mln-rs ($arch) in $out"

#!/bin/sh
# Downloads the pinned MapLibre Native packages (maplibre-native-ffi release)
# for one architecture and unpacks them into third_party/maplibre/<arch>/,
# with include/ and lib/ as native/CMakeLists.txt expects (MLN_DIR).
#
#   tools/fetch_maplibre.sh arm64|x64
#
# Probe branch: upstream v0.202612.3, whose C library is mln-rs (the Rust
# rewrite of MapLibre Native) instead of the C++ engine. It goes to
# third_party/maplibre-mln-rs/<arch>/, so the pinned C++ build of main stays
# untouched; pass -DMLN_DIR=<that dir> to cmake.
#
# The archives are checked against the SHA-256 sums below. Nothing of it is
# committed.
set -eu

VERSION=v0.202612.3
BASE=https://github.com/maplibre/maplibre-native-ffi/releases/download/$VERSION

arch=${1:?usage: $0 arm64|x64}
case $arch in
  arm64)
    C_SUM=2cf3d1d05ebaf0def23a041cd55015bbdf2253b03eabd261cc09546e8dd5ac63
    G_SUM=dfb9e793fb2086b8b962512f9112e9bb023f25bfe761c83d968a756453b0c305 ;;
  x64)
    C_SUM=4d9e9e393a54220768dc5ea44e4c747cabb46aa3edf9ac414668e4c3de187fef
    G_SUM=3a8e2ba1f2da34dceb8b9a36f0679decfa35506493884f806e733ce97d2b247c ;;
  *) echo "unknown architecture: $arch" >&2; exit 2 ;;
esac

root=$(cd "$(dirname "$0")/.." && pwd)
out=$root/third_party/maplibre-mln-rs/$arch
dl=$root/third_party/maplibre-mln-rs/download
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

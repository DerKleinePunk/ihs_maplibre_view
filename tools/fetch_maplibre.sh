#!/bin/sh
# Downloads the pinned MapLibre Native packages (maplibre-native-ffi release)
# for one architecture and unpacks them into third_party/maplibre/<arch>/,
# with include/ and lib/ as native/CMakeLists.txt expects (MLN_DIR).
#
#   tools/fetch_maplibre.sh arm64|x64
#
# The C library comes from our fork's release: upstream v0.202611.0 plus
# patches/maplibre-native/0087-ubo-defrag-aligned-occupancy.patch, which stops
# the uniform buffer pool from growing without bound on the Raspberry Pi 4
# (https://github.com/DerKleinePunk/maplibre-native-ffi/issues/1). The GObject
# binding is upstream's, unchanged.
#
# The archives are checked against the SHA-256 sums below. Nothing of it is
# committed.
set -eu

VERSION=v0.202611.0
C_VERSION=$VERSION-carnine.1
BASE=https://github.com/maplibre/maplibre-native-ffi/releases/download/$VERSION
C_BASE=https://github.com/DerKleinePunk/maplibre-native-ffi/releases/download/$C_VERSION

arch=${1:?usage: $0 arm64|x64}
case $arch in
  arm64)
    C_SUM=8b4649010165594b087d7772001dc7655eddaf98177c1fc8003f3bd1051da990
    G_SUM=52b7baabb2be58d6dbe300957c18dce659f729e397319732a696355d42ce868b ;;
  x64)
    C_SUM=81574bd838aff332d6fc17f6e24166c36070196829a61a362a17956b31341f72
    G_SUM=ba130da110ce66d301dd24ef75724b674a157e8044dce1fb5a0bd0ea556568da ;;
  *) echo "unknown architecture: $arch" >&2; exit 2 ;;
esac

root=$(cd "$(dirname "$0")/.." && pwd)
out=$root/third_party/maplibre/$arch
dl=$root/third_party/maplibre/download
mkdir -p "$out" "$dl"

fetch() {
  base=$1 name=$2 sum=$3
  if [ ! -f "$dl/$name" ]; then
    curl -fL --retry 3 -o "$dl/$name.part" "$base/$name"
    mv "$dl/$name.part" "$dl/$name"
  fi
  echo "$sum  $dl/$name" | sha256sum -c -
}

c=maplibre-native-c-linux-gnu-$arch-egl-$C_VERSION.tar.gz
g=maplibre-native-ffi-gobject-linux-gnu-$arch.tar.gz
fetch "$C_BASE" "$c" "$C_SUM"
fetch "$BASE" "$g" "$G_SUM"

tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
tar -xzf "$dl/$c" -C "$tmp"
tar -xzf "$dl/$g" -C "$out"
cp "$tmp"/maplibre-native-c-linux-gnu-$arch-egl/lib/libmaplibre-native-c.so "$out/lib/"
mkdir -p "$out/share/licenses"
cp -r "$tmp"/maplibre-native-c-linux-gnu-$arch-egl/share/maplibre-native-c/licenses/. "$out/share/licenses/"
echo "MapLibre Native $C_VERSION ($arch) in $out"

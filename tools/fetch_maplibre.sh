#!/bin/sh
# Downloads the pinned MapLibre Native packages (maplibre-native-ffi release)
# for one architecture and unpacks them into third_party/maplibre/<arch>/,
# with include/ and lib/ as native/CMakeLists.txt expects (MLN_DIR).
#
#   tools/fetch_maplibre.sh arm64|x64
#
# The archives are checked against the SHA-256 sums below. Nothing of it is
# committed.
set -eu

VERSION=v0.202611.0
BASE=https://github.com/maplibre/maplibre-native-ffi/releases/download/$VERSION

arch=${1:?usage: $0 arm64|x64}
case $arch in
  arm64)
    C_SUM=32267eceaf5d781ded53057f5825855cc2fbf06ace231486852df38a91913d04
    G_SUM=52b7baabb2be58d6dbe300957c18dce659f729e397319732a696355d42ce868b ;;
  x64)
    C_SUM=6de4757fc6b2af8ba1d03e7696831708c8128745bd4cf12aba9981412dfda032
    G_SUM=ba130da110ce66d301dd24ef75724b674a157e8044dce1fb5a0bd0ea556568da ;;
  *) echo "unknown architecture: $arch" >&2; exit 2 ;;
esac

root=$(cd "$(dirname "$0")/.." && pwd)
out=$root/third_party/maplibre/$arch
dl=$root/third_party/maplibre/download
mkdir -p "$out" "$dl"

fetch() {
  name=$1 sum=$2
  if [ ! -f "$dl/$name" ]; then
    curl -fL --retry 3 -o "$dl/$name.part" "$BASE/$name"
    mv "$dl/$name.part" "$dl/$name"
  fi
  echo "$sum  $dl/$name" | sha256sum -c -
}

c=maplibre-native-c-linux-gnu-$arch-egl.tar.gz
g=maplibre-native-ffi-gobject-linux-gnu-$arch.tar.gz
fetch "$c" "$C_SUM"
fetch "$g" "$G_SUM"

tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
tar -xzf "$dl/$c" -C "$tmp"
tar -xzf "$dl/$g" -C "$out"
cp "$tmp"/maplibre-native-c-linux-gnu-$arch-egl/lib/libmaplibre-native-c.so "$out/lib/"
mkdir -p "$out/share/licenses"
cp -r "$tmp"/maplibre-native-c-linux-gnu-$arch-egl/share/maplibre-native-c/licenses/. "$out/share/licenses/"
echo "MapLibre Native $VERSION ($arch) in $out"

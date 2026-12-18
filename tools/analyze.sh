#!/usr/bin/env bash
# Static analysis and tests, the same steps as CI (.github/workflows/ci.yml).
#
#   tools/analyze.sh          everything below
#   tools/analyze.sh build    only compile: native tests and the plugin as an
#                             object file (CodeQL traces this, codeql.yml)
#
# Tools come from the PATH or from these variables:
#   FLUTTER       flutter binary (default: flutter)
#   CLANG_TIDY    clang-tidy (default: clang-tidy)
#   CLANG_FORMAT  clang-format (default: clang-format)
#   CPPCHECK      cppcheck (default: cppcheck)
#   CXX           compiler for the plugin object (default: c++)
#
# The plugin itself (native/src/maplibre_view.cc) needs headers from
# outside this repository:
#   IHS_SOURCE_DIR  ivi-homescreen checkout (shared/include)
#   IHS_BUILD_DIR   optional: shell build directory with the generated
#                   ihs/ihs_export.h; without it a generic one is written
#                   to the analysis directory (it only defines IHS_EXPORT)
#   MLN_DIR         optional: MapLibre packages (default:
#                   third_party/maplibre-mln-rs/x64, see tools/fetch_maplibre.sh)
# Without IHS_SOURCE_DIR the plugin is skipped with a note; with
# REQUIRE_PLUGIN=1 (CI) that is an error instead.
set -euo pipefail

cd "$(dirname "$0")/.."
MODE=${1:-all}
FLUTTER=${FLUTTER:-flutter}
CLANG_TIDY=${CLANG_TIDY:-clang-tidy}
CLANG_FORMAT=${CLANG_FORMAT:-clang-format}
CPPCHECK=${CPPCHECK:-cppcheck}
CXX=${CXX:-c++}
BUILD=${BUILD:-build/analyze}
MLN_DIR=${MLN_DIR:-third_party/maplibre-mln-rs/x64}

step() { printf '\n== %s\n' "$*"; }

# Sets plugin_flags (and export_dir, mln_include) when the plugin's headers
# are there; leaves plugin_flags empty otherwise.
plugin_flags=()
setup_plugin() {
  if [[ -z "${IHS_SOURCE_DIR:-}" ]]; then
    if [[ "${REQUIRE_PLUGIN:-0}" == 1 ]]; then
      echo "maplibre_view.cc needs IHS_SOURCE_DIR (REQUIRE_PLUGIN=1)" >&2
      exit 1
    fi
    echo "maplibre_view.cc skipped (set IHS_SOURCE_DIR)"
    return
  fi
  if [[ -n "${IHS_BUILD_DIR:-}" ]]; then
    export_dir="$IHS_BUILD_DIR/shared/include"
  else
    export_dir="$BUILD/ihs_export"
    mkdir -p "$export_dir/ihs"
    cat >"$export_dir/ihs/ihs_export.h" <<'EOF'
// Written by tools/analyze.sh for the analysis only; the real one comes from
// CMake's generate_export_header in the shell build.
#pragma once
#define IHS_EXPORT __attribute__((visibility("default")))
#define IHS_NO_EXPORT __attribute__((visibility("hidden")))
#define IHS_DEPRECATED __attribute__((__deprecated__))
#define IHS_DEPRECATED_EXPORT IHS_EXPORT IHS_DEPRECATED
#define IHS_DEPRECATED_NO_EXPORT IHS_NO_EXPORT IHS_DEPRECATED
EOF
  fi
  mln_include="$MLN_DIR/include/maplibre-native-ffi-gobject-0"
  if [[ ! -f "$mln_include/maplibre-native-ffi.h" ]]; then
    echo "no MapLibre headers in $MLN_DIR: run tools/fetch_maplibre.sh x64" >&2
    exit 1
  fi
  local glib_flags
  read -r -a glib_flags <<<"$(pkg-config --cflags glib-2.0 gobject-2.0 gio-2.0)"
  plugin_flags=(-std=c++17 -Inative/src -I"$IHS_SOURCE_DIR/shared/include"
    -I"$export_dir" -I"$mln_include" "${glib_flags[@]}")
}

native_build() {
  step "native build and tests"
  cmake -S native -B "$BUILD" -DCMAKE_EXPORT_COMPILE_COMMANDS=ON >/dev/null
  cmake --build "$BUILD"
  ctest --test-dir "$BUILD" --output-on-failure
  if ((${#plugin_flags[@]})); then
    step "compile maplibre_view.cc (-Wall -Wextra -Werror)"
    "$CXX" "${plugin_flags[@]}" -Wall -Wextra -Werror -fPIC \
      -c native/src/maplibre_view.cc -o "$BUILD/maplibre_view.o"
  fi
}

mkdir -p "$BUILD"
setup_plugin

if [[ "$MODE" == build ]]; then
  native_build
  step "build done"
  exit 0
fi

step "dart format"
"$FLUTTER" pub get >/dev/null
dart_bin="$(dirname "$(command -v "$FLUTTER")")/dart"
"$dart_bin" format --output=none --set-exit-if-changed lib test

step "flutter analyze"
"$FLUTTER" analyze --fatal-infos lib test

step "flutter test"
"$FLUTTER" test

step "clang-format"
mapfile -t native_files < <(git ls-files 'native/*.cc' 'native/*.h')
"$CLANG_FORMAT" --dry-run --Werror "${native_files[@]}"

native_build

step "clang-tidy"
"$CLANG_TIDY" --quiet -p "$BUILD" native/test/view_config_test.cc
if ((${#plugin_flags[@]})); then
  "$CLANG_TIDY" --quiet native/src/maplibre_view.cc -- "${plugin_flags[@]}"
fi

step "cppcheck"
cppcheck_dirs=(native/test)
cppcheck_includes=(-I native/src)
if ((${#plugin_flags[@]})); then
  cppcheck_dirs+=(native/src)
  cppcheck_includes+=(-I "$IHS_SOURCE_DIR/shared/include" -I "$export_dir"
    -I "$mln_include")
fi
# --library=gtk: GLib's macros (G_DEFINE_AUTOPTR_CLEANUP_FUNC and friends).
"$CPPCHECK" --enable=warning,performance,portability --platform=unix64 \
  --library=posix --library=gtk --inline-suppr --quiet --std=c++17 \
  --check-level=exhaustive --error-exitcode=1 "${cppcheck_includes[@]}" \
  "${cppcheck_dirs[@]}"

step "sanitizers (address, undefined) on the native tests"
cmake -S native -B "$BUILD-asan" -DMLV_SANITIZE=ON >/dev/null
cmake --build "$BUILD-asan"
ctest --test-dir "$BUILD-asan" --output-on-failure

step "all checks passed"

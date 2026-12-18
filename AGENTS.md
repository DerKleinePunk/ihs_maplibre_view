# ihs_maplibre_view – notes for agents and contributors

`CLAUDE.md` points to this file. Everything in this repository is in English:
code, comments, docs and commit messages.

## What it is

MapLibre Native as a platform view for ivi-homescreen 3.0 (Flutter on
embedded Linux). A native plugin renders the map and hands frames to the shell;
a small Dart package creates the view and drives it over FFI. The main user is
[flutter_local_map](https://github.com/DerKleinePunk/flutter_local_map)
(`MapConfig.renderer: MapRenderer.maplibre`), on a Raspberry Pi 4.

Read [README.md](README.md) first (frame paths, building, environment
variables, API) and [CHANGELOG.md](CHANGELOG.md).

## Layout

```
lib/src/maplibre_view.dart   widget, gestures, platform view controller
lib/src/native_api.dart      dart:ffi binding (camera, gesture, pointer, style, GeoJSON, status)
native/src/maplibre_view.cc  the plugin: view thread, GL texture or dma-buf ring,
                             frame pacing, parking under a map key (one file, ~2200 lines)
native/src/view_config.h     creation params and path selection, unit-tested
native/test/                 device-free native tests (ParseConfig, fuzzed)
tools/                       fetch pinned headers and libraries, analyze.sh (= CI)
example/                     full-screen map with test switches (MLV_* variables)
```

## Build and check

Flutter **3.47.5**, the same as CI.

```sh
tools/fetch_maplibre.sh x64          # or arm64; mln-rs release v0.202612.5,
                                     # SHA-256 checked, into third_party/maplibre-mln-rs/<arch>
IHS_SOURCE_DIR=<ivi-homescreen> tools/analyze.sh          # everything CI runs
IHS_SOURCE_DIR=<ivi-homescreen> tools/analyze.sh build    # only compile
```

`analyze.sh` needs clang-format, clang-tidy and cppcheck for the full run.
cmake finds the fetched libraries by itself; for a device build fetch `arm64`
and pass the toolchain file (see README). The plugin itself needs a shell with a
GPU; CI only compiles and analyses it.

## Pitfalls

- **Pointer input path** (`MaplibreNativeApi.pointerInput`): MapLibre's own
  recognizer moves the camera from raw pointers. `onGesture` only reports:
  begin with the first finger down, end with the last one up, one-finger moves
  as they happen, pinches from Flutter's scale recognizer. The values are not
  what MapLibre applied (double-tap zoom, glide). Hosts read `getCamera` after
  the end, and add reported pans as **vectors**: during a pinch the focal
  point swings back and forth per event.
- **Async calls report "posted", not "done".** `setGeoJson`, `setStyleJson`,
  `camera` return `true` once the call is queued. GeoJSON and style images are
  kept and set again after every style load; anything else a host sends before
  the style is loaded may be lost. There is no "style loaded" signal yet (#5).
- **Sizes are physical pixels, positions logical** (#6). On a pixel ratio of 1
  this does not matter; otherwise it does.
- **Parking:** with `mapKey` the native map outlives the widget for `keepAlive`.
  Target devices often have no real-time clock and set the time after boot,
  also backwards: hosts that track the parked time should use a monotonic
  clock.
- A view disposed while `create` is still pending is disposed once the shell
  answers. Keep that when changing `_ViewController`.
- Widget tests of gestures need a competing recognizer (e.g. a parent
  `GestureDetector(onTap: …)`); without one the scale recognizer wins the arena
  at once and hides slop-related bugs.

## Tests

- Every fix comes with a test that fails without it. Check that before
  committing.
- Dart: `FakeApi` and a mocked `flutter/platform_views` channel
  (`test/maplibre_view_test.dart`).
- Native: `native/test/`, also under AddressSanitizer and UBSan.
- Behaviour that only shows on a device (frames, memory, gestures) is tested
  there by hand; a PR says whether it was.

## Contributing

- Work on a branch, pull request to `main`. Tags and releases are made by the
  maintainer.
- Pin everything: downloads by version and SHA-256, git dependencies by
  commit or tag.
- C++: Google style (`.clang-format`), `.clang-tidy` rules; an exception gets
  `NOLINT` with the reason next to it.
- Add a line to CHANGELOG.md under "Unreleased".
- License: BSD-3-Clause ([LICENSE](LICENSE)).

# Changelog

## Unreleased

- MapLibre Native from maplibre-native-ffi v0.202612.5, whose C library is
  mln-rs (the Rust rewrite), instead of the C++ engine and our fork of it.
  `tools/fetch_maplibre.sh` unpacks it into `third_party/maplibre-mln-rs/<arch>`.
  With pointer input (`MaplibreNativeApi.pointerInput`) MapLibre's own gesture
  recognizer moves the camera from raw pointers.
- With pointer input, `onGesture` follows the fingers: begin with the first
  finger down, end with the last one up, a one-finger move as it happens
  (also below the pan slop), a pinch with its scale. A short drag or a
  double tap is no longer missed when the host has a tap recognizer of its
  own (#2). Hosts read the camera with `getCamera` after the end.
- A view disposed while `create` was still on its way is now disposed once
  the shell answers, instead of living on with its map key until the process
  ends (#3).
- GeoJSON source data is kept per source and set again after every style
  load, like the style images. Data sent before the style was loaded (right
  after `onCreated`, or after a day/night style change) is no longer lost
  (#5).
- `ViewStatus.styleGeneration` counts the style loads (native
  `mlv_style_generation`), and `MaplibreView.onStyleLoaded` reports each one,
  also a reload after `setStyleJson` while the phase stays ready. Failed style,
  style image and GeoJSON calls are no longer silent: they are logged and
  become `ViewStatus.message` (a style replaced before it loaded is no error).
  Loading the `styleUrl` style again now also holds back GeoJSON and images
  until it has loaded (#5).

## 0.2.1

- `tools/fetch_maplibre.sh` takes `libmaplibre-native-c.so` from
  DerKleinePunk/maplibre-native-ffi v0.202611.0-carnine.1: upstream
  v0.202611.0 plus a fix for the uniform buffer pool, which grew without bound
  on the Raspberry Pi 4 (about 300 MB per hour with the map on screen). The
  GObject binding stays upstream's.

## 0.2.0

- A pan glides out after release: `MaplibreView` hands the release speed to
  MapLibre (`mlv_gesture_end`, its friction defaults). `gesture()` takes
  `velocityX`/`velocityY` for `GesturePhase.end`; an older library without
  `mlv_gesture_end` ends without a glide.
- `MLV_AMBIENT_CACHE=<bytes>` and `MLV_TILE_CACHE=0` tune MapLibre's caches
  (memory measurements).

## 0.1.0

First release. MapLibre Native (maplibre-native-ffi v0.202611.0) as an
ivi-homescreen platform view (`ihs_pv`), tested on a Raspberry Pi 4
(drm-kms-egl) and under WSLg (wayland-egl).

- `MaplibreView` widget: style JSON or URL, camera, padded camera,
  GeoJSON sources, style images, pan and pinch gestures, camera readback.
- Frames as EGLImage (default) or dma-buf, paced on the shell's presented
  frames (`MLV_PACE`), resized with the layout.
- Error state and fallback (`onError`) when the library is missing, the shell
  refuses the view or the style fails to load.
- `mapKey`: the map survives re-creation of the widget (parked for
  `keep_ms`), with style, tiles and camera; ordered teardown, no GL work
  while parked.
- Static analysis and tests in CI: clang-format, clang-tidy, cppcheck,
  `-Werror`, AddressSanitizer and UBSan on the native tests, CodeQL.

# ihs_maplibre_view

[MapLibre Native](https://github.com/maplibre/maplibre-native) as a platform view for
[ivi-homescreen](https://github.com/toyota-connected/ivi-homescreen) 3.0, the Flutter embedder for
embedded Linux.

The native plugin `libmaplibre_view.so` renders the map with MapLibre Native (through the
GObject binding of [maplibre-native-ffi](https://github.com/maplibre/maplibre-native-ffi)) and
hands every frame to the shell through `ihs/platform_view.h`. The Dart package creates the view
and drives the camera over FFI. No platform view of the GTK embedder, no pixel copies through Dart.

Written for [CarNine](https://www.carnine.de), an open car infotainment system on a Raspberry Pi 4,
where it replaces a map drawn in Dart (flutter_map + vector_map_tiles).

## How frames reach the shell

The plugin picks the path itself (`ChooseMode` in [native/src/view_config.h](native/src/view_config.h)):

| Path | When | How |
|---|---|---|
| **EGLImage** (default) | the shell samples image layers (`IHS_PV_KIND_TEXTURE_EGL_IMAGE`, ABI 1.16) | MapLibre renders into a ring of GL textures in a context shared with the shell; each frame goes over as an EGLImage layer (`ihs_pv_submit_layers`). Works with and without gbm, e.g. drm-kms-egl on a Pi and wayland-egl under WSLg. |
| **dma-buf** | a gbm device (drm-kms-egl), or `MLV_MODE=dmabuf` | MapLibre renders into a ring of dma-bufs it allocates (ARGB8888, linear); each frame goes to `ihs_pv_submit`, which scans it out on a KMS plane or draws it as a texture. |

Without either the view reports `IHS_PV_ERR_UNSUPPORTED`; the widget then shows `unavailable` and
calls `onError`, so the host app can fall back to another map. The same happens when MapLibre
cannot load the style.

Frames are paced on the shell's `presented` callback: a redraw waits while three submitted frames
have not reached the screen yet (at most 100 ms). A layout change resizes the map
(`IhsPvCallbacks.resize`, new texture ring or `resize` of the dma-buf ring).

## Measured

Raspberry Pi 4, 1024×600, OpenMapTiles vector MBTiles, navigation style with contour lines,
whole Flutter app:

| Camera ride (6 s) | EGLImage | dma-buf |
|---|---|---|
| Frankfurt z14 | 19–21 fps | 17–19 fps |
| Frankfurt z16 | 29–36 fps | 27–31 fps |
| Hesse z8 | 54–60 fps | 40–53 fps |

Loading Frankfurt z14 from cold takes about 0.6 s, the app uses 190–290 MB RSS.
Under WSLg (wayland-egl, Mesa d3d12 on an RTX A2000) the EGLImage path shows 13–31 fps.

## Building

MapLibre Native comes as the prebuilt packages of a pinned
[maplibre-native-ffi](https://github.com/maplibre/maplibre-native-ffi) release, v0.202612.5,
checked by SHA-256 and not committed. Its C library is mln-rs, the Rust rewrite of MapLibre
Native; it replaced the C++ engine and our fork of it (see CHANGELOG). On the Raspberry Pi 4 a
4 h 45 min run kept RSS flat at about 210 MB with the same frame rate as before.

```sh
tools/fetch_maplibre.sh arm64   # or x64; unpacks into third_party/maplibre-mln-rs/<arch>,
                                # where cmake looks by default (override with -DMLN_DIR)
```

Plugin, against the ivi-homescreen build directory that emb (emb_cli) reports, like video_grabber
and ivi-homescreen's `test/integration/pv_bench`:

```sh
cmake -S native -B build -G Ninja -DCMAKE_BUILD_TYPE=Release \
  -DIHS_BUILD_DIR=<shell-build>/build-drm-kms-egl \
  -DIHS_SOURCE_DIR=<ivi-homescreen> \
  [-DCMAKE_TOOLCHAIN_FILE=<emb toolchain>]   # cross build for the Pi
cmake --build build
ctest --test-dir build                        # device-free tests
```

The build needs glib, EGL and GLES headers (`libglib2.0-dev libegl-dev libgles-dev`).
Copy `libmaplibre_view.so`, `libmaplibre-native-ffi-gobject-0.so.0` and `libmaplibre-native-c.so`
into the `lib/` directory of the app bundle (`cmake --install` does that).

For WSLg the shell needs platform views: build it with `-D BUILD_COMPOSITOR=ON`, e.g.
`emb cross . --build --backend wayland-egl --app <app> --mode release -D BUILD_COMPOSITOR=ON`.

## Static analysis and tests

`tools/analyze.sh` runs what CI runs (`.github/workflows/ci.yml`, on every
push and pull request):

| Check | Dart | native tests | plugin (`maplibre_view.cc`) |
|---|---|---|---|
| `dart format`, `flutter analyze --fatal-infos`, `flutter test` | yes | | |
| clang-format (`.clang-format`, Google style) | | yes | yes |
| compile with `-Wall -Wextra -Werror` | | yes | yes |
| clang-tidy (`.clang-tidy`, same rules as video_grabber) | | yes | yes |
| cppcheck (warning, performance, portability) | | yes | yes |
| AddressSanitizer + UndefinedBehaviorSanitizer | | yes | |
| CodeQL, `security-extended` (`.github/workflows/codeql.yml`) | | yes | yes |

The plugin needs the headers of ivi-homescreen and MapLibre; CI fetches
them pinned (`tools/fetch_ihs_headers.sh`, `tools/fetch_maplibre.sh x64`)
and fails if they are missing (`REQUIRE_PLUGIN=1`). Locally:

```sh
tools/fetch_maplibre.sh x64
IHS_SOURCE_DIR=<ivi-homescreen> tools/analyze.sh
```

The sanitizers run the native tests only, among them 20000 random creation
params in exact-size buffers for `ParseConfig`. The plugin itself needs a
running shell with a GPU, so it is not run in CI; on the Pi it is tested by
hand (see [Measured](#measured)). Exceptions to a rule are marked in the code
with `NOLINT` and the reason next to it.

## Using it

```dart
import 'package:ihs_maplibre_view/ihs_maplibre_view.dart';

MaplibreView(
  styleUrl: 'file:///opt/maps/style.json',   // sources as mbtiles:// URLs
  latitude: 50.1109,
  longitude: 8.6821,
  zoom: 14,
  onCreated: (viewId) => api.camera(viewId, latitude: 50.11, longitude: 8.70, durationMs: 1000),
  onError: (message) => showOtherMap(message),   // view refused or style failed
  mapKey: 'navigation',                          // keep the map across page switches
)
```

With `mapKey` the native map outlives the widget: on dispose it is parked for `keepAlive`
(default 5 min) and the next `MaplibreView` with the same key takes it over with style, tiles and
camera. A parked map does no GL work. On a Pi 4, 500 such switches kept RSS (215 MB) and open fds
(98) flat.

`MaplibreNativeApi` (FFI, one per process is enough) drives a view by its id:

| Call | What |
|---|---|
| `camera`, `cameraPadded` | jump or ease; padding puts the center elsewhere, e.g. a car low on the screen |
| `gesture` | pan and scale around a point (the widget does this for you) |
| `setStyleJson` | replace the style; sources may be `mbtiles://` and `file://` |
| `setGeoJson` | data of a GeoJSON source of the style (route, markers) |
| `setStyleImage` | an icon for `icon-image`, premultiplied RGBA; kept across style loads |
| `getCamera` | the camera after its last change (gestures and animations included) |
| `status`, `stats` | phase and last error; frame counters |

[example/](example/lib/main.dart) is a full-screen map with gestures, zoom buttons, a test drive
(`MLV_AUTODRIVE=1`), a resize test (`MLV_RESIZE_TEST=<n>` toggles the map between full and 60 %
width n times), a switch test (`MLV_SWITCH_TEST=<n>` removes and re-creates the map n times,
`MLV_NO_KEY=1` without parking), a bearing test (`MLV_BEARING=<deg>`) and a frame counter with
the view's status and camera.

Environment of the native plugin: `MLV_MODE=egl|dmabuf` forces a path, `MLV_STYLE` overrides the
style URL, `MLV_TRANSFORM` the layer transform of the EGLImage path, `MLV_PACE=<n>` how many frames may
wait for the display (0: no waiting), `MLV_AMBIENT_CACHE=<bytes>` the limit of MapLibre's ambient
cache (kept in memory, default 50 MB, 0: off) and `MLV_TILE_CACHE=0` drops tiles once they leave the
view.

## Status

Pre-1.0, made for CarNine. Known: without `mapKey`, every view creates and frees a MapLibre
runtime, and RSS grows by about 0.5 MB per view on a Pi 4 (fds stay flat). Missing: a projection
API (screen point ↔ coordinate).

## License

BSD 3-Clause, see [LICENSE](LICENSE). MapLibre Native and maplibre-native-ffi are BSD 2-Clause;
their packages bring the licences of their own dependencies (`share/licenses` after
`tools/fetch_maplibre.sh`). The ivi-homescreen headers used for building are Apache 2.0.

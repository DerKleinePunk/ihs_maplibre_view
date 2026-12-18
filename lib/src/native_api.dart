import 'dart:convert';
import 'dart:ffi' as ffi;
import 'dart:io';

import 'package:ffi/ffi.dart';
import 'package:flutter/foundation.dart';
import 'package:flutter/painting.dart' show EdgeInsets;

/// View type registered by native/src/maplibre_view.cc.
const String maplibreViewType = 'local_map/maplibre';

/// Gesture phases of [MaplibreNativeApi.gesture].
enum GesturePhase { none, begin, update, end }

/// Pointer phases of [MaplibreNativeApi.pointer].
enum PointerPhase { down, move, up, cancel }

/// Frame counters of one view, see [MaplibreNativeApi.stats].
@immutable
class ViewStats {
  const ViewStats({
    required this.demanded,
    required this.submitted,
    required this.presented,
    required this.submitErrors,
  });

  /// Frames asked of MapLibre.
  final int demanded;

  /// Frames handed to the shell.
  final int submitted;

  /// Frames the shell reported as shown.
  final int presented;

  /// Hand-overs the shell refused.
  final int submitErrors;
}

/// Where a view stands, see [MaplibreNativeApi.status].
enum MapPhase {
  /// Style not loaded yet.
  starting,

  /// Style loaded, the map draws.
  ready,

  /// The view could not start or its style failed to load; the host should
  /// show another map.
  failed,
}

/// Phase and last error message of one view.
@immutable
class ViewStatus {
  const ViewStatus(this.phase, [this.message = '', this.styleGeneration = 0]);

  final MapPhase phase;

  /// Last error MapLibre reported, also a non-fatal one after [MapPhase.ready]
  /// (e.g. a tile that failed, or GeoJSON for a source the style lacks).
  /// Empty if none.
  final String message;

  /// How often the style has loaded, the first load included; 0 before that
  /// and with a library older than 0.3.0. It counts up once the view has set
  /// the kept style images and GeoJSON data again, so a host that adds more
  /// after [MaplibreNativeApi.setStyleJson] waits for it to change.
  final int styleGeneration;

  @override
  String toString() => message.isEmpty ? phase.name : '${phase.name}: $message';
}

/// The camera as MapLibre last reported it, see [MaplibreNativeApi.getCamera].
@immutable
class MapCamera {
  const MapCamera({
    required this.latitude,
    required this.longitude,
    required this.zoom,
    required this.bearing,
    required this.pitch,
  });

  final double latitude;
  final double longitude;
  final double zoom;

  /// Degrees clockwise from north that point up on the screen.
  final double bearing;
  final double pitch;

  @override
  String toString() =>
      'MapCamera($latitude, $longitude, z$zoom, bearing $bearing, pitch $pitch)';
}

/// What the widget needs from the native library. A separate interface so
/// tests run without the library.
abstract class MaplibreNativeApi {
  /// Registers the view type with the shell. false if the library is missing.
  bool register();

  /// Moves the camera. [zoom] < 0, [bearing] or [pitch] NaN keep the current
  /// value; [durationMs] 0 jumps, otherwise eases. false if the view is gone.
  bool camera(
    int viewId, {
    required double latitude,
    required double longitude,
    double zoom = -1,
    double bearing = double.nan,
    double pitch = double.nan,
    double durationMs = 0,
  });

  /// Like [camera], with [padding] (view pixels): the center lands in the
  /// middle of the area the padding leaves, e.g. the car low on the screen.
  bool cameraPadded(
    int viewId, {
    required double latitude,
    required double longitude,
    required EdgeInsets padding,
    double zoom = -1,
    double bearing = double.nan,
    double pitch = double.nan,
    double durationMs = 0,
  });

  /// Replaces the style. Sources may use `mbtiles://` and `file://` URLs.
  /// true only means the call was passed on; a style that fails to load
  /// shows in [status], and [ViewStatus.styleGeneration] counts up once it
  /// has loaded.
  bool setStyleJson(int viewId, String json);

  /// Sets the data of the style's GeoJSON source [sourceId]. The view keeps
  /// it and sets it again after every style load, so it may be sent before
  /// the style has loaded. true only means the call was passed on; if
  /// MapLibre rejects the data (e.g. the style has no such source), the
  /// reason shows in [ViewStatus.message].
  bool setGeoJson(int viewId, String sourceId, String geoJson);

  /// Adds or replaces the style image [name] (e.g. for `icon-image`):
  /// [rgba] is [width] x [height] premultiplied RGBA8, drawn at
  /// [pixelRatio]. Kept by the view and set again after each style load.
  bool setStyleImage(
    int viewId,
    String name,
    Uint8List rgba,
    int width,
    int height, {
    double pixelRatio = 1,
  });

  /// Pans by ([dx], [dy]) view pixels and/or scales by [scale] around
  /// ([anchorX], [anchorY]). false if the view is gone.
  ///
  /// With [GesturePhase.end], ([velocityX], [velocityY]) is how fast the
  /// content moved at release, in logical pixels per second: the pan glides
  /// out (MapLibre's friction, nothing below 200 px/s).
  bool gesture(
    int viewId,
    GesturePhase phase, {
    double dx = 0,
    double dy = 0,
    double scale = 1,
    double anchorX = 0,
    double anchorY = 0,
    double velocityX = 0,
    double velocityY = 0,
  });

  /// Whether the library takes raw pointers ([pointer], since 0.3.0). Then
  /// MapLibre's own gesture recognizer moves the camera, and [gesture] is only
  /// needed for steps a host makes itself, such as zoom buttons.
  bool get pointerInput => false;

  /// One pointer event for MapLibre's gesture recognizer: [pointer] names a
  /// finger or the mouse for its whole press, ([x], [y]) is in logical pixels
  /// of the view. false if the view is gone or the library has no pointer
  /// input.
  bool pointer(
    int viewId,
    PointerPhase phase,
    int pointer,
    double x,
    double y, {
    bool touch = true,
  }) => false;

  /// Frame counters, or null if the view does not exist.
  ViewStats? stats(int viewId);

  /// Phase and last error, or null if the view does not exist.
  ViewStatus? status(int viewId);

  /// The camera after its last change (gestures, animations included), or
  /// null before the first one or if the view does not exist.
  MapCamera? getCamera(int viewId);
}

/// Where the library is looked up, in this order: MLV_LIBRARY, then via
/// LD_LIBRARY_PATH, then lib/ below the working directory (bundle layout).
List<String> libraryCandidates(Map<String, String> environment) => [
  ?environment['MLV_LIBRARY'],
  'libmaplibre_view.so',
  'lib/libmaplibre_view.so',
];

typedef _CameraC =
    ffi.Int32 Function(
      ffi.Int32,
      ffi.Double,
      ffi.Double,
      ffi.Double,
      ffi.Double,
      ffi.Double,
      ffi.Double,
    );
typedef _CameraDart =
    int Function(int, double, double, double, double, double, double);
typedef _GestureC =
    ffi.Int32 Function(
      ffi.Int32,
      ffi.Int32,
      ffi.Double,
      ffi.Double,
      ffi.Double,
      ffi.Double,
      ffi.Double,
    );
typedef _GestureDart =
    int Function(int, int, double, double, double, double, double);
typedef _GestureEndC = ffi.Int32 Function(ffi.Int32, ffi.Double, ffi.Double);
typedef _GestureEndDart = int Function(int, double, double);
typedef _PointerC =
    ffi.Int32 Function(
      ffi.Int32,
      ffi.Int32,
      ffi.Uint32,
      ffi.Double,
      ffi.Double,
      ffi.Int32,
    );
typedef _PointerDart = int Function(int, int, int, double, double, int);
typedef _StatsC = ffi.Int32 Function(ffi.Int32, ffi.Pointer<ffi.Uint64>);
typedef _StatsDart = int Function(int, ffi.Pointer<ffi.Uint64>);
typedef _CameraPaddedC =
    ffi.Int32 Function(
      ffi.Int32,
      ffi.Double,
      ffi.Double,
      ffi.Double,
      ffi.Double,
      ffi.Double,
      ffi.Double,
      ffi.Double,
      ffi.Double,
      ffi.Double,
      ffi.Double,
    );
typedef _CameraPaddedDart =
    int Function(
      int,
      double,
      double,
      double,
      double,
      double,
      double,
      double,
      double,
      double,
      double,
    );
typedef _StyleJsonC = ffi.Int32 Function(ffi.Int32, ffi.Pointer<Utf8>);
typedef _StyleJsonDart = int Function(int, ffi.Pointer<Utf8>);
typedef _GeoJsonC =
    ffi.Int32 Function(ffi.Int32, ffi.Pointer<Utf8>, ffi.Pointer<Utf8>);
typedef _GeoJsonDart = int Function(int, ffi.Pointer<Utf8>, ffi.Pointer<Utf8>);
typedef _StyleImageC =
    ffi.Int32 Function(
      ffi.Int32,
      ffi.Pointer<Utf8>,
      ffi.Pointer<ffi.Uint8>,
      ffi.Uint32,
      ffi.Uint32,
      ffi.Float,
    );
typedef _StyleImageDart =
    int Function(
      int,
      ffi.Pointer<Utf8>,
      ffi.Pointer<ffi.Uint8>,
      int,
      int,
      double,
    );
typedef _GetCameraC = ffi.Int32 Function(ffi.Int32, ffi.Pointer<ffi.Double>);
typedef _GetCameraDart = int Function(int, ffi.Pointer<ffi.Double>);
typedef _StyleGenerationC =
    ffi.Int32 Function(ffi.Int32, ffi.Pointer<ffi.Int64>);
typedef _StyleGenerationDart = int Function(int, ffi.Pointer<ffi.Int64>);
typedef _StateC =
    ffi.Int32 Function(ffi.Int32, ffi.Pointer<ffi.Uint8>, ffi.Int32);
typedef _StateDart = int Function(int, ffi.Pointer<ffi.Uint8>, int);

/// [MaplibreNativeApi] backed by libmaplibre_view.so.
class FfiMaplibreNativeApi implements MaplibreNativeApi {
  FfiMaplibreNativeApi({List<String>? candidates})
    : _candidates = candidates ?? libraryCandidates(Platform.environment);

  final List<String> _candidates;
  _CameraDart? _camera;
  _GestureDart? _gesture;
  _GestureEndDart? _gestureEnd;
  _PointerDart? _pointer;
  _StatsDart? _stats;
  _StateDart? _state;
  _StyleGenerationDart? _styleGeneration;
  _CameraPaddedDart? _cameraPadded;
  _StyleJsonDart? _styleJson;
  _GeoJsonDart? _geoJson;
  _StyleImageDart? _styleImage;
  _GetCameraDart? _getCamera;

  /// Why loading failed, if it did.
  String? error;

  ffi.DynamicLibrary _open() {
    Object? last;
    for (final path in _candidates) {
      try {
        return ffi.DynamicLibrary.open(path);
      } on ArgumentError catch (e) {
        last = e;
      }
    }
    throw StateError('${_candidates.join(', ')}: $last');
  }

  bool? _registered;

  /// Loads the library and registers the view type once; later calls return
  /// the first result.
  @override
  bool register() => _registered ??= _register();

  bool _register() {
    try {
      final lib = _open();
      lib.lookupFunction<ffi.Int32 Function(), int Function()>(
        'mlv_register',
      )();
      _camera = lib.lookupFunction<_CameraC, _CameraDart>('mlv_camera');
      _gesture = lib.lookupFunction<_GestureC, _GestureDart>('mlv_gesture');
      // Since 0.2.0; an older library ends gestures without a glide.
      if (lib.providesSymbol('mlv_gesture_end')) {
        _gestureEnd = lib.lookupFunction<_GestureEndC, _GestureEndDart>(
          'mlv_gesture_end',
        );
      }
      // Since 0.3.0: MapLibre's gesture recognizer takes raw pointers.
      if (lib.providesSymbol('mlv_pointer')) {
        _pointer = lib.lookupFunction<_PointerC, _PointerDart>('mlv_pointer');
      }
      _stats = lib.lookupFunction<_StatsC, _StatsDart>('mlv_stats');
      _state = lib.lookupFunction<_StateC, _StateDart>('mlv_state');
      // Since 0.3.0; without it styleGeneration stays 0.
      if (lib.providesSymbol('mlv_style_generation')) {
        _styleGeneration = lib
            .lookupFunction<_StyleGenerationC, _StyleGenerationDart>(
              'mlv_style_generation',
            );
      }
      _cameraPadded = lib.lookupFunction<_CameraPaddedC, _CameraPaddedDart>(
        'mlv_camera_padded',
      );
      _styleJson = lib.lookupFunction<_StyleJsonC, _StyleJsonDart>(
        'mlv_set_style_json',
      );
      _geoJson = lib.lookupFunction<_GeoJsonC, _GeoJsonDart>('mlv_set_geojson');
      _styleImage = lib.lookupFunction<_StyleImageC, _StyleImageDart>(
        'mlv_set_style_image',
      );
      _getCamera = lib.lookupFunction<_GetCameraC, _GetCameraDart>(
        'mlv_get_camera',
      );
      return true;
    } on Object catch (e) {
      error = '$e';
      debugPrint('[ihs_maplibre_view] $error');
      return false;
    }
  }

  @override
  bool camera(
    int viewId, {
    required double latitude,
    required double longitude,
    double zoom = -1,
    double bearing = double.nan,
    double pitch = double.nan,
    double durationMs = 0,
  }) =>
      (_camera?.call(
            viewId,
            latitude,
            longitude,
            zoom,
            bearing,
            pitch,
            durationMs,
          ) ??
          -1) ==
      0;

  @override
  bool gesture(
    int viewId,
    GesturePhase phase, {
    double dx = 0,
    double dy = 0,
    double scale = 1,
    double anchorX = 0,
    double anchorY = 0,
    double velocityX = 0,
    double velocityY = 0,
  }) {
    final end = _gestureEnd;
    if (phase == GesturePhase.end &&
        end != null &&
        (velocityX != 0 || velocityY != 0)) {
      return end(viewId, velocityX, velocityY) == 0;
    }
    return (_gesture?.call(
              viewId,
              phase.index,
              dx,
              dy,
              scale,
              anchorX,
              anchorY,
            ) ??
            -1) ==
        0;
  }

  @override
  bool get pointerInput => _pointer != null;

  @override
  bool pointer(
    int viewId,
    PointerPhase phase,
    int pointer,
    double x,
    double y, {
    bool touch = true,
  }) =>
      (_pointer?.call(
            viewId,
            phase.index,
            pointer & 0xffffffff,
            x,
            y,
            touch ? 1 : 0,
          ) ??
          -1) ==
      0;

  @override
  ViewStats? stats(int viewId) {
    final fn = _stats;
    if (fn == null) return null;
    final buf = calloc<ffi.Uint64>(4);
    try {
      if (fn(viewId, buf) != 0) return null;
      return ViewStats(
        demanded: buf[0],
        submitted: buf[1],
        presented: buf[2],
        submitErrors: buf[3],
      );
    } finally {
      calloc.free(buf);
    }
  }

  @override
  bool cameraPadded(
    int viewId, {
    required double latitude,
    required double longitude,
    required EdgeInsets padding,
    double zoom = -1,
    double bearing = double.nan,
    double pitch = double.nan,
    double durationMs = 0,
  }) =>
      (_cameraPadded?.call(
            viewId,
            latitude,
            longitude,
            zoom,
            bearing,
            pitch,
            durationMs,
            padding.top,
            padding.left,
            padding.bottom,
            padding.right,
          ) ??
          -1) ==
      0;

  @override
  bool setStyleJson(int viewId, String json) {
    final fn = _styleJson;
    if (fn == null) return false;
    final text = json.toNativeUtf8();
    try {
      return fn(viewId, text) == 0;
    } finally {
      calloc.free(text);
    }
  }

  @override
  bool setGeoJson(int viewId, String sourceId, String geoJson) {
    final fn = _geoJson;
    if (fn == null) return false;
    final id = sourceId.toNativeUtf8();
    final data = geoJson.toNativeUtf8();
    try {
      return fn(viewId, id, data) == 0;
    } finally {
      calloc.free(id);
      calloc.free(data);
    }
  }

  @override
  bool setStyleImage(
    int viewId,
    String name,
    Uint8List rgba,
    int width,
    int height, {
    double pixelRatio = 1,
  }) {
    final fn = _styleImage;
    if (fn == null || rgba.length < width * height * 4) return false;
    final id = name.toNativeUtf8();
    final buf = calloc<ffi.Uint8>(rgba.length);
    try {
      buf.asTypedList(rgba.length).setAll(0, rgba);
      return fn(viewId, id, buf, width, height, pixelRatio) == 0;
    } finally {
      calloc.free(id);
      calloc.free(buf);
    }
  }

  @override
  MapCamera? getCamera(int viewId) {
    final fn = _getCamera;
    if (fn == null) return null;
    final buf = calloc<ffi.Double>(5);
    try {
      if (fn(viewId, buf) != 0) return null;
      return MapCamera(
        latitude: buf[0],
        longitude: buf[1],
        zoom: buf[2],
        bearing: buf[3],
        pitch: buf[4],
      );
    } finally {
      calloc.free(buf);
    }
  }

  @override
  ViewStatus? status(int viewId) {
    final fn = _state;
    if (fn == null) return null;
    const size = 512;
    final buf = calloc<ffi.Uint8>(size);
    final gen = calloc<ffi.Int64>();
    try {
      final state = fn(viewId, buf, size);
      if (state < 0 || state >= MapPhase.values.length) return null;
      final message = utf8.decode(
        buf.asTypedList(size).takeWhile((b) => b != 0).toList(),
        allowMalformed: true,
      );
      final generation = (_styleGeneration?.call(viewId, gen) ?? -1) == 0
          ? gen.value
          : 0;
      return ViewStatus(MapPhase.values[state], message, generation);
    } finally {
      calloc.free(buf);
      calloc.free(gen);
    }
  }
}

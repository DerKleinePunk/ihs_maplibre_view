import 'dart:ffi' as ffi;
import 'dart:io';

import 'package:ffi/ffi.dart';
import 'package:flutter/foundation.dart';

/// View type registered by native/src/maplibre_view.cc.
const String maplibreViewType = 'local_map/maplibre';

/// Gesture phases of [MaplibreNativeApi.gesture].
enum GesturePhase { none, begin, update, end }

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

  /// Pans by ([dx], [dy]) view pixels and/or scales by [scale] around
  /// ([anchorX], [anchorY]). false if the view is gone.
  bool gesture(
    int viewId,
    GesturePhase phase, {
    double dx = 0,
    double dy = 0,
    double scale = 1,
    double anchorX = 0,
    double anchorY = 0,
  });

  /// Frame counters, or null if the view does not exist.
  ViewStats? stats(int viewId);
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
typedef _StatsC = ffi.Int32 Function(ffi.Int32, ffi.Pointer<ffi.Uint64>);
typedef _StatsDart = int Function(int, ffi.Pointer<ffi.Uint64>);

/// [MaplibreNativeApi] backed by libmaplibre_view.so.
class FfiMaplibreNativeApi implements MaplibreNativeApi {
  FfiMaplibreNativeApi({List<String>? candidates})
    : _candidates = candidates ?? libraryCandidates(Platform.environment);

  final List<String> _candidates;
  _CameraDart? _camera;
  _GestureDart? _gesture;
  _StatsDart? _stats;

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

  @override
  bool register() {
    try {
      final lib = _open();
      lib.lookupFunction<ffi.Int32 Function(), int Function()>(
        'mlv_register',
      )();
      _camera = lib.lookupFunction<_CameraC, _CameraDart>('mlv_camera');
      _gesture = lib.lookupFunction<_GestureC, _GestureDart>('mlv_gesture');
      _stats = lib.lookupFunction<_StatsC, _StatsDart>('mlv_stats');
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
  }) =>
      (_gesture?.call(viewId, phase.index, dx, dy, scale, anchorX, anchorY) ??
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
}

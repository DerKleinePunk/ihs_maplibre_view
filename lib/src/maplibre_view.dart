import 'dart:async';
import 'dart:convert';
import 'dart:math' as math;

import 'package:flutter/foundation.dart';
import 'package:flutter/gestures.dart';
import 'package:flutter/rendering.dart';
import 'package:flutter/services.dart';
import 'package:flutter/widgets.dart';

import 'native_api.dart';

/// Encodes the creation parameters the native view reads (ParseConfig in
/// native/src/view_config.h): UTF-8, one key=value per line.
@visibleForTesting
Uint8List encodeCreationParams({
  required String styleUrl,
  required double latitude,
  required double longitude,
  required double zoom,
}) {
  final lines = [
    'style=${styleUrl.replaceAll('\n', '')}',
    'lat=$latitude',
    'lon=$longitude',
    'zoom=$zoom',
  ];
  return Uint8List.fromList(utf8.encode('${lines.join('\n')}\n'));
}

/// A map drawn by MapLibre Native inside ivi-homescreen.
///
/// Only works in ivi-homescreen 3.0 with platform views (drm-kms-egl, or
/// wayland-egl built with BUILD_COMPOSITOR=ON) and the native plugin
/// libmaplibre_view.so. When the library is missing, [unavailable] is shown.
class MaplibreView extends StatefulWidget {
  const MaplibreView({
    super.key,
    required this.styleUrl,
    required this.latitude,
    required this.longitude,
    this.zoom = 14,
    this.api,
    this.onCreated,
    this.enableGestures = true,
    this.unavailable = const SizedBox.shrink(),
  });

  /// Style URL, e.g. `file:///…/style.json` with `mbtiles://` sources.
  final String styleUrl;

  /// Initial camera.
  final double latitude;
  final double longitude;
  final double zoom;

  /// Native API; defaults to [FfiMaplibreNativeApi].
  final MaplibreNativeApi? api;

  /// Called with the view id once the native view exists. Use it with
  /// [MaplibreNativeApi.camera] and friends.
  final ValueChanged<int>? onCreated;

  /// Pan and pinch move the map (handled in Flutter, sent as camera deltas).
  final bool enableGestures;

  /// Shown instead of the map when the native library could not be loaded.
  final Widget unavailable;

  @override
  State<MaplibreView> createState() => _MaplibreViewState();
}

class _MaplibreViewState extends State<MaplibreView> {
  late final MaplibreNativeApi _api = widget.api ?? FfiMaplibreNativeApi();
  late final bool _registered = _api.register();
  int? _viewId;
  Offset? _lastFocal;
  double _lastScale = 1;

  void _onScaleStart(ScaleStartDetails d) {
    _lastFocal = d.localFocalPoint;
    _lastScale = 1;
    final id = _viewId;
    if (id != null) _api.gesture(id, GesturePhase.begin);
  }

  void _onScaleUpdate(ScaleUpdateDetails d) {
    final id = _viewId;
    if (id == null) return;
    final delta = d.localFocalPoint - (_lastFocal ?? d.localFocalPoint);
    final scale = _lastScale == 0 ? 1.0 : d.scale / _lastScale;
    _lastFocal = d.localFocalPoint;
    _lastScale = d.scale;
    _api.gesture(
      id,
      GesturePhase.update,
      dx: delta.dx,
      dy: delta.dy,
      scale: scale,
      anchorX: d.localFocalPoint.dx,
      anchorY: d.localFocalPoint.dy,
    );
  }

  void _onScaleEnd(ScaleEndDetails d) {
    final id = _viewId;
    if (id != null) _api.gesture(id, GesturePhase.end);
  }

  @override
  Widget build(BuildContext context) {
    if (!_registered) return widget.unavailable;
    final view = LayoutBuilder(
      builder: (context, constraints) {
        final dpr = MediaQuery.devicePixelRatioOf(context);
        return PlatformViewLink(
          viewType: maplibreViewType,
          surfaceFactory: (context, controller) => PlatformViewSurface(
            controller: controller,
            hitTestBehavior: PlatformViewHitTestBehavior.transparent,
            gestureRecognizers: const <Factory<OneSequenceGestureRecognizer>>{},
          ),
          onCreatePlatformView: (params) {
            final controller = _ViewController(
              id: params.id,
              params: encodeCreationParams(
                styleUrl: widget.styleUrl,
                latitude: widget.latitude,
                longitude: widget.longitude,
                zoom: widget.zoom,
              ),
              width: math.max(1, constraints.maxWidth * dpr),
              height: math.max(1, constraints.maxHeight * dpr),
            );
            unawaited(
              controller.create().then((_) {
                params.onPlatformViewCreated(params.id);
                if (!mounted) return;
                _viewId = params.id;
                widget.onCreated?.call(params.id);
              }),
            );
            return controller;
          },
        );
      },
    );
    if (!widget.enableGestures) return view;
    return GestureDetector(
      behavior: HitTestBehavior.opaque,
      onScaleStart: _onScaleStart,
      onScaleUpdate: _onScaleUpdate,
      onScaleEnd: _onScaleEnd,
      child: view,
    );
  }
}

/// Creates the view over the flutter/platform_views channel, like pv_bench in
/// ivi-homescreen (test/integration/pv_bench/lib/main.dart).
class _ViewController extends PlatformViewController {
  _ViewController({
    required this.id,
    required this.params,
    required this.width,
    required this.height,
  });

  final int id;
  final Uint8List params;
  final double width;
  final double height;
  bool _created = false;
  Future<void>? _creation;

  @override
  int get viewId => id;

  @override
  bool get awaitingCreation => !_created;

  @override
  Future<void> create({Size? size, Offset? position}) =>
      _creation ??= _createOnce();

  Future<void> _createOnce() async {
    await SystemChannels.platform_views.invokeMethod<void>('create', {
      'id': id,
      'viewType': maplibreViewType,
      'direction': 0,
      'width': width,
      'height': height,
      'params': params,
    });
    _created = true;
  }

  @override
  Future<void> dispatchPointerEvent(PointerEvent event) async {}

  @override
  Future<void> clearFocus() async {}

  @override
  Future<void> dispose() async {
    if (!_created) return;
    await SystemChannels.platform_views.invokeMethod<void>('dispose', {
      'id': id,
    });
  }
}

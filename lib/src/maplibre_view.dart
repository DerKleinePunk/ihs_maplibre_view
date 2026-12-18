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
  String? mapKey,
  Duration keepAlive = const Duration(minutes: 5),
  bool pinchPan = true,
  bool zoomAtCenter = false,
}) {
  final lines = [
    'style=${styleUrl.replaceAll('\n', '')}',
    'lat=$latitude',
    'lon=$longitude',
    'zoom=$zoom',
    if (mapKey != null && mapKey.isNotEmpty) ...[
      'key=${mapKey.replaceAll('\n', '')}',
      'keep_ms=${keepAlive.inMilliseconds}',
    ],
    if (!pinchPan) 'pinch_pan=0',
    if (zoomAtCenter) 'zoom_anchor=center',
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
    this.mapKey,
    this.keepAlive = const Duration(minutes: 5),
    this.api,
    this.onCreated,
    this.onError,
    this.onStyleLoaded,
    this.onGesture,
    this.enableGestures = true,
    this.pinchPan = true,
    this.zoomAtCenter = false,
    this.unavailable = const SizedBox.shrink(),
  });

  /// Style URL, e.g. `file:///…/style.json` with `mbtiles://` sources.
  final String styleUrl;

  /// Initial camera.
  final double latitude;
  final double longitude;
  final double zoom;

  /// When set, the native map outlives this widget: on dispose it is kept for
  /// [keepAlive], and the next [MaplibreView] with the same key takes it over
  /// with style, loaded tiles and camera (the initial camera given here is
  /// then not applied). Use one key per map, e.g. 'navigation'.
  final String? mapKey;

  /// How long a map with [mapKey] waits for a new view before it is freed.
  final Duration keepAlive;

  /// Native API; defaults to [FfiMaplibreNativeApi].
  final MaplibreNativeApi? api;

  /// Called with the view id once the native view exists. Use it with
  /// [MaplibreNativeApi.camera] and friends.
  final ValueChanged<int>? onCreated;

  /// Called once if the map fails: the shell refused the view (no platform
  /// views, no EGL), or MapLibre could not load the style. [unavailable] is
  /// shown from then on, so a host can fall back to another map.
  final ValueChanged<String>? onError;

  /// Called with [ViewStatus.styleGeneration] each time the style has loaded:
  /// the first time, after each [MaplibreNativeApi.setStyleJson] (day and
  /// night), and when the view takes over a kept map ([mapKey]) whose style
  /// is already there. GeoJSON data and style images the host sent are set
  /// again by then. With it set, the status is polled for as long as the
  /// view lives, otherwise only until the style first loads.
  final ValueChanged<int>? onStyleLoaded;

  /// Called for each gesture step: [GesturePhase.begin], then updates with
  /// the pan in view pixels and the scale factor of this step (1 = none),
  /// then [GesturePhase.end]. Lets a host end a follow mode on a drag.
  ///
  /// With pointer input ([MaplibreNativeApi.pointerInput]) MapLibre moves the
  /// camera itself: begin comes with the first finger down and end with the
  /// last one up, a one-finger move is reported as it happens (also below
  /// Flutter's pan slop), a pinch with its scale. Double-tap zoom and the
  /// glide after a fling are MapLibre's own: their values are not reported.
  /// A host that needs the camera reads it with
  /// [MaplibreNativeApi.getCamera] after [GesturePhase.end] (and again after
  /// a glide), instead of adding up the reported scales.
  final void Function(GesturePhase phase, Offset pan, double scale)? onGesture;

  /// Pan and pinch move the map. With a library that takes raw pointers
  /// ([MaplibreNativeApi.pointerInput]) MapLibre's gesture recognizer does it,
  /// with its own glide and double-tap zoom; otherwise Flutter recognizes the
  /// gestures and sends camera deltas. [onGesture] reports them either way.
  final bool enableGestures;

  /// Two fingers that move together pan the map. false: they only zoom.
  /// Needs a library with pointer input.
  final bool pinchPan;

  /// A pinch zooms around the camera's center (with padding, where the
  /// camera's focus places it) instead of the point between the fingers.
  /// Needs a library with pointer input.
  final bool zoomAtCenter;

  /// Shown instead of the map when the native library could not be loaded,
  /// the view could not be created, or the map failed (see [onError]).
  final Widget unavailable;

  @override
  State<MaplibreView> createState() => _MaplibreViewState();
}

class _MaplibreViewState extends State<MaplibreView> {
  /// One library handle for all views without their own [MaplibreView.api].
  static final MaplibreNativeApi _defaultApi = FfiMaplibreNativeApi();
  late final MaplibreNativeApi _api = widget.api ?? _defaultApi;
  late final bool _registered = _api.register();
  int? _viewId;
  _ViewController? _controller;
  Timer? _statusTimer;
  String? _failure;
  Offset? _lastFocal;
  double _lastScale = 1;

  /// Fingers down on the pointer path; begin and end follow them.
  final Set<int> _pointersDown = <int>{};

  /// How often the native phase is polled until the style has loaded.
  static const _statusPeriod = Duration(milliseconds: 250);

  @override
  void dispose() {
    _statusTimer?.cancel();
    super.dispose();
  }

  void _fail(String message) {
    _statusTimer?.cancel();
    if (!mounted || _failure != null) return;
    debugPrint('[ihs_maplibre_view] $message');
    setState(() => _failure = message);
    widget.onError?.call(message);
  }

  /// Last [ViewStatus.styleGeneration] passed to [MaplibreView.onStyleLoaded].
  int _styleGeneration = 0;

  void _watchStatus(int id) {
    _statusTimer = Timer.periodic(_statusPeriod, (timer) {
      final status = _api.status(id);
      if (status == null) return;
      switch (status.phase) {
        case MapPhase.starting:
          break;
        case MapPhase.ready:
          final onStyleLoaded = widget.onStyleLoaded;
          if (onStyleLoaded == null) {
            timer.cancel();
          } else if (status.styleGeneration != _styleGeneration) {
            _styleGeneration = status.styleGeneration;
            onStyleLoaded(_styleGeneration);
          }
        case MapPhase.failed:
          _fail(status.message.isEmpty ? 'map failed' : status.message);
      }
    });
  }

  void _resizeTo(Size physical) {
    final controller = _controller;
    if (controller == null) return;
    WidgetsBinding.instance.addPostFrameCallback((_) {
      if (mounted) unawaited(controller.resize(physical));
    });
  }

  void _onPointer(PointerPhase phase, PointerEvent e) {
    switch (phase) {
      case PointerPhase.down:
        if (_pointersDown.isEmpty) {
          widget.onGesture?.call(GesturePhase.begin, Offset.zero, 1);
        }
        _pointersDown.add(e.pointer);
      case PointerPhase.move:
        // One finger: the map moves with it from the first pixel. Two:
        // the scale recognizer reports the pinch.
        if (_pointersDown.length == 1 && e.delta != Offset.zero) {
          widget.onGesture?.call(GesturePhase.update, e.delta, 1);
        }
      case PointerPhase.up:
      case PointerPhase.cancel:
        if (_pointersDown.remove(e.pointer) && _pointersDown.isEmpty) {
          widget.onGesture?.call(GesturePhase.end, Offset.zero, 1);
        }
    }
    _sendPointer(phase, e);
  }

  void _sendPointer(PointerPhase phase, PointerEvent e) {
    final id = _viewId;
    if (id == null) return;
    _api.pointer(
      id,
      phase,
      e.pointer,
      e.localPosition.dx,
      e.localPosition.dy,
      touch: e.kind != PointerDeviceKind.mouse,
    );
  }

  void _onScaleStart(ScaleStartDetails d) {
    _lastFocal = d.localFocalPoint;
    _lastScale = 1;
    final id = _viewId;
    if (_api.pointerInput) return; // begin came with the first finger
    if (id != null) _api.gesture(id, GesturePhase.begin);
    widget.onGesture?.call(GesturePhase.begin, Offset.zero, 1);
  }

  void _onScaleUpdate(ScaleUpdateDetails d) {
    final id = _viewId;
    if (id == null) return;
    final delta = d.localFocalPoint - (_lastFocal ?? d.localFocalPoint);
    final scale = _lastScale == 0 ? 1.0 : d.scale / _lastScale;
    _lastFocal = d.localFocalPoint;
    _lastScale = d.scale;
    if (!_api.pointerInput) {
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
    if (_api.pointerInput) {
      // The one-finger pan came from the pointers already.
      if (_pointersDown.length > 1) {
        widget.onGesture?.call(GesturePhase.update, delta, scale);
      }
      return;
    }
    widget.onGesture?.call(GesturePhase.update, delta, scale);
  }

  void _onScaleEnd(ScaleEndDetails d) {
    final id = _viewId;
    // The content follows the finger: its release speed lets the map glide
    // out, as flutter_map does.
    final v = d.velocity.pixelsPerSecond;
    if (_api.pointerInput) return; // end comes with the last finger up
    if (id != null) {
      _api.gesture(id, GesturePhase.end, velocityX: v.dx, velocityY: v.dy);
    }
    widget.onGesture?.call(GesturePhase.end, Offset.zero, 1);
  }

  @override
  Widget build(BuildContext context) {
    if (!_registered || _failure != null) return widget.unavailable;
    final view = LayoutBuilder(
      builder: (context, constraints) {
        final dpr = MediaQuery.devicePixelRatioOf(context);
        final physical = Size(
          math.max(1, constraints.maxWidth * dpr),
          math.max(1, constraints.maxHeight * dpr),
        );
        if (_controller != null && _controller!.size != physical) {
          _resizeTo(physical);
        }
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
                mapKey: widget.mapKey,
                keepAlive: widget.keepAlive,
                pinchPan: widget.pinchPan,
                zoomAtCenter: widget.zoomAtCenter,
              ),
              size: physical,
            );
            _controller = controller;
            unawaited(
              controller.create().then((_) {
                params.onPlatformViewCreated(params.id);
                if (!mounted) return;
                _viewId = params.id;
                _watchStatus(params.id);
                widget.onCreated?.call(params.id);
              }, onError: (Object e) => _fail('view not created: $e')),
            );
            return controller;
          },
        );
      },
    );
    if (!widget.enableGestures) return view;
    final detector = GestureDetector(
      behavior: HitTestBehavior.opaque,
      onScaleStart: _onScaleStart,
      onScaleUpdate: _onScaleUpdate,
      onScaleEnd: _onScaleEnd,
      child: view,
    );
    if (!_api.pointerInput) return detector;
    // MapLibre recognizes the gestures from the raw pointers; the detector
    // above only reports them to [MaplibreView.onGesture].
    return Listener(
      onPointerDown: (e) => _onPointer(PointerPhase.down, e),
      onPointerMove: (e) => _onPointer(PointerPhase.move, e),
      onPointerUp: (e) => _onPointer(PointerPhase.up, e),
      onPointerCancel: (e) => _onPointer(PointerPhase.cancel, e),
      child: detector,
    );
  }
}

/// Creates the view over the flutter/platform_views channel, like pv_bench in
/// ivi-homescreen (test/integration/pv_bench/lib/main.dart).
class _ViewController extends PlatformViewController {
  _ViewController({required this.id, required this.params, required this.size});

  final int id;
  final Uint8List params;

  /// Size in physical pixels, as last sent to the shell.
  Size size;
  bool _created = false;
  bool _disposed = false;
  Future<void>? _creation;

  @override
  int get viewId => id;

  @override
  bool get awaitingCreation => !_created;

  @override
  Future<void> create({Size? size, Offset? position}) =>
      _creation ??= _createOnce();

  Future<void> _createOnce() async {
    final sent = size;
    await SystemChannels.platform_views.invokeMethod<void>('create', {
      'id': id,
      'viewType': maplibreViewType,
      'direction': 0,
      'width': sent.width,
      'height': sent.height,
      'params': params,
    });
    _created = true;
    _sent = sent;
    // The layout may have changed while the view was being created.
    if (!_disposed && size != sent) await _sendSize();
  }

  Size? _sent;

  /// Sends a new size; the native view renders at it (IhsPvCallbacks.resize).
  Future<void> resize(Size physical) async {
    size = physical;
    if (_created && !_disposed) await _sendSize();
  }

  Future<void> _sendSize() async {
    final physical = size;
    if (physical == _sent) return;
    _sent = physical;
    await SystemChannels.platform_views.invokeMethod<void>('resize', {
      'id': id,
      'width': physical.width,
      'height': physical.height,
    });
  }

  @override
  Future<void> dispatchPointerEvent(PointerEvent event) async {}

  @override
  Future<void> clearFocus() async {}

  /// Also while `create` is still on its way: the native view exists once
  /// it returns and would otherwise live (and keep its map key) until the
  /// process ends (#3).
  @override
  Future<void> dispose() async {
    if (_disposed) return;
    _disposed = true;
    final creation = _creation;
    if (creation == null) return;
    try {
      await creation;
    } on Object {
      return; // never created
    }
    if (!_created) return;
    await SystemChannels.platform_views.invokeMethod<void>('dispose', {
      'id': id,
    });
  }
}

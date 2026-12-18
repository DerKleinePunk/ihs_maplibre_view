import 'dart:async';
import 'dart:convert';

import 'package:flutter/material.dart';
import 'package:flutter/services.dart';
import 'package:flutter_test/flutter_test.dart';
import 'package:ihs_maplibre_view/ihs_maplibre_view.dart';

class FakeApi implements MaplibreNativeApi {
  FakeApi({this.loads = true, this.pointerInput = false});

  final bool loads;

  @override
  final bool pointerInput;

  @override
  bool pointer(
    int viewId,
    PointerPhase phase,
    int pointer,
    double x,
    double y, {
    bool touch = true,
  }) {
    calls.add('pointer $viewId ${phase.name}');
    return pointerInput;
  }

  ViewStatus nextStatus = const ViewStatus(MapPhase.starting);
  final List<String> calls = [];

  @override
  bool register() {
    calls.add('register');
    return loads;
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
  }) {
    calls.add('camera $viewId $latitude $longitude $zoom');
    return true;
  }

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
    calls.add('gesture $viewId ${phase.name} $dx $dy');
    velocities.add(Offset(velocityX, velocityY));
    return true;
  }

  /// Release velocity of each gesture call (zero outside an end).
  final List<Offset> velocities = [];

  @override
  ViewStats? stats(int viewId) => null;

  @override
  ViewStatus? status(int viewId) {
    statusCalls++;
    return nextStatus;
  }

  int statusCalls = 0;

  @override
  MapCamera? getCamera(int viewId) => null;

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
  }) {
    calls.add('cameraPadded $viewId $latitude $longitude');
    return true;
  }

  @override
  bool setStyleJson(int viewId, String json) {
    calls.add('style $viewId');
    return true;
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
    calls.add('image $viewId $name ${width}x$height');
    return true;
  }

  @override
  bool setGeoJson(int viewId, String sourceId, String geoJson) {
    calls.add('geojson $viewId $sourceId');
    return true;
  }
}

/// Records platform_views calls; [failCreate] makes 'create' throw like a
/// factory that returned IHS_PV_ERR_UNSUPPORTED.
List<MethodCall> mockPlatformViews(
  WidgetTester tester, {
  bool failCreate = false,
}) {
  final calls = <MethodCall>[];
  tester.binding.defaultBinaryMessenger.setMockMethodCallHandler(
    SystemChannels.platform_views,
    (call) async {
      calls.add(call);
      if (failCreate && call.method == 'create') {
        throw PlatformException(code: 'error', message: 'unsupported');
      }
      return null;
    },
  );
  return calls;
}

void main() {
  TestWidgetsFlutterBinding.ensureInitialized();

  group('encodeCreationParams', () {
    test('writes one key=value per line, as ParseConfig reads it', () {
      final text = utf8.decode(
        encodeCreationParams(
          styleUrl: 'file:///maps/style.json',
          latitude: 50.1109,
          longitude: 8.6821,
          zoom: 14,
        ),
      );
      expect(
        text,
        'style=file:///maps/style.json\nlat=50.1109\nlon=8.6821\nzoom=14.0\n',
      );
    });

    test('adds key and keep_ms only with a map key', () {
      final text = utf8.decode(
        encodeCreationParams(
          styleUrl: 's',
          latitude: 0,
          longitude: 0,
          zoom: 1,
          mapKey: 'nav',
          keepAlive: const Duration(seconds: 30),
        ),
      );
      expect(text, endsWith('key=nav\nkeep_ms=30000\n'));
      final plain = utf8.decode(
        encodeCreationParams(styleUrl: 's', latitude: 0, longitude: 0, zoom: 1),
      );
      expect(plain, isNot(contains('key=')));
    });

    test('a newline in the URL cannot inject another key', () {
      final text = utf8.decode(
        encodeCreationParams(
          styleUrl: 'file:///a.json\nzoom=99',
          latitude: 0,
          longitude: 0,
          zoom: 3,
        ),
      );
      expect(text.split('\n').where((l) => l.startsWith('zoom=')), [
        'zoom=3.0',
      ]);
    });
  });

  test('libraryCandidates puts MLV_LIBRARY first', () {
    expect(libraryCandidates({'MLV_LIBRARY': '/x/lib.so'}), [
      '/x/lib.so',
      'libmaplibre_view.so',
      'lib/libmaplibre_view.so',
    ]);
    expect(libraryCandidates({}).first, 'libmaplibre_view.so');
  });

  testWidgets('shows the fallback when the library is missing', (tester) async {
    final api = FakeApi(loads: false);
    await tester.pumpWidget(
      MaplibreView(
        styleUrl: 'file:///s.json',
        latitude: 0,
        longitude: 0,
        api: api,
        unavailable: const Text('no map', textDirection: TextDirection.ltr),
      ),
    );
    expect(find.text('no map'), findsOneWidget);
    expect(api.calls, ['register']);
  });

  test('encodeCreationParams writes the gesture settings only when set', () {
    String text({bool pinchPan = true, bool zoomAtCenter = false}) =>
        utf8.decode(
          encodeCreationParams(
            styleUrl: 'file:///s.json',
            latitude: 1,
            longitude: 2,
            zoom: 3,
            pinchPan: pinchPan,
            zoomAtCenter: zoomAtCenter,
          ),
        );
    expect(text(), isNot(contains('pinch_pan')));
    expect(text(), isNot(contains('zoom_anchor')));
    final set = text(pinchPan: false, zoomAtCenter: true);
    expect(set, contains('pinch_pan=0\n'));
    expect(set, contains('zoom_anchor=center\n'));
  });

  testWidgets('with pointer input the pointers go to MapLibre, no deltas', (
    tester,
  ) async {
    mockPlatformViews(tester);
    final api = FakeApi(pointerInput: true);
    int? viewId;
    final phases = <GesturePhase>[];
    await tester.pumpWidget(
      MaterialApp(
        home: MaplibreView(
          styleUrl: 'file:///s.json',
          latitude: 50,
          longitude: 8,
          api: api,
          onCreated: (id) => viewId = id,
          onGesture: (phase, pan, scale) => phases.add(phase),
        ),
      ),
    );
    await tester.pumpAndSettle();
    expect(viewId, isNotNull);

    await tester.drag(find.byType(MaplibreView), const Offset(40, 0));
    await tester.pumpAndSettle();

    final pointers = api.calls.where((c) => c.startsWith('pointer ')).toList();
    expect(pointers.first, 'pointer $viewId down');
    expect(pointers, contains('pointer $viewId move'));
    expect(pointers.last, 'pointer $viewId up');
    // MapLibre moves the camera itself: no camera deltas from Flutter ...
    expect(api.calls.where((c) => c.startsWith('gesture ')), isEmpty);
    // ... but the host still hears about the gesture.
    expect(phases.first, GesturePhase.begin);
    expect(phases, contains(GesturePhase.update));
    expect(phases.last, GesturePhase.end);
  });

  group('pointer input: begin and end follow the fingers (#2)', () {
    late FakeApi api;
    late List<(GesturePhase, Offset)> steps;

    Future<void> pump(WidgetTester tester) async {
      mockPlatformViews(tester);
      api = FakeApi(pointerInput: true);
      steps = [];
      // A host with a tap handler (clear a highlight): its recognizer in the
      // arena makes the scale recognizer wait for the pan slop.
      await tester.pumpWidget(
        MaterialApp(
          home: GestureDetector(
            onTap: () {},
            child: MaplibreView(
              styleUrl: 'file:///s.json',
              latitude: 50,
              longitude: 8,
              api: api,
              onGesture: (phase, pan, scale) => steps.add((phase, pan)),
            ),
          ),
        ),
      );
      await tester.pumpAndSettle();
    }

    testWidgets('a short drag below the pan slop is reported', (tester) async {
      await pump(tester);
      final g = await tester.startGesture(
        tester.getCenter(find.byType(MaplibreView)),
      );
      await g.moveBy(const Offset(3, 0));
      await g.moveBy(const Offset(3, 0));
      await g.up();
      await tester.pumpAndSettle();

      expect(steps.map((s) => s.$1), [
        GesturePhase.begin,
        GesturePhase.update,
        GesturePhase.update,
        GesturePhase.end,
      ]);
      final pan = steps.fold<double>(0, (sum, s) => sum + s.$2.dx);
      expect(pan, 6);
    });

    testWidgets('a double tap is two gestures', (tester) async {
      await pump(tester);
      final at = tester.getCenter(find.byType(MaplibreView));
      await tester.tapAt(at);
      await tester.pump(const Duration(milliseconds: 100));
      await tester.tapAt(at);
      await tester.pumpAndSettle();

      expect(steps.map((s) => s.$1), [
        GesturePhase.begin,
        GesturePhase.end,
        GesturePhase.begin,
        GesturePhase.end,
      ]);
    });

    testWidgets('a pinch reports no pan when one finger lifts first', (
      tester,
    ) async {
      await pump(tester);
      final c = tester.getCenter(find.byType(MaplibreView));
      final a = await tester.startGesture(c - const Offset(60, 0));
      final b = await tester.startGesture(c + const Offset(60, 0), pointer: 7);
      for (var i = 0; i < 10; i++) {
        await a.moveBy(const Offset(-10, 0));
        await b.moveBy(const Offset(10, 0));
      }
      await a.up();
      await b.moveBy(const Offset(1, 0));
      await b.up();
      await tester.pumpAndSettle();

      // Spread symmetrically: the focal point stays (it swings by half a
      // step per event, one finger at a time, and back). When a finger
      // lifts, the focal point jumps to the other one; that is no pan.
      final pan = steps.fold<Offset>(Offset.zero, (sum, s) => sum + s.$2);
      expect(pan.distance, lessThan(8));
    });

    testWidgets('two fingers: one begin, one end', (tester) async {
      await pump(tester);
      final c = tester.getCenter(find.byType(MaplibreView));
      final a = await tester.startGesture(c - const Offset(40, 0));
      final b = await tester.startGesture(c + const Offset(40, 0), pointer: 7);
      await a.moveBy(const Offset(-20, 0));
      await b.moveBy(const Offset(20, 0));
      await a.up();
      await b.up();
      await tester.pumpAndSettle();

      final phases = steps.map((s) => s.$1).toList();
      expect(phases.where((p) => p == GesturePhase.begin), hasLength(1));
      expect(phases.where((p) => p == GesturePhase.end), hasLength(1));
      expect(phases.last, GesturePhase.end);
    });
  });

  testWidgets('disposed while create is on its way: dispose follows (#3)', (
    tester,
  ) async {
    final calls = <String>[];
    final created = Completer<void>();
    tester.binding.defaultBinaryMessenger.setMockMethodCallHandler(
      SystemChannels.platform_views,
      (call) async {
        calls.add(call.method);
        if (call.method == 'create') await created.future;
        return null;
      },
    );
    await tester.pumpWidget(
      MaterialApp(
        home: MaplibreView(
          styleUrl: 'file:///s.json',
          latitude: 50,
          longitude: 8,
          api: FakeApi(),
        ),
      ),
    );
    await tester.pump();
    expect(calls, ['create']);

    // The page goes before the shell answered.
    await tester.pumpWidget(const MaterialApp(home: SizedBox()));
    await tester.pump();
    expect(calls, ['create'], reason: 'nothing to dispose yet');

    created.complete();
    await tester.pumpAndSettle();
    expect(calls, ['create', 'dispose']);
  });

  testWidgets('creates the view and turns a drag into camera deltas', (
    tester,
  ) async {
    final created = <MethodCall>[];
    tester.binding.defaultBinaryMessenger.setMockMethodCallHandler(
      SystemChannels.platform_views,
      (call) async {
        created.add(call);
        return null;
      },
    );
    final api = FakeApi();
    int? viewId;
    final phases = <GesturePhase>[];
    var panX = 0.0;
    await tester.pumpWidget(
      MaterialApp(
        home: MaplibreView(
          styleUrl: 'file:///s.json',
          latitude: 50,
          longitude: 8,
          api: api,
          onCreated: (id) => viewId = id,
          onGesture: (phase, pan, scale) {
            phases.add(phase);
            panX += pan.dx;
          },
        ),
      ),
    );
    await tester.pumpAndSettle();

    final create = created.firstWhere((c) => c.method == 'create');
    final args = create.arguments as Map;
    expect(args['viewType'], maplibreViewType);
    expect(utf8.decode(args['params'] as Uint8List), contains('lat=50.0'));
    expect(viewId, isNotNull);

    await tester.drag(find.byType(MaplibreView), const Offset(40, 0));
    await tester.pumpAndSettle();

    expect(api.calls.first, 'register');
    expect(api.calls, contains('gesture $viewId begin 0.0 0.0'));
    expect(api.calls.where((c) => c.contains(' update ')), isNotEmpty);
    expect(api.calls.last, 'gesture $viewId end 0.0 0.0');
    expect(phases.first, GesturePhase.begin);
    expect(phases.last, GesturePhase.end);
    expect(panX, greaterThan(0));
    // A slow drag ends without speed: no glide.
    expect(api.velocities.last.distance, lessThan(200));

    // A fling to the left hands its speed over, so the map glides out.
    await tester.fling(find.byType(MaplibreView), const Offset(-200, 0), 1500);
    await tester.pumpAndSettle();
    expect(api.calls.last, startsWith('gesture $viewId end'));
    expect(api.velocities.last.dx, lessThan(-1000));
    expect(api.velocities.last.dy.abs(), lessThan(1));
  });

  testWidgets('falls back and reports when the style fails to load', (
    tester,
  ) async {
    mockPlatformViews(tester);
    final api = FakeApi();
    final errors = <String>[];
    await tester.pumpWidget(
      MaterialApp(
        home: MaplibreView(
          styleUrl: 'file:///missing.json',
          latitude: 0,
          longitude: 0,
          api: api,
          onError: errors.add,
          unavailable: const Text('fallback'),
        ),
      ),
    );
    await tester.pump();
    expect(find.text('fallback'), findsNothing);

    api.nextStatus = const ViewStatus(MapPhase.failed, 'style not found');
    await tester.pump(const Duration(milliseconds: 300));
    await tester.pump();
    expect(find.text('fallback'), findsOneWidget);
    expect(errors, ['style not found']);

    await tester.pump(const Duration(seconds: 1));
    expect(errors, hasLength(1));
  });

  testWidgets('reports every style load with its generation (#5)', (
    tester,
  ) async {
    mockPlatformViews(tester);
    final api = FakeApi();
    final loads = <int>[];
    await tester.pumpWidget(
      MaterialApp(
        home: MaplibreView(
          styleUrl: 'file:///s.json',
          latitude: 0,
          longitude: 0,
          api: api,
          onStyleLoaded: loads.add,
        ),
      ),
    );
    await tester.pump();
    await tester.pump(const Duration(milliseconds: 300));
    expect(loads, isEmpty);

    api.nextStatus = const ViewStatus(MapPhase.ready, '', 1);
    await tester.pump(const Duration(milliseconds: 300));
    expect(loads, [1]);

    // Day and night: the style loads again while the phase stays ready.
    await tester.pump(const Duration(seconds: 1));
    api.nextStatus = const ViewStatus(MapPhase.ready, 'GeoJSON route: x', 2);
    await tester.pump(const Duration(milliseconds: 300));
    expect(loads, [1, 2]);

    await tester.pump(const Duration(seconds: 1));
    expect(loads, [1, 2]);
  });

  testWidgets('without onStyleLoaded the status poll ends at ready', (
    tester,
  ) async {
    mockPlatformViews(tester);
    final api = FakeApi()..nextStatus = const ViewStatus(MapPhase.ready);
    await tester.pumpWidget(
      MaterialApp(
        home: MaplibreView(
          styleUrl: 'file:///s.json',
          latitude: 0,
          longitude: 0,
          api: api,
        ),
      ),
    );
    await tester.pump();
    await tester.pump(const Duration(milliseconds: 300));
    final polls = api.statusCalls;
    await tester.pump(const Duration(seconds: 1));
    expect(api.statusCalls, polls);
  });

  testWidgets('falls back when the shell refuses the view', (tester) async {
    mockPlatformViews(tester, failCreate: true);
    final errors = <String>[];
    await tester.pumpWidget(
      MaterialApp(
        home: MaplibreView(
          styleUrl: 'file:///s.json',
          latitude: 0,
          longitude: 0,
          api: FakeApi(),
          onError: errors.add,
          unavailable: const Text('fallback'),
        ),
      ),
    );
    await tester.pumpAndSettle();
    expect(find.text('fallback'), findsOneWidget);
    expect(errors.single, contains('view not created'));
  });

  testWidgets('sends the new physical size when the layout changes', (
    tester,
  ) async {
    final calls = mockPlatformViews(tester);
    final api = FakeApi()..nextStatus = const ViewStatus(MapPhase.ready);
    Widget sized(double w) => MaterialApp(
      home: Center(
        child: SizedBox(
          width: w,
          height: 200,
          child: MaplibreView(
            styleUrl: 'file:///s.json',
            latitude: 0,
            longitude: 0,
            api: api,
          ),
        ),
      ),
    );
    await tester.pumpWidget(sized(300));
    await tester.pumpAndSettle();
    final dpr = tester.view.devicePixelRatio;
    final create = calls.firstWhere((c) => c.method == 'create');
    expect((create.arguments as Map)['width'], 300 * dpr);

    await tester.pumpWidget(sized(400));
    await tester.pumpAndSettle();
    final resize = calls.where((c) => c.method == 'resize').toList();
    expect(resize, hasLength(1));
    expect((resize.single.arguments as Map)['width'], 400 * dpr);
    expect((resize.single.arguments as Map)['height'], 200 * dpr);
  });
}

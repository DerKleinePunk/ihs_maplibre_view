import 'dart:convert';

import 'package:flutter/material.dart';
import 'package:flutter/services.dart';
import 'package:flutter_test/flutter_test.dart';
import 'package:ihs_maplibre_view/ihs_maplibre_view.dart';

class FakeApi implements MaplibreNativeApi {
  FakeApi({this.loads = true});

  final bool loads;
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
  }) {
    calls.add('gesture $viewId ${phase.name} $dx $dy');
    return true;
  }

  @override
  ViewStats? stats(int viewId) => null;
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

  testWidgets('shows the fallback when the library is missing', (
    tester,
  ) async {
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
    await tester.pumpWidget(
      MaterialApp(
        home: MaplibreView(
          styleUrl: 'file:///s.json',
          latitude: 50,
          longitude: 8,
          api: api,
          onCreated: (id) => viewId = id,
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
  });
}

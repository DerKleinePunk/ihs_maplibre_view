// Example and measurement app for ihs_maplibre_view.
//
// Full-screen map with pan/pinch, zoom buttons and a test drive. The top line
// shows frames handed to the shell and shown per second, and the RSS.
//
// Environment:
//   MLV_STYLE      style URL (default: --dart-define=STYLE=…)
//   MLV_AUTODRIVE  1 = run the test drive twice, 8 s after start
//   MLV_MODE       egl | dmabuf (read by the native plugin)

import 'dart:async';
import 'dart:io';

import 'package:flutter/material.dart';
import 'package:ihs_maplibre_view/ihs_maplibre_view.dart';

const String defaultStyle = String.fromEnvironment(
  'STYLE',
  defaultValue: 'file:///home/pi/maplibre/style.json',
);

void main() => runApp(const ExampleApp());

class ExampleApp extends StatelessWidget {
  const ExampleApp({super.key});

  @override
  Widget build(BuildContext context) => MaterialApp(
    debugShowCheckedModeBanner: false,
    theme: ThemeData.dark(),
    home: const ExamplePage(),
  );
}

class ExamplePage extends StatefulWidget {
  const ExamplePage({super.key});

  @override
  State<ExamplePage> createState() => _ExamplePageState();
}

class _ExamplePageState extends State<ExamplePage> {
  final MaplibreNativeApi api = FfiMaplibreNativeApi();
  int? viewId;
  Timer? timer;
  ViewStats? last;
  String line = 'waiting for the map';
  String? failure;

  /// Map at 60 % width instead of full screen (tests resize).
  bool narrow = false;

  /// Map widget removed (tests parking and taking the map over).
  bool hidden = false;

  static int fdCount() {
    try {
      return Directory('/proc/self/fd').listSync().length;
    } on Object {
      return -1;
    }
  }

  @override
  void initState() {
    super.initState();
    timer = Timer.periodic(const Duration(seconds: 1), (_) => tick());
    if (Platform.environment['MLV_AUTODRIVE'] == '1') {
      Future<void>.delayed(const Duration(seconds: 8), () async {
        for (var i = 0; i < 2; i++) {
          await drive();
        }
      });
    }
    // MLV_SWITCH_TEST=n: remove and re-create the map n times (1 s shown,
    // 0.3 s gone), logging RSS and open fds every 50 switches.
    final switches = int.tryParse(
      Platform.environment['MLV_SWITCH_TEST'] ?? '',
    );
    if (switches != null) {
      Future<void>.delayed(const Duration(seconds: 8), () async {
        stderr.writeln('[example] switch 0 RSS ${rssMb()} MB fds ${fdCount()}');
        for (var i = 1; i <= switches && mounted; i++) {
          setState(() => hidden = true);
          await Future<void>.delayed(const Duration(milliseconds: 300));
          setState(() {
            hidden = false;
            viewId = null;
            last = null;
          });
          await Future<void>.delayed(const Duration(seconds: 1));
          if (i % 50 == 0) {
            stderr.writeln(
              '[example] switch $i RSS ${rssMb()} MB fds ${fdCount()} '
              '${viewId == null ? 'no view' : api.status(viewId!)}',
            );
          }
        }
        stderr.writeln('[example] switch test done');
      });
    }
    // MLV_RESIZE_TEST=n: switch between full and 60 % width n times, 2 s apart.
    final toggles = int.tryParse(Platform.environment['MLV_RESIZE_TEST'] ?? '');
    if (toggles != null) {
      Future<void>.delayed(const Duration(seconds: 6), () async {
        for (var i = 0; i < toggles && mounted; i++) {
          setState(() => narrow = !narrow);
          stderr.writeln('[example] resize ${narrow ? 'narrow' : 'full'}');
          await Future<void>.delayed(const Duration(seconds: 2));
        }
        stderr.writeln('[example] resize test done');
      });
    }
  }

  @override
  void dispose() {
    timer?.cancel();
    super.dispose();
  }

  int rssMb() {
    try {
      final s = File('/proc/self/status').readAsStringSync();
      final m = RegExp(r'VmRSS:\s+(\d+)').firstMatch(s);
      return m == null ? -1 : int.parse(m.group(1)!) ~/ 1024;
    } on Object {
      return -1;
    }
  }

  void tick() {
    final id = viewId;
    if (id == null) return;
    final s = api.stats(id);
    if (s == null) return;
    final p = last;
    last = s;
    if (p == null) return;
    final text =
        'handed over ${s.submitted - p.submitted}/s  '
        'shown ${s.presented - p.presented}/s  '
        'errors ${s.submitErrors}  RSS ${rssMb()} MB  '
        '${api.status(id) ?? '-'}  ${api.getCamera(id) ?? ''}';
    stderr.writeln('[example] $text');
    setState(() => line = text);
  }

  void cam(double lat, double lon, double zoom, {double ms = 0}) {
    final id = viewId;
    if (id == null) return;
    api.camera(id, latitude: lat, longitude: lon, zoom: zoom, durationMs: ms);
  }

  /// Frankfurt z14 east, Frankfurt z16 north, Hesse z8 east; 6 s each.
  Future<void> drive() async {
    const rides = [
      (50.1109, 8.6821, 50.1109, 8.7621, 14.0),
      (50.1109, 8.6821, 50.1209, 8.6821, 16.0),
      (50.60, 9.00, 50.60, 10.0, 8.0),
    ];
    for (final r in rides) {
      cam(r.$1, r.$2, r.$5);
      await Future<void>.delayed(const Duration(seconds: 3));
      stderr.writeln('[example] ride z${r.$5} start');
      cam(r.$3, r.$4, r.$5, ms: 6000);
      await Future<void>.delayed(const Duration(milliseconds: 6500));
    }
    stderr.writeln('[example] rides done');
  }

  void zoomBy(double factor) {
    final id = viewId;
    if (id == null) return;
    final size = MediaQuery.sizeOf(context);
    api.gesture(
      id,
      GesturePhase.none,
      scale: factor,
      anchorX: size.width / 2,
      anchorY: size.height / 2,
    );
  }

  @override
  Widget build(BuildContext context) {
    return Scaffold(
      body: Stack(
        children: [
          Positioned(
            left: 0,
            top: 0,
            bottom: 0,
            right: narrow ? MediaQuery.sizeOf(context).width * 0.4 : 0,
            child: hidden
                ? const ColoredBox(color: Colors.black)
                : MaplibreView(
                    mapKey: Platform.environment['MLV_NO_KEY'] == '1'
                        ? null
                        : 'example',
                    styleUrl: Platform.environment['MLV_STYLE'] ?? defaultStyle,
                    latitude: 50.1109,
                    longitude: 8.6821,
                    zoom: 14,
                    api: api,
                    onCreated: (id) {
                      setState(() => viewId = id);
                      // MLV_BEARING=<deg>: turn the map after 4 s (jump), then
                      // ease back to north and to <deg> again with padding.
                      final b = double.tryParse(
                        Platform.environment['MLV_BEARING'] ?? '',
                      );
                      if (b != null) {
                        Future<void>.delayed(const Duration(seconds: 4), () {
                          stderr.writeln('[example] bearing $b jump');
                          api.camera(
                            id,
                            latitude: 50.1109,
                            longitude: 8.6821,
                            zoom: 14,
                            bearing: b,
                          );
                        });
                        Future<void>.delayed(const Duration(seconds: 8), () {
                          stderr.writeln('[example] bearing $b padded ease');
                          api.cameraPadded(
                            id,
                            latitude: 50.1109,
                            longitude: 8.6821,
                            zoom: 14,
                            bearing: b,
                            padding: const EdgeInsets.only(top: 200),
                            durationMs: 900,
                          );
                        });
                      }
                    },
                    onError: (message) {
                      stderr.writeln('[example] map failed: $message');
                      setState(() => failure = message);
                    },
                    unavailable: Center(
                      child: Text(failure ?? 'libmaplibre_view.so not loaded'),
                    ),
                  ),
          ),
          Positioned(
            left: 8,
            top: 8,
            child: Container(
              color: Colors.black54,
              padding: const EdgeInsets.all(6),
              child: Text(line, style: const TextStyle(fontSize: 16)),
            ),
          ),
          Positioned(
            right: 8,
            bottom: 8,
            child: Column(
              mainAxisSize: MainAxisSize.min,
              children: [
                FloatingActionButton.small(
                  heroTag: 'in',
                  onPressed: () => zoomBy(2),
                  child: const Icon(Icons.add),
                ),
                const SizedBox(height: 8),
                FloatingActionButton.small(
                  heroTag: 'out',
                  onPressed: () => zoomBy(0.5),
                  child: const Icon(Icons.remove),
                ),
                const SizedBox(height: 8),
                FloatingActionButton.small(
                  heroTag: 'drive',
                  onPressed: drive,
                  child: const Icon(Icons.directions_car),
                ),
                const SizedBox(height: 8),
                FloatingActionButton.small(
                  heroTag: 'narrow',
                  onPressed: () => setState(() => narrow = !narrow),
                  child: const Icon(Icons.width_normal),
                ),
              ],
            ),
          ),
        ],
      ),
    );
  }
}

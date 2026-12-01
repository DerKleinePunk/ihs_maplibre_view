/// MapLibre Native as an ivi-homescreen platform view.
///
/// The native plugin `libmaplibre_view.so` renders the map with MapLibre
/// Native and hands every frame to ivi-homescreen (EGLImage layer or dma-buf).
/// This package creates the view and drives it over FFI.
library;

export 'src/maplibre_view.dart';
export 'src/native_api.dart';

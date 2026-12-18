// MapLibre Native as an ivi-homescreen platform view (ihs_shared,
// ihs/platform_view.h, ivi-homescreen 3.0), built like video_grabber's
// grabber_view.cc.
//
// Each view owns a thread with its own GMainContext. On it lives a MapLibre
// runtime and map (GObject binding of maplibre-native-ffi, which delivers its
// callbacks on the thread-default main context of the calling thread). The map
// renders in CONTINUOUS mode; how finished frames reach the shell is picked by
// ChooseMode (view_config.h):
//
// - EGLImage (default, wherever the shell samples image layers, also without
//   a gbm device, e.g. wayland-egl under WSLg): MapLibre renders into a ring
//   of GL textures in a context shared with the shell; each frame goes to the
//   shell as an EGLImage layer (ihs_pv_submit_layers). No dma-buf, no copy.
// - dma-buf (drm-kms-egl, or MLV_MODE=dmabuf): MapLibre renders into a ring of
//   dma-bufs it allocates itself (EGL, ARGB8888 linear); each frame goes to
//   ihs_pv_submit, which scans it out on a KMS plane or draws it as a texture.
//
// Dart loads the library, calls mlv_register() and drives the camera with the
// mlv_* functions below. All of them only post work to the view's thread.

#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GLES2/gl2.h>
#include <glib.h>
#include <maplibre-native-ffi.h>
#include <poll.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <functional>
#include <future>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <thread>

#include "ihs/platform_view.h"
#include "view_config.h"

namespace mlv {
namespace {

constexpr const char* kViewType = "local_map/maplibre";
constexpr uint32_t kRingSize = 4;
constexpr size_t kMaxHeld = 2;   // frames the shell may still be reading
constexpr int kMinFrameMs = 15;  // ~60 fps cap for demands
// Frames submitted but not yet reported presented before a redraw waits for
// the display. MLV_PACE=<n> overrides it, 0 turns the wait off.
constexpr uint64_t kMaxUnpresented = 3;
// A redraw waiting for presented goes ahead after this anyway (a backend
// that drops the report, a frame replaced before it was shown).
constexpr guint kPresentTimeoutMs = 100;
constexpr uint32_t kFourccArgb8888 = 0x34325241;  // 'AR24'
constexpr uint32_t kFourccXrgb8888 = 0x34325258;  // 'XR24'
constexpr uint64_t kModLinear = 0;

uint64_t NowNs() {
  return static_cast<uint64_t>(
      std::chrono::duration_cast<std::chrono::nanoseconds>(
          std::chrono::steady_clock::now().time_since_epoch())
          .count());
}

// The shell's EGL objects (for Mode::kEglImage), read on the platform thread.
struct EglShare {
  EGLDisplay display = EGL_NO_DISPLAY;
  EGLConfig config = nullptr;
  EGLContext context = EGL_NO_CONTEXT;
};

struct Stats {
  std::atomic<uint64_t> demanded{0};
  std::atomic<uint64_t> submitted{0};
  std::atomic<uint64_t> presented{0};
  std::atomic<uint64_t> submit_errors{0};
};

void LogError(int32_t id, const char* what, GError* err) {
  std::fprintf(stderr, "[maplibre_view] view %d: %s: %s\n", id, what,
               (err != nullptr) ? err->message : "?");
  if (err != nullptr) {
    g_error_free(err);
  }
}

// What mlv_state() reports.
enum class ViewState : int { kStarting = 0, kReady = 1, kFailed = 2 };

class MapView {
 public:
  MapView(int32_t id, IhsPlatformView* view, uint32_t width, uint32_t height,
          Config config, Mode mode, EglShare egl)
      : id_(id),
        view_(view),
        width_(width),
        height_(height),
        config_(std::move(config)),
        mode_(mode),
        egl_(egl) {}

  ~MapView() { Stop(); }

  void Start() {
    thread_ = std::thread([this] { Run(); });
    std::unique_lock<std::mutex> lock(ready_mutex_);
    ready_cv_wait(lock);
  }

  void Stop() {
    if (!thread_.joinable()) {
      return;
    }
    if (!torn_down_.load()) {
      Post([this] { Teardown(); });
    }
    thread_.join();
  }

  // Runs @fn on the view's thread and waits for it (platform thread only).
  void RunSync(std::function<void()> fn) {
    std::promise<void> done;
    Post([&] {
      fn();
      done.set_value();
    });
    done.get_future().wait();
  }

  [[nodiscard]] const Config& config() const { return config_; }
  [[nodiscard]] Mode mode() const { return mode_; }

  // The view is going away but the map stays: no more ihs_pv calls for it,
  // frames released, then after keep_ms on_expired runs on the view's thread.
  // Platform thread; returns once nothing touches the old view any more.
  void Park(std::function<void(MapView*)> on_expired) {
    RunSync([this, on_expired = std::move(on_expired)]() mutable {
      // No GL work while parked: the shell may be shutting down and taking
      // its EGL display (our share group) with it.
      parked_ = true;
      DisposeRecognizer();  // the next view makes its own, with its config
      view_ = nullptr;
      suspended_.store(true);
      ReleaseHeld();
      waiting_present_.store(false);
      presented_seen_.store(false);
      presented_seq_.store(0);
      ArmKeepTimeout(std::move(on_expired));
    });
  }

  // A new view takes the parked map over: same thread, runtime, map, session.
  void Adopt(int32_t id, IhsPlatformView* view, uint32_t w, uint32_t h,
             const Config& config) {
    RunSync([=] {
      CancelKeepTimeout();
      parked_ = false;
      id_ = id;
      view_ = view;
      if (!config.style.empty() && config.style != config_.style) {
        SetStyleUrl(config.style);
      }
      config_ = config;
      // A new view has an empty import cache; the shell sees the ring afresh.
      Resize(w, h);
      suspended_.store(false);
      format_logged_ = false;
      std::fprintf(
          stderr,
          "[maplibre_view] view %d: took over parked map '%s' (%ux%u)\n", id_,
          config_.key.c_str(), width_, height_);
      ServiceDriver();
      OnFrame();
      Demand();
    });
  }

  // Runs @fn on the view's thread.
  void Post(std::function<void()> fn) {
    auto* f = new std::function<void()>(std::move(fn));
    g_main_context_invoke_full(
        ctx_, G_PRIORITY_DEFAULT,
        [](gpointer data) -> gboolean {
          (*static_cast<std::function<void()>*>(data))();
          return G_SOURCE_REMOVE;
        },
        f,
        [](gpointer data) {
          delete static_cast<std::function<void()>*>(data);
        });
  }

  void SetSuspended(bool s) {
    const bool was = suspended_.exchange(s);
    if (was && !s) {
      Post([this] { Demand(); });
    }
  }
  void SetTransform(uint32_t t) { transform_ = t; }
  void SetMaxUnpresented(uint64_t n) { max_unpresented_ = n; }
  // Display thread: the frame submitted with @seq (and all before it) is on
  // screen or superseded. Wakes a redraw that waited for it.
  void OnPresented(uint64_t seq) {
    stats_.presented.fetch_add(1);
    if (seq == 0) {
      return;  // ihs_pv_submit: no sequence to pace on
    }
    presented_seen_.store(true);
    uint64_t prev = presented_seq_.load();
    while (seq > prev && !presented_seq_.compare_exchange_weak(prev, seq)) {
    }
    if (waiting_present_.exchange(false)) {
      Post([this] { OnRedraw(); });
    }
  }
  Stats& stats() { return stats_; }

  [[nodiscard]] ViewState state() const {
    return static_cast<ViewState>(state_.load());
  }
  std::string error() {
    std::scoped_lock const lock(error_mutex_);
    return error_;
  }
  // Style loads so far: counts up after the style's images and GeoJSON data
  // were set again (#5).
  [[nodiscard]] int64_t style_generation() const {
    return style_generation_.load();
  }

  // New size in physical pixels, on the view's thread.
  void Resize(uint32_t w, uint32_t h) {
    if (w == 0 || h == 0 || (w == width_ && h == height_) || !attached_) {
      return;
    }
    ReleaseHeld();
    if (mode_ == Mode::kEglImage) {
      ResizeEglTextures(w, h);
    } else {
      MaplibreNativeFfiLogicalExtent const extent{w, h, 1.0};
      maplibre_native_ffi_map_resize_async(map_, &extent, nullptr, nullptr);
      width_ = w;
      height_ = h;
    }
    // Same buffer ids, new buffers: let the shell drop its imports.
    if (ihs_pv_retire_buffer != nullptr && view_ != nullptr) {
      for (uint32_t i = 0; i < kRingSize; ++i) {
        ihs_pv_retire_buffer(view_, i);
      }
    }
    std::fprintf(stderr, "[maplibre_view] view %d: resized to %ux%u\n", id_, w,
                 h);
  }
  [[nodiscard]] int32_t id() const { return id_; }

  // --- camera, on the view's thread -------------------------------------
  void Camera(double lat, double lon, double zoom, double bearing, double pitch,
              double duration_ms, const double* padding = nullptr) {
    if (map_ == nullptr) {
      return;
    }
    // Since v0.202612.5 the padding is the map's setting, not the camera's:
    // it stays until changed. A camera without padding means none, as it did
    // when the padding was part of each camera.
    std::array<double, 4> const want =
        padding != nullptr ? std::array<double, 4>{padding[0], padding[1],
                                                   padding[2], padding[3]}
                           : std::array<double, 4>{};
    if (want != padding_) {
      SetPadding(want);
    }
    MaplibreNativeFfiCameraOptions* cam =
        maplibre_native_ffi_camera_options_new();
    MaplibreNativeFfiLatLng const ll{lat, lon};
    maplibre_native_ffi_camera_options_set_center(cam, &ll);
    if (zoom >= 0) {
      maplibre_native_ffi_camera_options_set_zoom(cam, zoom);
    }
    if (!std::isnan(bearing)) {
      maplibre_native_ffi_camera_options_set_bearing(cam, bearing);
    }
    if (!std::isnan(pitch)) {
      maplibre_native_ffi_camera_options_set_pitch(cam, pitch);
    }
    MaplibreNativeFfiCameraUpdate* upd =
        maplibre_native_ffi_camera_update_new();
    maplibre_native_ffi_camera_update_set_camera(upd, cam);
    if (duration_ms > 0) {
      MaplibreNativeFfiAnimationOptions* anim =
          maplibre_native_ffi_animation_options_new();
      maplibre_native_ffi_animation_options_set_duration_ms(anim, duration_ms);
      maplibre_native_ffi_camera_update_set_animation(upd, anim);
      maplibre_native_ffi_camera_update_set_mode(
          upd, MAPLIBRE_NATIVE_FFI_CAMERA_UPDATE_MODE_EASE);
      g_object_unref(anim);
    } else {
      maplibre_native_ffi_camera_update_set_mode(
          upd, MAPLIBRE_NATIVE_FFI_CAMERA_UPDATE_MODE_JUMP);
    }
    maplibre_native_ffi_map_update_camera_async(map_, upd, nullptr, nullptr);
    g_object_unref(upd);
    g_object_unref(cam);
  }

  // Reads the camera after it changed; camera() hands the last one out.
  void QueryCamera() {
    if ((map_ == nullptr) || torn_down_.load()) {
      return;
    }
    maplibre_native_ffi_map_get_camera_async(
        map_,
        [](GObject* obj, GAsyncResult* res, gpointer self) {
          auto* v = static_cast<MapView*>(self);
          GError* err = nullptr;
          MaplibreNativeFfiCameraQueryResult* r =
              maplibre_native_ffi_map_get_camera_finish(
                  MAPLIBRE_NATIVE_FFI_MAP(obj), res, &err);
          if (r == nullptr) {
            if (err != nullptr) {
              g_error_free(err);
            }
            return;
          }
          {
            std::scoped_lock const lock(v->camera_mutex_);
            v->camera_ = {r->camera.center.latitude, r->camera.center.longitude,
                          r->camera.zoom, r->camera.bearing, r->camera.pitch};
            v->has_camera_ = true;
          }
          maplibre_native_ffi_camera_query_result_free(r);
        },
        this);
  }

  // Last camera MapLibre reported: lat, lon, zoom, bearing, pitch.
  bool camera(double out[5]) {
    std::scoped_lock const lock(camera_mutex_);
    if (!has_camera_) {
      return false;
    }
    std::copy(camera_.begin(), camera_.end(), out);
    return true;
  }

  void SetStyleJson(const std::string& json) {
    if (map_ == nullptr) {
      return;
    }
    style_loaded_ = false;
    MaplibreNativeFfiJsonDocument* doc =
        maplibre_native_ffi_json_document_new_text(json.c_str());
    maplibre_native_ffi_map_set_style_async(
        map_, doc, &CommandDone<maplibre_native_ffi_map_set_style_finish>,
        new CommandCtx{this, "set style"});
    maplibre_native_ffi_json_document_free(doc);
  }

  void SetStyleUrl(const std::string& url) {
    if (map_ == nullptr) {
      return;
    }
    style_loaded_ = false;
    MaplibreNativeFfiJsonDocument* doc =
        maplibre_native_ffi_json_document_new_url(url.c_str());
    maplibre_native_ffi_map_set_style_async(
        map_, doc, &CommandDone<maplibre_native_ffi_map_set_style_finish>,
        new CommandCtx{this, "set style"});
    maplibre_native_ffi_json_document_free(doc);
  }

  // Finish callback of a map command: a failure is logged and becomes the
  // view's last error (the phase stays), instead of vanishing (#5). A style
  // load that another one replaced reports CANCELLED; that is no error.
  struct CommandCtx {
    MapView* v;
    std::string what;
  };
  using FinishFn = MaplibreNativeFfiCommandCompletion* (*)(
      MaplibreNativeFfiMap*, GAsyncResult*, GError**);
  template <FinishFn finish>
  static void CommandDone(GObject* obj, GAsyncResult* res, gpointer data) {
    auto* c = static_cast<CommandCtx*>(data);
    GError* err = nullptr;
    MaplibreNativeFfiCommandCompletion* done =
        finish(MAPLIBRE_NATIVE_FFI_MAP(obj), res, &err);
    if (done != nullptr) {
      maplibre_native_ffi_command_completion_free(done);
    } else if (err != nullptr &&
               !g_error_matches(err, MAPLIBRE_NATIVE_FFI_ERROR,
                                MAPLIBRE_NATIVE_FFI_ERROR_CANCELLED)) {
      c->v->CommandFailed(c->what, err->message);
    }
    g_clear_error(&err);
    delete c;
  }

  void CommandFailed(const std::string& what, const char* message) {
    const std::string text =
        what + ": " + ((message != nullptr) ? message : "?");
    std::fprintf(stderr, "[maplibre_view] view %d: %s\n", id_, text.c_str());
    SetError(text);
  }

  // Premultiplied RGBA, kept so it is set again after every style load.
  struct StyleImage {
    uint32_t width = 0;
    uint32_t height = 0;
    float pixel_ratio = 1;
    std::string pixels;
  };

  void SetStyleImage(const std::string& name, StyleImage image) {
    images_by_name_[name] = std::move(image);
    if (style_loaded_) {
      ApplyStyleImage(name, images_by_name_[name]);
    }
  }

  void ApplyStyleImage(const std::string& name, const StyleImage& im) {
    if (map_ == nullptr) {
      return;
    }
    MaplibreNativeFfiPremultipliedRgba8Image* img =
        maplibre_native_ffi_premultiplied_rgba8_image_new();
    maplibre_native_ffi_premultiplied_rgba8_image_set_width(img, im.width);
    maplibre_native_ffi_premultiplied_rgba8_image_set_height(img, im.height);
    maplibre_native_ffi_premultiplied_rgba8_image_set_stride(img, im.width * 4);
    GBytes* bytes = g_bytes_new(im.pixels.data(), im.pixels.size());
    maplibre_native_ffi_premultiplied_rgba8_image_set_pixels(img, bytes);
    g_bytes_unref(bytes);
    MaplibreNativeFfiStyleImageOptions* opts =
        maplibre_native_ffi_style_image_options_new();
    maplibre_native_ffi_style_image_options_set_pixel_ratio(opts,
                                                            im.pixel_ratio);
    maplibre_native_ffi_map_set_style_image_async(
        map_, name.c_str(), img, opts,
        &CommandDone<maplibre_native_ffi_map_set_style_image_finish>,
        new CommandCtx{this, "style image " + name});
    g_object_unref(opts);
    g_object_unref(img);
  }

  // Kept like the style images and set again after every style load: data
  // sent before the style had its sources (status still starting, or right
  // after a style change such as day and night) was lost without a word (#5).
  void SetGeoJson(const std::string& source, const std::string& data) {
    geo_json_by_source_[source] = data;
    if (style_loaded_) {
      ApplyGeoJson(source, geo_json_by_source_[source]);
    }
  }

  void ApplyGeoJson(const std::string& source, const std::string& data) {
    if (map_ == nullptr) {
      return;
    }
    MaplibreNativeFfiJsonDocument* doc =
        maplibre_native_ffi_json_document_new_text(data.c_str());
    maplibre_native_ffi_map_set_geo_json_source_data_async(
        map_, source.c_str(), doc,
        &CommandDone<maplibre_native_ffi_map_set_geo_json_source_data_finish>,
        new CommandCtx{this, "GeoJSON " + source});
    maplibre_native_ffi_json_document_free(doc);
  }

  // Pan by (dx, dy) screen pixels, and/or scale around (ax, ay).
  void Gesture(int phase, double dx, double dy, double scale, double ax,
               double ay) {
    if (map_ == nullptr) {
      return;
    }
    MarkMoving();
    MaplibreNativeFfiCameraDelta* d = maplibre_native_ffi_camera_delta_new();
    if (dx != 0 || dy != 0) {
      MaplibreNativeFfiScreenPoint const off{dx, dy};
      maplibre_native_ffi_camera_delta_set_offset(d, &off);
    }
    if (scale > 0 && scale != 1.0) {
      maplibre_native_ffi_camera_delta_set_scale(d, scale);
      MaplibreNativeFfiScreenPoint const anchor{ax, ay};
      maplibre_native_ffi_camera_delta_set_anchor(d, &anchor);
    }
    // mln-rs has no gesture phase on a delta; its gesture recognizer would
    // take raw pointer input instead (probe: plain deltas).
    (void)phase;
    maplibre_native_ffi_map_apply_camera_delta_async(map_, d, nullptr, nullptr);
    g_object_unref(d);
  }

  // Raw pointer input for MapLibre's gesture recognizer, in logical pixels:
  // @phase 0 down, 1 move, 2 up, 3 cancel. The recognizer pans, pinches,
  // glides and double-tap zooms by itself; the time comes from this thread's
  // monotonic clock, the same one its ticks use. View thread.
  void Pointer(int phase, uint32_t pointer, double x, double y, bool touch) {
    if (map_ == nullptr || parked_) {
      return;
    }
    if (recognizer_ == nullptr && !CreateRecognizer()) {
      return;
    }
    MarkMoving();
    MaplibreNativeFfiGestureInput* input = nullptr;
    MaplibreNativeFfiGesturePointer const p{pointer, {x, y}};
    switch (phase) {
      case 0: {
        // The flags are bits; the header declares them as a plain enum.
        constexpr auto kFlags =
            // NOLINTNEXTLINE(clang-analyzer-optin.core.EnumCastOutOfRange)
            static_cast<MaplibreNativeFfiGesturePointerFlag>(
                MAPLIBRE_NATIVE_FFI_GESTURE_POINTER_ALLOW_PINCH |
                MAPLIBRE_NATIVE_FFI_GESTURE_POINTER_ALLOW_TAP_DRAG);
        MaplibreNativeFfiGesturePointerDown const down{
            pointer,
            touch ? MAPLIBRE_NATIVE_FFI_POINTER_KIND_TOUCH
                  : MAPLIBRE_NATIVE_FFI_POINTER_KIND_MOUSE,
            {x, y},
            MAPLIBRE_NATIVE_FFI_GESTURE_DRAG_PAN,
            kFlags};
        input = maplibre_native_ffi_gesture_input_new_pointer_down(&down);
        break;
      }
      case 1:
        input = maplibre_native_ffi_gesture_input_new_pointer_move(&p);
        break;
      case 2:
        input = maplibre_native_ffi_gesture_input_new_pointer_up(&p);
        break;
      case 3:
        input = maplibre_native_ffi_gesture_input_new_pointer_cancel(&p);
        break;
      default:
        return;
    }
    HandleGesture(input);
    maplibre_native_ffi_gesture_input_free(input);
  }

  // Ends a gesture whose content moved at (@vx, @vy) logical pixels per second
  // at release. Probe on mln-rs: the glide is an eased delta of v * tau
  // (exponential decay with a time constant like UIScrollView's), no glide
  // below 200 px/s; the library's own momentum lives in its gesture
  // recognizer, which takes pointer input.
  void GestureEnd(double vx, double vy) {
    if (map_ == nullptr) {
      return;
    }
    MarkMoving();
    constexpr double kMinGlide = 200;  // px/s
    constexpr double kTauS = 0.325;
    if (std::hypot(vx, vy) < kMinGlide) {
      return;
    }
    MaplibreNativeFfiCameraDelta* d = maplibre_native_ffi_camera_delta_new();
    MaplibreNativeFfiScreenPoint const off{vx * kTauS, vy * kTauS};
    maplibre_native_ffi_camera_delta_set_offset(d, &off);
    MaplibreNativeFfiAnimationOptions* anim =
        maplibre_native_ffi_animation_options_new();
    maplibre_native_ffi_animation_options_set_duration_ms(anim,
                                                          kTauS * 3 * 1000);
    maplibre_native_ffi_camera_delta_set_animation(d, anim);
    g_object_unref(anim);
    maplibre_native_ffi_map_apply_camera_delta_async(map_, d, nullptr, nullptr);
    g_object_unref(d);
  }

 private:
  // Creates the gesture recognizer for this view's map, with the gesture
  // settings of its config. No bearing or pitch: the view never rotates or
  // tilts by touch. View thread.
  bool CreateRecognizer() {
    MaplibreNativeFfiGestureOptions* opts =
        maplibre_native_ffi_gesture_options_new();
    MaplibreNativeFfiGestureAxes* axes = maplibre_native_ffi_gesture_axes_new();
    maplibre_native_ffi_gesture_axes_set_bearing(axes, FALSE);
    maplibre_native_ffi_gesture_axes_set_pitch(axes, FALSE);
    maplibre_native_ffi_gesture_options_set_axes(opts, axes);
    MaplibreNativeFfiGestureBehaviorOptions* behavior =
        maplibre_native_ffi_gesture_behavior_options_new();
    MaplibreNativeFfiGesturePinchOptions* pinch =
        maplibre_native_ffi_gesture_pinch_options_new();
    maplibre_native_ffi_gesture_pinch_options_set_pan(
        pinch, config_.pinch_pan ? TRUE : FALSE);
    maplibre_native_ffi_gesture_pinch_options_set_zoom_anchor(
        pinch, config_.zoom_at_center
                   ? MAPLIBRE_NATIVE_FFI_GESTURE_ANCHOR_CAMERA_CENTER
                   : MAPLIBRE_NATIVE_FFI_GESTURE_ANCHOR_FOCAL_POINT);
    maplibre_native_ffi_gesture_behavior_options_set_pinch(behavior, pinch);
    maplibre_native_ffi_gesture_options_set_gestures(opts, behavior);
    GError* err = nullptr;
    recognizer_ =
        maplibre_native_ffi_map_gesture_recognizer_create(map_, opts, &err);
    g_object_unref(pinch);
    g_object_unref(behavior);
    g_object_unref(axes);
    g_object_unref(opts);
    if (recognizer_ == nullptr) {
      LogError(id_, "gesture recognizer", err);
      return false;
    }
    return true;
  }

  // Feeds @input to the recognizer and arms the tick it asks for. A glide
  // runs in the map by itself; ticks are only for long presses, pending taps
  // and easing deltas. View thread.
  void HandleGesture(const MaplibreNativeFfiGestureInput* input) {
    if (recognizer_ == nullptr) {
      return;
    }
    CancelGestureTick();
    GError* err = nullptr;
    const double now_ms = static_cast<double>(g_get_monotonic_time()) / 1000.0;
    MaplibreNativeFfiGestureResult* r =
        maplibre_native_ffi_gesture_recognizer_handle(recognizer_, input,
                                                      now_ms, &err);
    if (r == nullptr) {
      LogError(id_, "gesture", err);
      return;
    }
    double delay_ms = -1;
    switch (maplibre_native_ffi_gesture_result_get_next_tick(r)) {
      case MAPLIBRE_NATIVE_FFI_GESTURE_NEXT_TICK_FRAME:
        delay_ms = kGestureFrameMs;
        break;
      case MAPLIBRE_NATIVE_FFI_GESTURE_NEXT_TICK_AT:
        delay_ms = std::max(
            1.0,
            maplibre_native_ffi_gesture_result_get_next_tick_ms(r) - now_ms);
        break;
      default:
        break;
    }
    maplibre_native_ffi_gesture_result_free(r);
    if (delay_ms > 0) {
      gesture_tick_ = g_timeout_source_new(static_cast<guint>(delay_ms));
      g_source_set_callback(
          gesture_tick_,
          [](gpointer self) -> gboolean {
            auto* v = static_cast<MapView*>(self);
            g_source_unref(v->gesture_tick_);
            v->gesture_tick_ = nullptr;
            MaplibreNativeFfiGestureInput* tick =
                maplibre_native_ffi_gesture_input_new_tick();
            v->HandleGesture(tick);
            maplibre_native_ffi_gesture_input_free(tick);
            return G_SOURCE_REMOVE;
          },
          this, nullptr);
      g_source_attach(gesture_tick_, ctx_);
    }
  }

  void CancelGestureTick() {
    if (gesture_tick_ != nullptr) {
      g_source_destroy(gesture_tick_);
      g_source_unref(gesture_tick_);
      gesture_tick_ = nullptr;
    }
  }

  // Before the map changes hands (park) or goes (teardown). A glide that the
  // recognizer started keeps going in the map. View thread.
  void DisposeRecognizer() {
    CancelGestureTick();
    if (recognizer_ != nullptr) {
      g_object_unref(recognizer_);
      recognizer_ = nullptr;
    }
  }

  // Sets the map's padding (top, left, bottom, right in view pixels). The
  // picture stays where it is; the camera that follows places the center.
  // View thread.
  void SetPadding(std::array<double, 4> const& p) {
    MaplibreNativeFfiMapOptions* opts = maplibre_native_ffi_map_options_new();
    MaplibreNativeFfiEdgeInsets const insets{p[0], p[1], p[2], p[3]};
    maplibre_native_ffi_map_options_set_padding(opts, &insets);
    maplibre_native_ffi_map_options_set_padding_keep(
        opts, MAPLIBRE_NATIVE_FFI_PADDING_KEEP_PICTURE);
    maplibre_native_ffi_map_set_options_async(map_, opts, nullptr, nullptr);
    g_object_unref(opts);
    padding_ = p;
  }

  void ready_cv_wait(std::unique_lock<std::mutex>& lock) {
    ready_cv_.wait(lock, [this] { return ctx_ready_; });
  }

  void SetError(const std::string& what) {
    std::scoped_lock const lock(error_mutex_);
    error_ = what;
  }

  void Fail(const char* what, GError* err) {
    SetError(std::string(what) + ": " +
             ((err != nullptr) ? err->message : "?"));
    state_.store(static_cast<int>(ViewState::kFailed));
    LogError(id_, what, err);
  }

  // Style loaded -> ready; loading failed before that -> failed. Later
  // failures (a tile, a render error) only leave their message.
  void OnEvents(GPtrArray* events) {
    for (guint i = 0; i < events->len; ++i) {
      const auto* e = static_cast<const MaplibreNativeFfiRuntimeEvent*>(
          g_ptr_array_index(events, i));
      const auto type = maplibre_native_ffi_runtime_event_get_event_type(e);
      const char* msg = maplibre_native_ffi_runtime_event_get_message(e);
      if (type == MAPLIBRE_NATIVE_FFI_RUNTIME_EVENT_MAP_CAMERA_DID_CHANGE) {
        QueryCamera();
        continue;
      }
      if (type == MAPLIBRE_NATIVE_FFI_RUNTIME_EVENT_MAP_TILE_ACTION) {
        ++fl_tiles_;
        continue;
      }
      if (type == MAPLIBRE_NATIVE_FFI_RUNTIME_EVENT_MAP_SOURCE_CHANGED) {
        ++fl_sources_;
        continue;
      }
      if (type == MAPLIBRE_NATIVE_FFI_RUNTIME_EVENT_MAP_STYLE_LOADED) {
        style_loaded_ = true;
        for (const auto& [name, im] : images_by_name_) {
          ApplyStyleImage(name, im);
        }
        for (const auto& [source, data] : geo_json_by_source_) {
          ApplyGeoJson(source, data);
        }
        const int64_t gen = style_generation_.fetch_add(1) + 1;
        std::fprintf(stderr, "[maplibre_view] view %d: style loaded (%lld)\n",
                     id_, static_cast<long long>(gen));
        int expected = static_cast<int>(ViewState::kStarting);
        state_.compare_exchange_strong(expected,
                                       static_cast<int>(ViewState::kReady));
      } else if (type == MAPLIBRE_NATIVE_FFI_RUNTIME_EVENT_MAP_LOADING_FAILED ||
                 type == MAPLIBRE_NATIVE_FFI_RUNTIME_EVENT_MAP_RENDER_ERROR) {
        SetError((msg != nullptr) ? msg : "loading failed");
        std::fprintf(stderr, "[maplibre_view] view %d: %s\n", id_,
                     (msg != nullptr) ? msg : "loading failed");
        int expected = static_cast<int>(ViewState::kStarting);
        state_.compare_exchange_strong(expected,
                                       static_cast<int>(ViewState::kFailed));
      }
    }
  }

  void Run() {
    ctx_ = g_main_context_new();
    g_main_context_push_thread_default(ctx_);
    loop_ = g_main_loop_new(ctx_, FALSE);
    {
      std::scoped_lock const lock(ready_mutex_);
      ctx_ready_ = true;
    }
    ready_cv_.notify_all();
    Setup();
    g_main_loop_run(loop_);
    g_main_loop_unref(loop_);
    g_main_context_pop_thread_default(ctx_);
    // Let pending callbacks of released handles run out.
    while (g_main_context_iteration(ctx_, FALSE) != 0) {
    }
    g_main_context_unref(ctx_);
  }

  void Setup() {
    GError* err = nullptr;
    MaplibreNativeFfiRuntimeOptions* ropts =
        maplibre_native_ffi_runtime_options_new();
    runtime_ = maplibre_native_ffi_runtime_create(ropts, &err);
    g_object_unref(ropts);
    if (runtime_ == nullptr) {
      {
        Fail("runtime", err);
      }
      return;
    }
    MaplibreNativeFfiRuntimeEventHandler* handler =
        maplibre_native_ffi_runtime_event_handler_new();
    maplibre_native_ffi_runtime_event_handler_set_callback(
        handler,
        [](GPtrArray* events, gpointer self) {
          static_cast<MapView*>(self)->OnEvents(events);
        },
        this, nullptr);
    maplibre_native_ffi_runtime_set_event_handler_async(runtime_, handler,
                                                        nullptr, nullptr);
    maplibre_native_ffi_runtime_event_handler_free(handler);

    // MLV_AMBIENT_CACHE=<bytes>: limit of MapLibre's ambient cache (kept in
    // memory, no cache file; MapLibre's default is 50 MB). 0 turns it off.
    // NOLINTNEXTLINE(concurrency-mt-unsafe): read once, nothing sets it.
    if (const char* a = std::getenv("MLV_AMBIENT_CACHE")) {
      if (const auto bytes = ParseUnsigned(a)) {
        maplibre_native_ffi_runtime_set_maximum_ambient_cache_size_async(
            runtime_, *bytes, nullptr, nullptr);
        std::fprintf(stderr, "[maplibre_view] ambient cache limit %llu bytes\n",
                     static_cast<unsigned long long>(*bytes));
      } else {
        std::fprintf(stderr, "[maplibre_view] MLV_AMBIENT_CACHE=%s ignored\n",
                     a);
      }
    }

    // NOLINTNEXTLINE(concurrency-mt-unsafe): read once, nothing sets it.
    if (const char* f = std::getenv("MLV_FRAMELOG")) {
      frame_log_ = std::strcmp(f, "1") == 0;
    }

    MaplibreNativeFfiMapCreateOptions* mopts =
        maplibre_native_ffi_map_create_options_new();
    // MLV_TILE_CACHE=0: drop tiles once they leave the view (less memory,
    // more loading when panning back).
    // NOLINTNEXTLINE(concurrency-mt-unsafe): read once, nothing sets it.
    if (const char* t = std::getenv("MLV_TILE_CACHE")) {
      const auto on = ParseUnsigned(t);
      if (on && *on <= 1) {
        maplibre_native_ffi_map_create_options_set_tile_cache_enabled(
            mopts, *on != 0 ? TRUE : FALSE);
        std::fprintf(stderr, "[maplibre_view] tile cache %s\n",
                     *on != 0 ? "on" : "off");
      } else {
        std::fprintf(stderr, "[maplibre_view] MLV_TILE_CACHE=%s ignored\n", t);
      }
    }
    MaplibreNativeFfiLogicalExtent const ext{width_, height_, 1.0};
    maplibre_native_ffi_map_create_options_set_initial_extent(mopts, &ext);
    maplibre_native_ffi_map_create_options_set_map_mode(
        mopts, MAPLIBRE_NATIVE_FFI_MAP_MODE_CONTINUOUS);
    maplibre_native_ffi_map_create_options_set_event_mask(
        mopts,
        // A set of flags, as the C API takes it, not one enumerator.
        // NOLINTNEXTLINE(clang-analyzer-optin.core.EnumCastOutOfRange)
        static_cast<MaplibreNativeFfiRuntimeEventFlag>(
            MAPLIBRE_NATIVE_FFI_RUNTIME_EVENT_FLAG_MAP_STYLE_LOADED |
            MAPLIBRE_NATIVE_FFI_RUNTIME_EVENT_FLAG_MAP_LOADING_FAILED |
            MAPLIBRE_NATIVE_FFI_RUNTIME_EVENT_FLAG_MAP_RENDER_ERROR |
            MAPLIBRE_NATIVE_FFI_RUNTIME_EVENT_FLAG_MAP_CAMERA_DID_CHANGE |
            (frame_log_
                 ? (MAPLIBRE_NATIVE_FFI_RUNTIME_EVENT_FLAG_MAP_TILE_ACTION |
                    MAPLIBRE_NATIVE_FFI_RUNTIME_EVENT_FLAG_MAP_SOURCE_CHANGED)
                 : 0)));
    map_ = maplibre_native_ffi_runtime_create_map(runtime_, mopts, &err);
    g_object_unref(mopts);
    if (map_ == nullptr) {
      {
        Fail("map", err);
      }
      return;
    }

    if (mode_ == Mode::kEglImage) {
      if (!AttachEglTextures()) {
        if (state() != ViewState::kFailed) {
          Fail("EGLImage setup", nullptr);
        }
        return;
      }
      FinishSetup();
      return;
    }
    MaplibreNativeFfiExportedRingTarget* ring =
        maplibre_native_ffi_exported_ring_target_new();
    MaplibreNativeFfiLogicalSize const size{width_, height_};
    maplibre_native_ffi_exported_ring_target_set_logical_size(ring, &size);
    maplibre_native_ffi_exported_ring_target_set_texture_count(ring, kRingSize);
    maplibre_native_ffi_exported_ring_target_set_export_kinds(
        ring, MAPLIBRE_NATIVE_FFI_GPU_EXPORT_KIND_FLAG_DMA_BUF);
    const MaplibreNativeFfiDmaBufFormat formats[] = {
        {kFourccArgb8888, kModLinear}, {kFourccXrgb8888, kModLinear}};
    maplibre_native_ffi_exported_ring_target_set_dma_buf_formats(ring, formats,
                                                                 2);
    MaplibreNativeFfiRenderTarget* target =
        maplibre_native_ffi_render_target_new_exported_ring(ring);
    g_object_unref(ring);

    MakeWakes();
    Attach(target, nullptr, MAPLIBRE_NATIVE_FFI_RENDER_DRIVER_CORE_WORKER);
    maplibre_native_ffi_render_target_free(target);
    FinishSetup();
  }

  // Attaches @target (on @device, or one the map makes) with the wakes; the
  // map takes demands right away and runs them once the attach completes. A
  // failed attach of a borrowed ring on the caller's thread is retried on the
  // library's worker, which a build may require.
  void Attach(MaplibreNativeFfiRenderTarget* target,
              MaplibreNativeFfiGpuDevice* device,
              MaplibreNativeFfiRenderDriverKind driver) {
    MaplibreNativeFfiRenderAttachOptions* aopts =
        maplibre_native_ffi_render_attach_options_new();
    maplibre_native_ffi_render_attach_options_set_driver(aopts, driver);
    maplibre_native_ffi_render_attach_options_set_redraw_wake(aopts,
                                                              redraw_wake_);
    maplibre_native_ffi_render_attach_options_set_frame_wake(aopts,
                                                             frame_wake_);
    if (driver == MAPLIBRE_NATIVE_FFI_RENDER_DRIVER_CALLER_GRAPHICS_THREAD) {
      maplibre_native_ffi_render_attach_options_set_driver_work_wake(
          aopts, driver_wake_);
    }
    if (mode_ == Mode::kEglImage) {
      maplibre_native_ffi_render_attach_options_set_producer_sync_kinds(
          aopts, MAPLIBRE_NATIVE_FFI_GPU_SYNC_KIND_FLAG_CPU_COMPLETE);
    }
    attached_ = true;
    driver_ = driver;
    struct Ctx {
      MapView* v;
      MaplibreNativeFfiRenderTarget* target;
      MaplibreNativeFfiGpuDevice* device;
      MaplibreNativeFfiRenderDriverKind driver;
    };
    auto* c = new Ctx{
        this, maplibre_native_ffi_render_target_copy(target),
        (device != nullptr)
            // glib's g_object_ref macro uses std::remove_reference.
            // NOLINTNEXTLINE(modernize-type-traits)
            ? static_cast<MaplibreNativeFfiGpuDevice*>(g_object_ref(device))
            : nullptr,
        driver};
    maplibre_native_ffi_map_attach_target_async(
        map_, target, device, aopts,
        [](GObject* obj, GAsyncResult* res, gpointer data) {
          auto* c = static_cast<Ctx*>(data);
          MapView* v = c->v;
          GError* err = nullptr;
          if (maplibre_native_ffi_map_attach_target_finish(
                  MAPLIBRE_NATIVE_FFI_MAP(obj), res, &err) == 0) {
            const bool retry =
                c->driver ==
                    MAPLIBRE_NATIVE_FFI_RENDER_DRIVER_CALLER_GRAPHICS_THREAD &&
                !v->torn_down_.load();
            if (retry) {
              std::fprintf(stderr,
                           "[maplibre_view] view %d: attach on the caller's "
                           "thread failed (%s), trying the worker\n",
                           v->id_, (err != nullptr) ? err->message : "?");
              g_clear_error(&err);
              GError* aerr = nullptr;
              if (MaplibreNativeFfiRenderAbandonResult* r =
                      maplibre_native_ffi_map_abandon_target(v->map_, TRUE,
                                                             &aerr)) {
                g_object_unref(r);
              }
              g_clear_error(&aerr);
              v->Attach(c->target, c->device,
                        MAPLIBRE_NATIVE_FFI_RENDER_DRIVER_CORE_WORKER);
            } else {
              v->attached_ = false;
              v->Fail("attach target", err);
            }
          } else {
            std::fprintf(
                stderr, "[maplibre_view] view %d: attached (%s)\n", v->id_,
                c->driver == MAPLIBRE_NATIVE_FFI_RENDER_DRIVER_CORE_WORKER
                    ? "worker"
                    : "caller thread");
            v->Demand();
          }
          maplibre_native_ffi_render_target_free(c->target);
          if (c->device != nullptr) {
            g_object_unref(c->device);
          }
          delete c;
        },
        c);
    g_object_unref(aopts);
    ServiceDriver();
  }

  void FinishSetup() {
    if (!config_.style.empty()) {
      SetStyleUrl(config_.style);
    }
    Camera(config_.lat, config_.lon, config_.zoom, NAN, NAN, 0);
    std::fprintf(stderr, "[maplibre_view] view %d: %ux%u, %s, style %s\n", id_,
                 width_, height_, ModeName(mode_), config_.style.c_str());
  }

  void MakeWakes() {
    redraw_wake_ = maplibre_native_ffi_wake_new();
    maplibre_native_ffi_wake_set_callback(
        redraw_wake_,
        [](gpointer self) { static_cast<MapView*>(self)->OnRedraw(); }, this,
        nullptr);
    frame_wake_ = maplibre_native_ffi_wake_new();
    maplibre_native_ffi_wake_set_callback(
        frame_wake_,
        [](gpointer self) { static_cast<MapView*>(self)->OnFrame(); }, this,
        nullptr);
  }

  // Mode::kEglImage: own context in the shell's share group, a ring of GL
  // textures with an EGLImage each, MapLibre rendering into the textures on
  // this thread (CALLER_GRAPHICS_THREAD, serviced on driver_work_wake).
  bool AttachEglTextures() {
    auto create_image = reinterpret_cast<PFNEGLCREATEIMAGEKHRPROC>(
        eglGetProcAddress("eglCreateImageKHR"));
    if (create_image == nullptr) {
      std::fprintf(stderr, "[maplibre_view] view %d: no eglCreateImageKHR\n",
                   id_);
      return false;
    }
    EGLint version = 2;
    eglQueryContext(egl_.display, egl_.context, EGL_CONTEXT_CLIENT_VERSION,
                    &version);
    eglBindAPI(EGL_OPENGL_ES_API);
    // mln-rs shares objects only with an OpenGL ES 3 context; one in the
    // shell's (ES 2) share group is fine, the API is the same.
    const EGLint es3_attrs[] = {EGL_CONTEXT_CLIENT_VERSION, 3, EGL_NONE};
    own_ctx_ =
        eglCreateContext(egl_.display, egl_.config, egl_.context, es3_attrs);
    if (own_ctx_ == EGL_NO_CONTEXT && version < 3) {
      std::fprintf(stderr,
                   "[maplibre_view] view %d: no ES 3 context (%#x), ES %d\n",
                   id_, eglGetError(), version);
      const EGLint ctx_attrs[] = {EGL_CONTEXT_CLIENT_VERSION, version,
                                  EGL_NONE};
      own_ctx_ =
          eglCreateContext(egl_.display, egl_.config, egl_.context, ctx_attrs);
    }
    if (own_ctx_ == EGL_NO_CONTEXT) {
      std::fprintf(stderr, "[maplibre_view] view %d: eglCreateContext %#x\n",
                   id_, eglGetError());
      return false;
    }
    if (eglMakeCurrent(egl_.display, EGL_NO_SURFACE, EGL_NO_SURFACE,
                       own_ctx_) == 0u) {
      const EGLint pb_attrs[] = {EGL_WIDTH, 1, EGL_HEIGHT, 1, EGL_NONE};
      own_surface_ =
          eglCreatePbufferSurface(egl_.display, egl_.config, pb_attrs);
      if (own_surface_ == EGL_NO_SURFACE ||
          (eglMakeCurrent(egl_.display, own_surface_, own_surface_, own_ctx_) ==
           0u)) {
        std::fprintf(stderr, "[maplibre_view] view %d: eglMakeCurrent %#x\n",
                     id_, eglGetError());
        return false;
      }
    }
    if (!CreateRing(width_, height_, textures_, images_)) {
      return false;
    }
    eglMakeCurrent(egl_.display, EGL_NO_SURFACE, EGL_NO_SURFACE,
                   EGL_NO_CONTEXT);

    // An OpenGL device that wraps own_ctx_: the map makes a context of its
    // own in that share group and renders into our textures.
    MaplibreNativeFfiEglContextDescriptor* egl =
        maplibre_native_ffi_egl_context_descriptor_new();
    maplibre_native_ffi_egl_context_descriptor_set_display(egl, egl_.display);
    maplibre_native_ffi_egl_context_descriptor_set_config(egl, egl_.config);
    maplibre_native_ffi_egl_context_descriptor_set_share_context(egl, own_ctx_);
    MaplibreNativeFfiGpuDeviceDescriptor* ddesc =
        maplibre_native_ffi_gpu_device_descriptor_new_egl(egl);
    GError* err = nullptr;
    device_ = maplibre_native_ffi_gpu_device_wrap(ddesc, &err);
    maplibre_native_ffi_gpu_device_descriptor_free(ddesc);
    g_object_unref(egl);
    if (device_ == nullptr) {
      Fail("wrap EGL context", err);
      return false;
    }

    MakeWakes();
    driver_wake_ = maplibre_native_ffi_wake_new();
    maplibre_native_ffi_wake_set_callback(
        driver_wake_,
        [](gpointer self) { static_cast<MapView*>(self)->ServiceDriver(); },
        this, nullptr);
    MaplibreNativeFfiRenderTarget* target =
        BorrowedTarget(width_, height_, textures_);
    Attach(target, device_,
           MAPLIBRE_NATIVE_FFI_RENDER_DRIVER_CALLER_GRAPHICS_THREAD);
    maplibre_native_ffi_render_target_free(target);
    return true;
  }

  // A borrowed ring of @textures (w x h RGBA8, GL_TEXTURE_2D).
  static MaplibreNativeFfiRenderTarget* BorrowedTarget(uint32_t w, uint32_t h,
                                                       const GLuint* textures) {
    guint32 names[kRingSize];
    for (uint32_t i = 0; i < kRingSize; ++i) {
      names[i] = textures[i];
    }
    MaplibreNativeFfiOpenGlBorrowedTexturesTarget* t =
        maplibre_native_ffi_open_gl_borrowed_textures_target_new();
    MaplibreNativeFfiLogicalSize const size{w, h};
    maplibre_native_ffi_open_gl_borrowed_textures_target_set_logical_size(
        t, &size);
    maplibre_native_ffi_open_gl_borrowed_textures_target_set_physical_width(t,
                                                                            w);
    maplibre_native_ffi_open_gl_borrowed_textures_target_set_physical_height(t,
                                                                             h);
    maplibre_native_ffi_open_gl_borrowed_textures_target_set_textures(
        t, names, kRingSize);
    maplibre_native_ffi_open_gl_borrowed_textures_target_set_target(
        t, GL_TEXTURE_2D);
    MaplibreNativeFfiRenderTarget* target =
        maplibre_native_ffi_render_target_new_open_gl_borrowed_textures(t);
    g_object_unref(t);
    return target;
  }

  // Creates kRingSize w x h RGBA textures and an EGLImage for each, with
  // own_ctx_ current.
  bool CreateRing(uint32_t w, uint32_t h, GLuint* textures,
                  EGLImageKHR* images) {
    auto create_image = reinterpret_cast<PFNEGLCREATEIMAGEKHRPROC>(
        eglGetProcAddress("eglCreateImageKHR"));
    glGenTextures(kRingSize, textures);
    for (uint32_t i = 0; i < kRingSize; ++i) {
      glBindTexture(GL_TEXTURE_2D, textures[i]);
      glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, static_cast<GLsizei>(w),
                   static_cast<GLsizei>(h), 0, GL_RGBA, GL_UNSIGNED_BYTE,
                   nullptr);
      glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
      glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
      glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
      glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
      const EGLint img_attrs[] = {EGL_GL_TEXTURE_LEVEL_KHR, 0, EGL_NONE};
      images[i] = create_image(egl_.display, own_ctx_, EGL_GL_TEXTURE_2D_KHR,
                               // EGL_KHR_gl_texture_2D_image passes the
                               // texture name as the client buffer.
                               // NOLINTNEXTLINE(performance-no-int-to-ptr)
                               reinterpret_cast<EGLClientBuffer>(
                                   static_cast<uintptr_t>(textures[i])),
                               img_attrs);
      if (images[i] == EGL_NO_IMAGE_KHR) {
        std::fprintf(stderr, "[maplibre_view] view %d: eglCreateImageKHR %#x\n",
                     id_, eglGetError());
        return false;
      }
    }
    glBindTexture(GL_TEXTURE_2D, 0);
    glFinish();
    return true;
  }

  // Makes own_ctx_ current for a moment, keeping whatever MapLibre had.
  class OwnContext {
   public:
    explicit OwnContext(MapView* v)
        : v_(v),
          display_(eglGetCurrentDisplay()),
          ctx_(eglGetCurrentContext()),
          draw_(eglGetCurrentSurface(EGL_DRAW)),
          read_(eglGetCurrentSurface(EGL_READ)) {
      ok_ = eglMakeCurrent(v->egl_.display, v->own_surface_, v->own_surface_,
                           v->own_ctx_) == EGL_TRUE;
    }
    ~OwnContext() {
      if (ctx_ != EGL_NO_CONTEXT) {
        eglMakeCurrent(display_, draw_, read_, ctx_);
      } else {
        eglMakeCurrent(v_->egl_.display, EGL_NO_SURFACE, EGL_NO_SURFACE,
                       EGL_NO_CONTEXT);
      }
    }
    OwnContext(const OwnContext&) = delete;
    OwnContext& operator=(const OwnContext&) = delete;
    [[nodiscard]] bool ok() const { return ok_; }

   private:
    MapView* v_;
    EGLDisplay display_;
    EGLContext ctx_;
    EGLSurface draw_;
    EGLSurface read_;
    bool ok_ = false;
  };

  void DestroyRing(GLuint* textures, EGLImageKHR* images) const {
    auto destroy_image = reinterpret_cast<PFNEGLDESTROYIMAGEKHRPROC>(
        eglGetProcAddress("eglDestroyImageKHR"));
    for (uint32_t i = 0; i < kRingSize; ++i) {
      if (images[i] != EGL_NO_IMAGE_KHR && (destroy_image != nullptr)) {
        destroy_image(egl_.display, images[i]);
      }
      images[i] = EGL_NO_IMAGE_KHR;
    }
    glDeleteTextures(kRingSize, textures);
    for (uint32_t i = 0; i < kRingSize; ++i) {
      textures[i] = 0;
    }
  }

  // Mode::kEglImage resize: a new ring of the new size; the old one is freed
  // once frames after it have been submitted (the shell may still show it).
  void ResizeEglTextures(uint32_t w, uint32_t h) {
    Retired old;
    std::copy(std::begin(textures_), std::end(textures_),
              std::begin(old.textures));
    std::copy(std::begin(images_), std::end(images_), std::begin(old.images));
    {
      OwnContext const own(this);
      if (!own.ok() || !CreateRing(w, h, textures_, images_)) {
        std::fprintf(stderr, "[maplibre_view] view %d: resize: no new ring\n",
                     id_);
        return;
      }
    }
    // The map resizes to the new ring; the old textures stay until frames
    // after them went out (FreeRetired).
    MaplibreNativeFfiRenderTarget* target = BorrowedTarget(w, h, textures_);
    maplibre_native_ffi_map_set_target_async(map_, target, nullptr, nullptr);
    maplibre_native_ffi_render_target_free(target);
    width_ = w;
    height_ = h;
    old.free_after = stats_.submitted.load() + kMaxHeld + 1;
    retired_.push_back(old);
  }

  void FreeRetired(bool all) {
    if (retired_.empty()) {
      return;
    }
    const uint64_t submitted = stats_.submitted.load();
    OwnContext const own(this);
    if (!own.ok()) {
      return;
    }
    while (!retired_.empty() &&
           (all || submitted >= retired_.front().free_after)) {
      DestroyRing(retired_.front().textures, retired_.front().images);
      retired_.pop_front();
    }
  }

  void ReleaseHeld() {
    for (Held const& h : held_) {
      if (h.release_fd >= 0) {
        pollfd p{h.release_fd, POLLIN, 0};
        ::poll(&p, 1, 100);
        ::close(h.release_fd);
      }
      ReleaseFrame(h.frame);
    }
    held_.clear();
  }

  void ServiceDriver() {
    if (!attached_ || (map_ == nullptr) ||
        driver_ != MAPLIBRE_NATIVE_FFI_RENDER_DRIVER_CALLER_GRAPHICS_THREAD ||
        (parked_ && !torn_down_.load())) {
      return;
    }
    GError* err = nullptr;
    if ((maplibre_native_ffi_map_service_driver_work(map_, &err) == 0) &&
        (err != nullptr)) {
      // After a release the session refuses further work: that is the end.
      // Only the first error is logged.
      if (!torn_down_.load() && driver_errors_++ == 0) {
        LogError(id_, "service driver work", err);
      } else {
        g_error_free(err);
      }
    }
  }

  void SubmitImage(MaplibreNativeFfiAcquiredFrame* frame) {
    if (view_ == nullptr) {  // parked
      ReleaseFrame(frame);
      return;
    }
    GError* err = nullptr;
    MaplibreNativeFfiAcquiredFrameInfo* info =
        maplibre_native_ffi_acquired_frame_get_info(frame, &err);
    if (info == nullptr) {
      LogError(id_, "frame info", err);
      ReleaseFrame(frame);
      return;
    }
    const uint32_t slot = info->slot;
    const uint32_t w = info->width;
    const uint32_t h = info->height;
    maplibre_native_ffi_acquired_frame_info_free(info);
    if (slot >= kRingSize) {
      ReleaseFrame(frame);
      return;
    }
    IhsImage img{};
    img.struct_size = sizeof(img);
    img.egl_image = images_[slot];
    img.width = w;
    img.height = h;
    img.buffer_id = slot;
    IhsLayer layer{};
    layer.struct_size = sizeof(layer);
    layer.frame = nullptr;
    layer.acquire_fence_fd = -1;
    layer.layer_id = 1;
    layer.transform = transform_;
    layer.opaque = 1;
    layer.image = &img;
    int release = -1;
    if (!format_logged_) {
      format_logged_ = true;
      std::fprintf(stderr,
                   "[maplibre_view] view %d: EGLImage frame %ux%u slot %u\n",
                   id_, w, h, slot);
    }
    const int rc =
        ihs_pv_submit_layers(view_, &layer, 1, ++sent_seq_, &release);
    if (rc != IHS_PV_OK) {
      if (stats_.submit_errors.fetch_add(1) == 0) {
        std::fprintf(stderr,
                     "[maplibre_view] view %d: submit_layers failed %d\n", id_,
                     rc);
      }
      if (release >= 0) {
        ::close(release);
      }
      ReleaseFrame(frame);
      return;
    }
    stats_.submitted.fetch_add(1);
    NoteFrame();
    Hold(frame, release);
  }

  void MarkMoving() {
    if (frame_log_) {
      fl_moving_until_ =
          std::chrono::steady_clock::now() + std::chrono::milliseconds(1500);
    }
  }

  void NoteFrame() {
    if (!frame_log_) {
      return;
    }
    const auto now = std::chrono::steady_clock::now();
    const auto gap = std::chrono::duration_cast<std::chrono::microseconds>(
                         now - fl_last_frame_)
                         .count();
    if (now < fl_moving_until_) {
      ++fl_moving_frames_;
      if (fl_moving_frames_ > 1) {
        fl_max_gap_us_ = std::max(fl_max_gap_us_, static_cast<int64_t>(gap));
      }
    } else {
      fl_moving_frames_ = 0;
    }
    fl_last_frame_ = now;
    ++fl_frames_;
    FlushFrameLog(now);
  }

  void FlushFrameLog(std::chrono::steady_clock::time_point now) {
    if (now - fl_window_ < std::chrono::seconds(1)) {
      return;
    }
    const uint64_t presented = stats_.presented.load();
    if (fl_frames_ > 0 || fl_tiles_ > 0) {
      std::fprintf(
          stderr,
          "[maplibre_view] t %.1f view %d frames %llu presented %llu "
          "max_gap_ms %.1f tiles %llu sources %llu\n",
          std::chrono::duration<double>(now.time_since_epoch()).count(), id_,
          static_cast<unsigned long long>(fl_frames_),
          static_cast<unsigned long long>(presented - fl_presented_base_),
          static_cast<double>(fl_max_gap_us_) / 1000.0,
          static_cast<unsigned long long>(fl_tiles_),
          static_cast<unsigned long long>(fl_sources_));
    }
    fl_window_ = now;
    fl_presented_base_ = presented;
    fl_frames_ = 0;
    fl_max_gap_us_ = 0;
    fl_tiles_ = 0;
    fl_sources_ = 0;
  }

  // True while too many submitted frames wait for the display; then the
  // redraw waits for OnPresented (or the timeout).
  [[nodiscard]] bool AheadOfDisplay() const {
    return max_unpresented_ > 0 && presented_seen_.load() &&
           sent_seq_ >= presented_seq_.load() + max_unpresented_;
  }

  void OnRedraw() {
    if (!attached_ || suspended_.load() || torn_down_.load()) {
      return;
    }
    if (AheadOfDisplay()) {
      waiting_present_.store(true);
      // presented may have come in between: then nobody posts for us.
      if (AheadOfDisplay() || !waiting_present_.exchange(false)) {
        ArmPresentTimeout();
        return;
      }
    }
    const uint64_t now = NowNs();
    const uint64_t since_ms = (now - last_demand_ns_) / 1000000;
    if (since_ms < static_cast<uint64_t>(kMinFrameMs)) {
      if (pacing_source_ == nullptr) {
        pacing_source_ =
            g_timeout_source_new(static_cast<guint>(kMinFrameMs - since_ms));
        g_source_set_callback(
            pacing_source_,
            [](gpointer self) -> gboolean {
              auto* v = static_cast<MapView*>(self);
              g_source_unref(v->pacing_source_);
              v->pacing_source_ = nullptr;
              v->Demand();
              return G_SOURCE_REMOVE;
            },
            this, nullptr);
        g_source_attach(pacing_source_, ctx_);
      }
      return;
    }
    Demand();
  }

  void ArmKeepTimeout(std::function<void(MapView*)> on_expired) {
    CancelKeepTimeout();
    on_expired_ = std::move(on_expired);
    keep_timeout_ =
        g_timeout_source_new(static_cast<guint>(std::max(1L, config_.keep_ms)));
    g_source_set_callback(
        keep_timeout_,
        [](gpointer self) -> gboolean {
          auto* v = static_cast<MapView*>(self);
          g_source_unref(v->keep_timeout_);
          v->keep_timeout_ = nullptr;
          auto fn = std::move(v->on_expired_);
          v->on_expired_ = nullptr;
          if (fn) {
            fn(v);
          }
          return G_SOURCE_REMOVE;
        },
        this, nullptr);
    g_source_attach(keep_timeout_, ctx_);
  }

  void CancelKeepTimeout() {
    if (keep_timeout_ != nullptr) {
      g_source_destroy(keep_timeout_);
      g_source_unref(keep_timeout_);
      keep_timeout_ = nullptr;
    }
    on_expired_ = nullptr;
  }

 public:
  // On the view's thread: ends the loop; the object is deleted elsewhere.
  void TeardownNow() { Teardown(); }

 private:
  void ArmPresentTimeout() {
    if (present_timeout_ != nullptr) {
      return;
    }
    present_timeout_ = g_timeout_source_new(kPresentTimeoutMs);
    g_source_set_callback(
        present_timeout_,
        [](gpointer self) -> gboolean {
          auto* v = static_cast<MapView*>(self);
          g_source_unref(v->present_timeout_);
          v->present_timeout_ = nullptr;
          if (v->waiting_present_.exchange(false) && !v->suspended_.load()) {
            v->Demand();
          }
          return G_SOURCE_REMOVE;
        },
        this, nullptr);
    g_source_attach(present_timeout_, ctx_);
  }

  void Demand() {
    if (!attached_ || torn_down_.load()) {
      return;
    }
    if (present_timeout_ != nullptr) {
      g_source_destroy(present_timeout_);
      g_source_unref(present_timeout_);
      present_timeout_ = nullptr;
    }
    last_demand_ns_ = NowNs();
    // No flags: an empty set, as the C API takes it.
    MaplibreNativeFfiFrameDemand const demand{
        // NOLINTNEXTLINE(clang-analyzer-optin.core.EnumCastOutOfRange)
        static_cast<MaplibreNativeFfiFrameDemandFlag>(0), ++token_};
    GError* err = nullptr;
    if (maplibre_native_ffi_map_demand_frame(map_, &demand, &err) == 0) {
      LogError(id_, "demand", err);
      return;
    }
    stats_.demanded.fetch_add(1);
  }

  void OnFrame() {
    if (!attached_ || parked_) {
      return;  // picked up again on Adopt
    }
    GError* err = nullptr;
    if (GPtrArray* results =
            maplibre_native_ffi_map_drain_frame_results(map_, &err)) {
      g_ptr_array_unref(results);
    } else if (err != nullptr) {
      g_error_free(err);
      err = nullptr;
    }
    MaplibreNativeFfiAcquiredFrame* frame =
        maplibre_native_ffi_map_acquire_frame(map_, &err);
    if (frame == nullptr) {
      if (err != nullptr) {
        LogError(id_, "acquire", err);
      }
      return;
    }
    if (mode_ == Mode::kEglImage) {
      SubmitImage(frame);
    } else {
      Submit(frame);
    }
  }

  void Submit(MaplibreNativeFfiAcquiredFrame* frame) {
    if (view_ == nullptr) {  // parked
      ReleaseFrame(frame);
      return;
    }
    GError* err = nullptr;
    MaplibreNativeFfiAcquiredFrameInfo* info =
        maplibre_native_ffi_acquired_frame_get_info(frame, &err);
    MaplibreNativeFfiAcquiredFrameTexture* tex =
        (info != nullptr)
            ? maplibre_native_ffi_acquired_frame_get_texture(
                  frame,
                  MAPLIBRE_NATIVE_FFI_ACQUIRED_FRAME_TEXTURE_KIND_DMA_BUF, &err)
            : nullptr;
    if (tex == nullptr) {
      LogError(id_, "get dma-buf", err);
      if (info != nullptr) {
        maplibre_native_ffi_acquired_frame_info_free(info);
      }
      ReleaseFrame(frame);
      return;
    }
    // buf and its planes are borrowed from tex (transfer none).
    MaplibreNativeFfiDmaBufFrame const* buf =
        maplibre_native_ffi_acquired_frame_texture_get_dma_buf(tex);
    GPtrArray const* planes = maplibre_native_ffi_dma_buf_frame_get_planes(buf);
    IhsFrame f{};
    f.struct_size = sizeof(f);
    f.format.fourcc = maplibre_native_ffi_dma_buf_frame_get_fourcc(buf);
    f.format.modifier = maplibre_native_ffi_dma_buf_frame_get_modifier(buf);
    f.width = info->width;
    f.height = info->height;
    f.buffer_id = info->slot;
    maplibre_native_ffi_acquired_frame_info_free(info);
    f.plane_count =
        (planes != nullptr) ? std::min<uint32_t>(planes->len, 4) : 0;
    bool ok = f.plane_count > 0;
    for (uint32_t i = 0; i < f.plane_count; ++i) {
      auto* p = static_cast<MaplibreNativeFfiDmaBufPlane*>(
          g_ptr_array_index(planes, i));
      // The session owns the fds; ihs_pv_submit consumes what it gets.
      f.plane_fd[i] = ::dup(p->fd);
      f.plane_offset[i] = p->offset;
      f.plane_stride[i] = p->stride;
      ok = ok && f.plane_fd[i] >= 0;
    }
    maplibre_native_ffi_acquired_frame_texture_free(tex);
    if (!ok) {
      for (uint32_t i = 0; i < f.plane_count; ++i) {
        if (f.plane_fd[i] >= 0) {
          ::close(f.plane_fd[i]);
        }
      }
      ReleaseFrame(frame);
      return;
    }
    if (!format_logged_) {
      format_logged_ = true;
      std::fprintf(stderr,
                   "[maplibre_view] view %d: frame %ux%u fourcc %#x mod %#llx "
                   "planes %u stride %u\n",
                   id_, f.width, f.height, f.format.fourcc,
                   static_cast<unsigned long long>(f.format.modifier),
                   f.plane_count, f.plane_stride[0]);
    }
    int release = -1;
    int rc;
    if (ihs_pv_submit_layers != nullptr) {
      // As ihs_pv_submit, but with a sequence number for presented.
      IhsLayer layer{};
      layer.struct_size = sizeof(layer);
      layer.frame = &f;
      layer.acquire_fence_fd = -1;
      layer.layer_id = 0;
      layer.opaque = 1;
      rc = ihs_pv_submit_layers(view_, &layer, 1, ++sent_seq_, &release);
    } else {
      rc = ihs_pv_submit(view_, &f, -1, &release);
    }
    if (rc != IHS_PV_OK) {
      if (stats_.submit_errors.fetch_add(1) == 0) {
        std::fprintf(stderr, "[maplibre_view] view %d: submit failed %d\n", id_,
                     rc);
      }
      if (release >= 0) {
        ::close(release);
      }
      ReleaseFrame(frame);
      return;
    }
    stats_.submitted.fetch_add(1);
    NoteFrame();
    Hold(frame, release);
  }

  void Hold(MaplibreNativeFfiAcquiredFrame* frame, int release) {
    held_.push_back({frame, release});
    while (held_.size() > kMaxHeld) {
      Held const h = held_.front();
      held_.pop_front();
      if (h.release_fd >= 0) {
        pollfd p{h.release_fd, POLLIN, 0};
        ::poll(&p, 1, 50);
        ::close(h.release_fd);
      }
      ReleaseFrame(h.frame);
    }
    FreeRetired(false);
  }

  static void ReleaseFrame(MaplibreNativeFfiAcquiredFrame* frame) {
    MaplibreNativeFfiGpuSync const sync{
        MAPLIBRE_NATIVE_FFI_GPU_SYNC_CPU_COMPLETE, 0, 0};
    GError* err = nullptr;
    if ((maplibre_native_ffi_acquired_frame_release(frame, &sync, &err) == 0) &&
        (err != nullptr)) {
      g_error_free(err);
    }
    g_object_unref(frame);
  }

  // Ends everything in order, as maplibre-native-ffi wants it: session
  // released (driver work keeps being serviced), then the map, then the
  // runtime, each finished on this thread's loop; then the GL objects and
  // the loop. A 3 s guard drops what is left if a release never finishes.
  void Teardown() {
    if (torn_down_.exchange(true)) {
      return;
    }
    CancelKeepTimeout();
    DisposeRecognizer();
    for (GSource** src : {&pacing_source_, &present_timeout_}) {
      if ((*src) != nullptr) {
        g_source_destroy(*src);
        g_source_unref(*src);
        *src = nullptr;
      }
    }
    ReleaseHeld();
    view_ = nullptr;
    GSource* guard = g_timeout_source_new(3000);
    g_source_set_callback(
        guard,
        [](gpointer self) -> gboolean {
          auto* v = static_cast<MapView*>(self);
          std::fprintf(stderr, "[maplibre_view] view %d: teardown timed out\n",
                       v->id_);
          v->FinishTeardown();
          return G_SOURCE_REMOVE;
        },
        this, nullptr);
    g_source_attach(guard, ctx_);
    teardown_guard_ = guard;
    ReleaseSession();
  }

  void ReleaseSession() {
    if (!attached_ || (map_ == nullptr)) {
      {
        ReleaseMap();
      }
      return;
    }
    maplibre_native_ffi_map_detach_target_async(
        map_,
        [](GObject* obj, GAsyncResult* res, gpointer self) {
          auto* v = static_cast<MapView*>(self);
          GError* err = nullptr;
          if (maplibre_native_ffi_map_detach_target_finish(
                  MAPLIBRE_NATIVE_FFI_MAP(obj), res, &err) == FALSE) {
            LogError(v->id_, "detach target", err);
          }
          v->attached_ = false;
          v->ReleaseMap();
        },
        this);
    ServiceDriver();
  }

  void ReleaseMap() {
    if (map_ == nullptr) {
      {
        ReleaseRuntime();
      }
      return;
    }
    maplibre_native_ffi_map_release_async(
        map_,
        [](GObject* obj, GAsyncResult* res, gpointer self) {
          auto* v = static_cast<MapView*>(self);
          GError* err = nullptr;
          if (maplibre_native_ffi_map_release_finish(
                  MAPLIBRE_NATIVE_FFI_MAP(obj), res, &err) == FALSE) {
            LogError(v->id_, "release map", err);
          }
          if (v->map_ != nullptr) {
            g_object_unref(v->map_);
            v->map_ = nullptr;
          }
          v->ReleaseRuntime();
        },
        this);
  }

  void ReleaseRuntime() {
    if (runtime_ == nullptr) {
      {
        FinishTeardown();
      }
      return;
    }
    maplibre_native_ffi_runtime_release_async(
        runtime_,
        [](GObject* obj, GAsyncResult* res, gpointer self) {
          auto* v = static_cast<MapView*>(self);
          GError* err = nullptr;
          if (maplibre_native_ffi_runtime_release_finish(
                  MAPLIBRE_NATIVE_FFI_RUNTIME(obj), res, &err) == FALSE) {
            LogError(v->id_, "release runtime", err);
          }
          if (v->runtime_ != nullptr) {
            g_object_unref(v->runtime_);
            v->runtime_ = nullptr;
          }
          v->FinishTeardown();
        },
        this);
  }

  void FinishTeardown() {
    if (finished_) {
      return;
    }
    finished_ = true;
    if (teardown_guard_ != nullptr) {
      g_source_destroy(teardown_guard_);
      g_source_unref(teardown_guard_);
      teardown_guard_ = nullptr;
    }
    // Whatever a timed-out release left: dispose in the background.
    attached_ = false;
    if (map_ != nullptr) {
      g_object_unref(map_);
      map_ = nullptr;
    }
    if (runtime_ != nullptr) {
      g_object_unref(runtime_);
      runtime_ = nullptr;
    }
    if (device_ != nullptr) {
      g_object_unref(device_);
      device_ = nullptr;
    }
    for (MaplibreNativeFfiWake** w :
         {&redraw_wake_, &frame_wake_, &driver_wake_}) {
      if ((*w) != nullptr) {
        maplibre_native_ffi_wake_free(*w);
        *w = nullptr;
      }
    }
    if (own_ctx_ != EGL_NO_CONTEXT) {
      if (eglMakeCurrent(egl_.display, own_surface_, own_surface_, own_ctx_) !=
          0u) {
        DestroyRing(textures_, images_);
        FreeRetired(true);
        eglMakeCurrent(egl_.display, EGL_NO_SURFACE, EGL_NO_SURFACE,
                       EGL_NO_CONTEXT);
      }
      if (own_surface_ != EGL_NO_SURFACE) {
        eglDestroySurface(egl_.display, own_surface_);
      }
      eglDestroyContext(egl_.display, own_ctx_);
      own_ctx_ = EGL_NO_CONTEXT;
    }
    g_main_loop_quit(loop_);
  }

  struct Held {
    MaplibreNativeFfiAcquiredFrame* frame;
    int release_fd;
  };

  // A texture ring replaced by a resize, freed once frames after it went out.
  struct Retired {
    GLuint textures[kRingSize] = {};
    EGLImageKHR images[kRingSize] = {EGL_NO_IMAGE_KHR, EGL_NO_IMAGE_KHR,
                                     EGL_NO_IMAGE_KHR, EGL_NO_IMAGE_KHR};
    uint64_t free_after = 0;
  };

  int32_t id_;
  IhsPlatformView* view_;
  uint32_t width_;
  uint32_t height_;
  Config config_;
  const Mode mode_;
  const EglShare egl_;
  EGLContext own_ctx_ = EGL_NO_CONTEXT;
  EGLSurface own_surface_ = EGL_NO_SURFACE;
  GLuint textures_[kRingSize] = {};
  EGLImageKHR images_[kRingSize] = {EGL_NO_IMAGE_KHR, EGL_NO_IMAGE_KHR,
                                    EGL_NO_IMAGE_KHR, EGL_NO_IMAGE_KHR};
  MaplibreNativeFfiWake* driver_wake_ = nullptr;
  uint32_t transform_ = 0;
  int driver_errors_ = 0;
  std::thread thread_;
  std::mutex ready_mutex_;
  std::condition_variable ready_cv_;
  bool ctx_ready_ = false;
  GMainContext* ctx_ = nullptr;
  GMainLoop* loop_ = nullptr;
  MaplibreNativeFfiRuntime* runtime_ = nullptr;
  MaplibreNativeFfiMap* map_ = nullptr;
  MaplibreNativeFfiGpuDevice* device_ = nullptr;  // Mode::kEglImage
  bool attached_ = false;
  MaplibreNativeFfiRenderDriverKind driver_ =
      MAPLIBRE_NATIVE_FFI_RENDER_DRIVER_CORE_WORKER;
  MaplibreNativeFfiWake* redraw_wake_ = nullptr;
  MaplibreNativeFfiWake* frame_wake_ = nullptr;
  GSource* pacing_source_ = nullptr;
  uint64_t last_demand_ns_ = 0;
  uint64_t token_ = 0;
  std::deque<Held> held_;
  std::deque<Retired> retired_;
  uint64_t max_unpresented_ = kMaxUnpresented;
  uint64_t sent_seq_ = 0;  // view thread
  std::atomic<uint64_t> presented_seq_{0};
  std::atomic<bool> presented_seen_{false};
  std::atomic<bool> waiting_present_{false};
  GSource* present_timeout_ = nullptr;
  GSource* keep_timeout_ = nullptr;
  std::function<void(MapView*)> on_expired_;
  std::atomic<bool> torn_down_{false};
  bool finished_ = false;
  bool parked_ = false;  // view thread
  bool style_loaded_ = false;
  std::mutex camera_mutex_;
  std::array<double, 5> camera_{};
  bool has_camera_ = false;
  std::array<double, 4> padding_{};  // the map's padding; view thread
  // MapLibre's gesture recognizer, created on the first pointer; view thread.
  MaplibreNativeFfiGestureRecognizer* recognizer_ = nullptr;
  GSource* gesture_tick_ = nullptr;
  static constexpr double kGestureFrameMs = 16;
  std::map<std::string, StyleImage> images_by_name_;
  std::map<std::string, std::string> geo_json_by_source_;
  GSource* teardown_guard_ = nullptr;
  std::atomic<int> state_{static_cast<int>(ViewState::kStarting)};
  std::atomic<int64_t> style_generation_{0};
  std::mutex error_mutex_;
  std::string error_;
  std::atomic<bool> suspended_{false};
  bool format_logged_ = false;
  Stats stats_;

  // MLV_FRAMELOG=1: once a second, frames submitted/presented, the longest
  // gap between two frames and MapLibre's tile and source events (to see
  // where a glide stalls). View thread only.
  bool frame_log_ = false;
  std::chrono::steady_clock::time_point fl_window_;
  std::chrono::steady_clock::time_point fl_last_frame_;
  uint64_t fl_frames_ = 0;
  uint64_t fl_presented_base_ = 0;
  int64_t fl_max_gap_us_ = 0;
  uint64_t fl_tiles_ = 0;
  uint64_t fl_sources_ = 0;
  // Gaps count only while a gesture or its glide moves the map (until 1.5 s
  // after release); pauses with nothing to draw are no stalls.
  std::chrono::steady_clock::time_point fl_moving_until_;
  uint64_t fl_moving_frames_ = 0;
};

std::mutex g_views_mutex;
std::map<int32_t, MapView*> g_views;
// Maps whose view went away, by Config::key, until a new view takes them or
// keep_ms runs out.
std::map<std::string, MapView*> g_parked;

// Ends a map that is not attached to a view: its thread tears down, another
// thread joins and deletes it (never the platform thread waiting on it).
void Retire(MapView* v, bool on_own_thread) {
  if (on_own_thread) {
    v->TeardownNow();
  } else {
    v->Post([v] { v->TeardownNow(); });
  }
  std::thread([v] { delete v; }).detach();
}

void OnKeepExpired(MapView* v) {
  bool mine = false;
  {
    std::scoped_lock const lock(g_views_mutex);
    const auto it = g_parked.find(v->config().key);
    if (it != g_parked.end() && it->second == v) {
      g_parked.erase(it);
      mine = true;
    }
  }
  if (!mine) {
    return;  // taken over in the meantime
  }
  std::fprintf(stderr, "[maplibre_view] parked map '%s' released\n",
               v->config().key.c_str());
  Retire(v, /*on_own_thread=*/true);
}

template <typename Fn>
int WithView(int32_t id, Fn&& fn) {
  std::scoped_lock const lock(g_views_mutex);
  const auto it = g_views.find(id);
  if (it == g_views.end()) {
    return -1;
  }
  fn(it->second);
  return 0;
}

void OnDispose(void* user_data) {
  auto* v = static_cast<MapView*>(user_data);
  const std::string key = v->config().key;
  const bool park = !key.empty() && v->config().keep_ms > 0 &&
                    v->state() != ViewState::kFailed;
  MapView* replaced = nullptr;
  {
    std::scoped_lock const lock(g_views_mutex);
    g_views.erase(v->id());
    if (park) {
      const auto it = g_parked.find(key);
      if (it != g_parked.end()) {
        replaced = it->second;
      }
      g_parked[key] = v;
    }
  }
  if (replaced != nullptr) {
    Retire(replaced, /*on_own_thread=*/false);
  }
  if (park) {
    v->Park(&OnKeepExpired);  // returns once the old view is no longer used
    std::fprintf(stderr,
                 "[maplibre_view] view %d: map parked as '%s' for %ld ms\n",
                 v->id(), key.c_str(), v->config().keep_ms);
    return;
  }
  delete v;  // Stop() joins the thread
}

void OnSuspended(void* user_data, uint8_t suspended) {
  static_cast<MapView*>(user_data)->SetSuspended(suspended != 0);
}

void OnPresented(void* user_data, uint64_t seq, uint64_t /*unused*/,
                 uint32_t /*unused*/, uint64_t /*unused*/,
                 uint32_t /*unused*/) {
  static_cast<MapView*>(user_data)->OnPresented(seq);
}

void OnResize(void* user_data, double width, double height) {
  auto* v = static_cast<MapView*>(user_data);
  const auto w = static_cast<uint32_t>(std::lround(std::max(1.0, width)));
  const auto h = static_cast<uint32_t>(std::lround(std::max(1.0, height)));
  v->Post([v, w, h] { v->Resize(w, h); });
}

int Factory(const IhsPvCreateInfo* info, void* /*factory_user_data*/,
            IhsPlatformView* view, IhsPvCallbacks* out_callbacks,
            void** out_user_data) {
  IhsEglContext egl{};
  egl.struct_size = sizeof(egl);
  if (ihs_pv_egl_context(&egl) != IHS_PV_OK) {
    std::fprintf(stderr, "[maplibre_view] need an EGL backend\n");
    return IHS_PV_ERR_UNSUPPORTED;
  }
  IhsPvCapabilities caps{};
  caps.struct_size = sizeof(caps);
  ihs_pv_query_capabilities(&caps);
  Backend backend;
  backend.has_gbm = egl.gbm_device != nullptr;
  backend.samples_egl_images =
      (caps.kinds & IHS_PV_KIND_TEXTURE_EGL_IMAGE) != 0;
  backend.has_submit_layers = ihs_pv_submit_layers != nullptr;
  const std::optional<Mode> chosen = ChooseMode(
      backend, std::getenv("MLV_MODE"));  // NOLINT(concurrency-mt-unsafe)
  std::fprintf(stderr, "[maplibre_view] backend %s kinds %#x gbm %s -> %s\n",
               (caps.backend_key != nullptr) ? caps.backend_key : "?",
               caps.kinds, backend.has_gbm ? "yes" : "no",
               chosen ? ModeName(*chosen) : "unsupported");
  if (!chosen) {
    return IHS_PV_ERR_UNSUPPORTED;
  }
  const Mode mode = *chosen;
  static const IhsFormatModifier kFormats[] = {
      {kFourccArgb8888, 0, kModLinear}, {kFourccXrgb8888, 0, kModLinear}};
  IhsPvRequirements req{};
  req.struct_size = sizeof(req);
  req.kinds = IHS_PV_KIND_TEXTURE_DMABUF_IMPORT | IHS_PV_KIND_DRM_PLANE;
  req.formats = kFormats;
  req.format_count = 2;
  req.needs_alpha = 0;
  req.sync = IHS_PV_SYNC_IMPLICIT;
  req.z_order = IHS_PV_Z_INLINE;
  IhsPvGrant grant{};
  grant.struct_size = sizeof(grant);
  const int rc = ihs_pv_negotiate(view, &req, &grant);
  std::fprintf(stderr,
               "[maplibre_view] view %d %.0fx%.0f: negotiate %d kind %u "
               "fourcc %#x\n",
               info->id, info->width, info->height, rc, grant.granted_kind,
               grant.format.fourcc);
  if (rc != IHS_PV_OK || grant.granted_kind == IHS_PV_KIND_SOFTWARE_SHM) {
    return IHS_PV_ERR_UNSUPPORTED;
  }
  const auto w = static_cast<uint32_t>(info->width > 1 ? info->width : 1024);
  const auto h = static_cast<uint32_t>(info->height > 1 ? info->height : 600);
  EglShare const share{static_cast<EGLDisplay>(egl.egl_display),
                       static_cast<EGLConfig>(egl.egl_config),
                       static_cast<EGLContext>(egl.egl_context)};
  Config config = ParseConfig(info->params, info->params_size);
  if (const char* style =
          std::getenv("MLV_STYLE")) {  // NOLINT(concurrency-mt-unsafe)
    config.style = style;
  }
  out_callbacks->struct_size = sizeof(*out_callbacks);
  out_callbacks->dispose = &OnDispose;
  out_callbacks->set_suspended = &OnSuspended;
  out_callbacks->presented = &OnPresented;
  out_callbacks->resize = &OnResize;
  if (!config.key.empty()) {
    MapView* parked = nullptr;
    {
      std::scoped_lock const lock(g_views_mutex);
      const auto it = g_parked.find(config.key);
      if (it != g_parked.end() && it->second->mode() == mode) {
        parked = it->second;
        g_parked.erase(it);
      }
    }
    if (parked != nullptr) {
      parked->Adopt(info->id, view, w, h, config);
      *out_user_data = parked;
      std::scoped_lock const lock(g_views_mutex);
      g_views[info->id] = parked;
      return IHS_PV_OK;
    }
  }
  auto* v = new MapView(info->id, view, w, h, std::move(config), mode, share);
  // GL textures have their origin at the bottom left: show them flipped
  // vertically (IHS_TRANSFORM_FLIPPED_180). MLV_TRANSFORM overrides it.
  if (mode == Mode::kEglImage) {
    v->SetTransform(IHS_TRANSFORM_FLIPPED_180);
  }
  if (const char* t =
          std::getenv("MLV_TRANSFORM")) {  // NOLINT(concurrency-mt-unsafe)
    char* end = nullptr;
    const unsigned long transform = std::strtoul(t, &end, 10);
    if (end != t && *end == '\0') {
      v->SetTransform(static_cast<uint32_t>(transform));
    } else {
      std::fprintf(stderr, "[maplibre_view] MLV_TRANSFORM=%s ignored\n", t);
    }
  }
  // MLV_PACE=<n>: frames that may wait for the display; 0 demands on
  // MapLibre's redraws only (~60/s cap).
  if (const char* pace =
          std::getenv("MLV_PACE")) {  // NOLINT(concurrency-mt-unsafe)
    v->SetMaxUnpresented(std::strtoull(pace, nullptr, 10));
  }
  *out_user_data = v;
  {
    std::scoped_lock const lock(g_views_mutex);
    g_views[info->id] = v;
  }
  v->Start();
  return IHS_PV_OK;
}

}  // namespace
}  // namespace mlv

extern "C" {

// Registers the view type, on the platform thread (posted if needed).
__attribute__((visibility("default"))) int mlv_register() {
  auto do_register = [](void*) {
    const int rc =
        ihs_pv_register_factory(mlv::kViewType, &mlv::Factory, nullptr);
    std::fprintf(stderr, "[maplibre_view] register %s: %d\n", mlv::kViewType,
                 rc);
  };
  if (ihs_pv_is_platform_thread != nullptr &&
      ihs_pv_post_platform_task != nullptr &&
      ihs_pv_is_platform_thread() == 0) {
    return ihs_pv_post_platform_task(do_register, nullptr);
  }
  do_register(nullptr);
  return IHS_PV_OK;
}

// Camera: zoom < 0, bearing/pitch NaN = keep. duration_ms 0 = jump.
__attribute__((visibility("default"))) int mlv_camera(int32_t id, double lat,
                                                      double lon, double zoom,
                                                      double bearing,
                                                      double pitch,
                                                      double duration_ms) {
  return mlv::WithView(id, [=](mlv::MapView* v) {
    v->Post([=] { v->Camera(lat, lon, zoom, bearing, pitch, duration_ms); });
  });
}

// Camera with padding (top, left, bottom, right in view pixels): the center
// is placed in the middle of what the padding leaves, e.g. a car low on the
// screen.
__attribute__((visibility("default"))) int mlv_camera_padded(
    int32_t id, double lat, double lon, double zoom, double bearing,
    double pitch, double duration_ms, double top, double left, double bottom,
    double right) {
  return mlv::WithView(id, [=](mlv::MapView* v) {
    v->Post([=] {
      const double padding[4] = {top, left, bottom, right};
      v->Camera(lat, lon, zoom, bearing, pitch, duration_ms, padding);
    });
  });
}

// Replaces the style with @json (sources may use mbtiles:// and file:// URLs).
__attribute__((visibility("default"))) int mlv_set_style_json(
    int32_t id, const char* json) {
  if (json == nullptr) {
    return -1;
  }
  std::string copy(json);
  return mlv::WithView(id, [&](mlv::MapView* v) {
    v->Post([v, copy = std::move(copy)] { v->SetStyleJson(copy); });
  });
}

// Sets the data of the style's GeoJSON source @source (a FeatureCollection or
// any GeoJSON text).
__attribute__((visibility("default"))) int mlv_set_geojson(int32_t id,
                                                           const char* source,
                                                           const char* data) {
  if (source == nullptr || data == nullptr) {
    return -1;
  }
  std::string src(source);
  std::string text(data);
  return mlv::WithView(id, [&](mlv::MapView* v) {
    v->Post([v, src = std::move(src), text = std::move(text)] {
      v->SetGeoJson(src, text);
    });
  });
}

// Last camera MapLibre reported after a change: out[0] lat, out[1] lon,
// out[2] zoom, out[3] bearing (degrees, clockwise), out[4] pitch. 1 if
// there is none yet, -1 if the view does not exist.
__attribute__((visibility("default"))) int mlv_get_camera(int32_t id,
                                                          double* out) {
  if (out == nullptr) {
    return -1;
  }
  int rc = -1;
  mlv::WithView(id, [&](mlv::MapView* v) { rc = v->camera(out) ? 0 : 1; });
  return rc;
}

// Adds or replaces style image @name: @width x @height premultiplied RGBA8
// pixels (stride width*4), drawn at @pixel_ratio. Kept and set again after
// each style load, so it can be sent before the style is there.
__attribute__((visibility("default"))) int mlv_set_style_image(
    int32_t id, const char* name, const uint8_t* rgba, uint32_t width,
    uint32_t height, float pixel_ratio) {
  if (name == nullptr || rgba == nullptr || width == 0 || height == 0) {
    return -1;
  }
  mlv::MapView::StyleImage im;
  im.width = width;
  im.height = height;
  im.pixel_ratio = pixel_ratio > 0 ? pixel_ratio : 1;
  im.pixels.assign(reinterpret_cast<const char*>(rgba),
                   static_cast<size_t>(width) * height * 4);
  std::string key(name);
  return mlv::WithView(id, [&](mlv::MapView* v) {
    v->Post([v, key = std::move(key), im = std::move(im)]() mutable {
      v->SetStyleImage(key, std::move(im));
    });
  });
}

// Gesture: phase 1 begin, 2 update, 3 end; pan (dx, dy) in view pixels,
// scale (1 = none) around (ax, ay).
__attribute__((visibility("default"))) int mlv_gesture(int32_t id,
                                                       int32_t phase, double dx,
                                                       double dy, double scale,
                                                       double ax, double ay) {
  return mlv::WithView(id, [=](mlv::MapView* v) {
    v->Post([=] { v->Gesture(phase, dx, dy, scale, ax, ay); });
  });
}

// Gesture end with the content's velocity at release (@vx, @vy in logical
// pixels per second): the pan glides out. Same as mlv_gesture with phase 3
// when both are 0.
__attribute__((visibility("default"))) int mlv_gesture_end(int32_t id,
                                                           double vx,
                                                           double vy) {
  return mlv::WithView(
      id, [=](mlv::MapView* v) { v->Post([=] { v->GestureEnd(vx, vy); }); });
}

// Since 0.3.0: raw pointer input for MapLibre's gesture recognizer, which then
// moves the camera itself (pan, pinch, glide, double tap). @phase 0 down,
// 1 move, 2 up, 3 cancel; @pointer identifies a finger or the mouse for its
// whole press; (@x, @y) in logical pixels of the view; @touch 1 for a touch
// screen, 0 for a mouse. A host that sends pointers sends no mlv_gesture
// deltas for the same input.
__attribute__((visibility("default"))) int mlv_pointer(int32_t id,
                                                       int32_t phase,
                                                       uint32_t pointer,
                                                       double x, double y,
                                                       int32_t touch) {
  return mlv::WithView(id, [=](mlv::MapView* v) {
    v->Post([=] { v->Pointer(phase, pointer, x, y, touch != 0); });
  });
}

// Counters: out[0] demanded, out[1] submitted, out[2] presented,
// out[3] submit errors. -1 if the view does not exist.
__attribute__((visibility("default"))) int mlv_stats(int32_t id,
                                                     uint64_t* out) {
  return mlv::WithView(id, [=](mlv::MapView* v) {
    out[0] = v->stats().demanded.load();
    out[1] = v->stats().submitted.load();
    out[2] = v->stats().presented.load();
    out[3] = v->stats().submit_errors.load();
  });
}

// State: 0 starting, 1 style loaded, 2 failed; -1 if the view does not
// exist. The last error message (also after a later, non-fatal one) goes to
// @buf, NUL-terminated and cut to @buf_len.
__attribute__((visibility("default"))) int mlv_state(int32_t id, char* buf,
                                                     int32_t buf_len) {
  int state = -1;
  mlv::WithView(id, [&](mlv::MapView* v) {
    state = static_cast<int>(v->state());
    if (buf != nullptr && buf_len > 0) {
      const std::string err = v->error();
      const size_t n = std::min(err.size(), static_cast<size_t>(buf_len - 1));
      std::memcpy(buf, err.data(), n);
      buf[n] = '\0';
    }
  });
  return state;
}

// Since 0.3.0: how often the style has loaded, to @out. Counts up after every
// style load, the first one included, once the kept style images and GeoJSON
// data were set again; a host that adds more after a style change waits for
// it to change. -1 if the view does not exist.
__attribute__((visibility("default"))) int mlv_style_generation(int32_t id,
                                                                int64_t* out) {
  if (out == nullptr) {
    return -1;
  }
  return mlv::WithView(id,
                       [=](mlv::MapView* v) { *out = v->style_generation(); });
}

}  // extern "C"

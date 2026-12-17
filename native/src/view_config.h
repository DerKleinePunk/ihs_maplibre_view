// Pure helpers of the platform view, free of ivi-homescreen, EGL and MapLibre,
// so the native tests can run anywhere.

#pragma once

#include <algorithm>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <optional>
#include <string>

namespace mlv {

// How finished frames reach the shell.
enum class Mode {
  // MapLibre renders into GL textures in a context shared with the shell;
  // each frame is handed over as an EGLImage layer (ihs_pv_submit_layers).
  // Needs a shell that samples image layers (IHS_PV_KIND_TEXTURE_EGL_IMAGE).
  kEglImage,
  // MapLibre renders into a ring of dma-bufs it allocates itself; each frame
  // goes to ihs_pv_submit. Needs a gbm device (drm-kms-egl).
  kDmaBuf,
};

struct Backend {
  bool has_gbm = false;             // IhsEglContext::gbm_device != NULL
  bool samples_egl_images = false;  // IHS_PV_KIND_TEXTURE_EGL_IMAGE offered
  bool has_submit_layers = false;   // ihs_pv_submit_layers resolved
};

// Picks the output path: EGLImage where the shell can show it (the default,
// it also works without gbm, e.g. under WSLg), else dma-buf with a gbm
// device. @force ("egl" or "dmabuf", from MLV_MODE) only selects among the
// paths the backend supports. std::nullopt: no path, the view is
// unsupported here.
inline std::optional<Mode> ChooseMode(const Backend& b, const char* force) {
  const bool egl = b.samples_egl_images && b.has_submit_layers;
  const bool dmabuf = b.has_gbm;
  const std::string f = (force != nullptr) ? force : "";
  if (f == "dmabuf") {
    return dmabuf ? std::optional<Mode>(Mode::kDmaBuf) : std::nullopt;
  }
  if (f == "egl") {
    return egl ? std::optional<Mode>(Mode::kEglImage) : std::nullopt;
  }
  if (egl) {
    return Mode::kEglImage;
  }
  if (dmabuf) {
    return Mode::kDmaBuf;
  }
  return std::nullopt;
}

inline const char* ModeName(Mode m) {
  return m == Mode::kEglImage ? "EGLImage" : "dma-buf";
}

struct Config {
  std::string style;  // style URL, e.g. file:///home/pi/styles/nav.json
  double lat = 0;
  double lon = 0;
  double zoom = 1;
  // Non-empty: on dispose the map is parked under this key for keep_ms and a
  // later view with the same key takes it over (style, tiles, camera kept).
  std::string key;
  long keep_ms = 300000;
  // Touch gestures (MapLibre's gesture recognizer). Two fingers that move
  // together pan the map; false: they only zoom.
  bool pinch_pan = true;
  // A pinch zooms around the point between the fingers; true: around the
  // camera's center (with padding, where the camera's focus places it).
  bool zoom_at_center = false;
};

// creationParams: UTF-8 text, one key=value per line (style, lat, lon,
// zoom, key, keep_ms, pinch_pan=0|1, zoom_anchor=focal|center). Unknown keys,
// unknown values and lines without '=' are ignored.
inline Config ParseConfig(const uint8_t* data, size_t size) {
  Config c;
  const std::string text(reinterpret_cast<const char*>(data),
                         data != nullptr ? size : 0);
  size_t pos = 0;
  while (pos < text.size()) {
    size_t end = text.find('\n', pos);
    if (end == std::string::npos) {
      end = text.size();
    }
    std::string line = text.substr(pos, end - pos);
    pos = end + 1;
    if (!line.empty() && line.back() == '\r') {
      line.pop_back();
    }
    const size_t eq = line.find('=');
    if (eq == std::string::npos) {
      continue;
    }
    const std::string k = line.substr(0, eq);
    const std::string v = line.substr(eq + 1);
    if (k == "style") {
      c.style = v;
    } else if (k == "lat") {
      c.lat = std::strtod(v.c_str(), nullptr);
    } else if (k == "lon") {
      c.lon = std::strtod(v.c_str(), nullptr);
    } else if (k == "zoom") {
      c.zoom = std::strtod(v.c_str(), nullptr);
    } else if (k == "key") {
      c.key = v;
    } else if (k == "keep_ms") {
      c.keep_ms = std::max(0L, std::strtol(v.c_str(), nullptr, 10));
    } else if (k == "pinch_pan") {
      if (v == "0" || v == "1") {
        c.pinch_pan = v == "1";
      }
    } else if (k == "zoom_anchor") {
      if (v == "focal" || v == "center") {
        c.zoom_at_center = v == "center";
      }
    }
  }
  return c;
}

// A whole unsigned decimal number from an environment variable (e.g.
// MLV_AMBIENT_CACHE); nullopt for null, empty, signs, spaces or trailing text.
inline std::optional<uint64_t> ParseUnsigned(const char* text) {
  if (text == nullptr || *text < '0' || *text > '9') {
    return std::nullopt;
  }
  char* end = nullptr;
  errno = 0;
  const unsigned long long v = std::strtoull(text, &end, 10);
  if (errno != 0 || end == text || *end != '\0') {
    return std::nullopt;
  }
  return static_cast<uint64_t>(v);
}

}  // namespace mlv

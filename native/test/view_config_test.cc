// Tests for view_config.h (no device, no shell needed).

#include "view_config.h"

#include <cmath>
#include <cstdio>
#include <cstring>
#include <memory>
#include <random>

namespace {

int g_failures = 0;

void Check(bool ok, const char* what) {
  if (!ok) {
    std::fprintf(stderr, "FAIL: %s\n", what);
    ++g_failures;
  }
}

mlv::Backend B(bool gbm, bool egl_images, bool submit_layers) {
  mlv::Backend b;
  b.has_gbm = gbm;
  b.samples_egl_images = egl_images;
  b.has_submit_layers = submit_layers;
  return b;
}

void TestChooseMode() {
  using mlv::ChooseMode;
  using mlv::Mode;
  // drm-kms-egl on the Pi: both paths, EGLImage is the default.
  Check(ChooseMode(B(true, true, true), nullptr) == Mode::kEglImage,
        "pi default");
  Check(ChooseMode(B(true, true, true), "dmabuf") == Mode::kDmaBuf,
        "pi forced dmabuf");
  Check(ChooseMode(B(true, true, true), "egl") == Mode::kEglImage,
        "pi forced egl");
  // wayland-egl under WSLg: no gbm, image layers only.
  Check(ChooseMode(B(false, true, true), nullptr) == Mode::kEglImage,
        "wsl default");
  Check(!ChooseMode(B(false, true, true), "dmabuf"),
        "wsl forced dmabuf unsupported");
  // Older shell without image layers or without ihs_pv_submit_layers.
  Check(ChooseMode(B(true, false, true), nullptr) == Mode::kDmaBuf,
        "old shell dmabuf");
  Check(ChooseMode(B(true, true, false), nullptr) == Mode::kDmaBuf,
        "no submit_layers");
  Check(!ChooseMode(B(true, false, false), "egl"), "forced egl unsupported");
  // Nothing at all: the view is unsupported, Dart falls back to flutter_map.
  Check(!ChooseMode(B(false, false, false), nullptr), "nothing");
  Check(!ChooseMode(B(false, true, false), nullptr),
        "image layers without submit_layers");
  // Unknown values of MLV_MODE behave like no value.
  Check(ChooseMode(B(true, true, true), "vulkan") == Mode::kEglImage,
        "unknown force");
  Check(std::strcmp(mlv::ModeName(Mode::kDmaBuf), "dma-buf") == 0, "name");
}

void TestParseConfig() {
  const char text[] =
      "style=file:///home/pi/nav.json\nlat=50.1109\r\nlon=8.6821\n"
      "zoom=14\nunknown=1\nno equals sign\n";
  const auto c = mlv::ParseConfig(reinterpret_cast<const uint8_t*>(text),
                                  std::strlen(text));
  Check(c.style == "file:///home/pi/nav.json", "style");
  Check(std::fabs(c.lat - 50.1109) < 1e-9, "lat with CRLF");
  Check(std::fabs(c.lon - 8.6821) < 1e-9, "lon");
  Check(c.zoom == 14, "zoom");

  const auto empty = mlv::ParseConfig(nullptr, 5);
  Check(empty.style.empty() && empty.zoom == 1, "null params");

  const char last[] = "zoom=3";  // no trailing newline
  Check(mlv::ParseConfig(reinterpret_cast<const uint8_t*>(last), 6).zoom == 3,
        "last line");
  Check(mlv::ParseConfig(reinterpret_cast<const uint8_t*>("style="), 6)
            .style.empty(),
        "empty value");
}

// Random creation params in buffers of exactly their size: under
// AddressSanitizer (-DMLV_SANITIZE=ON) any read past the end fails the run.
void TestParseConfigRandom() {
  static const char kAlphabet[] =
      "style=lat=lon=zoom=key=keep_ms=\n\r\n=-.0123456789e+nanif";
  // Fixed seed on purpose: the same inputs every run, so a failure repeats.
  // NOLINTNEXTLINE(cert-msc32-c,cert-msc51-cpp,bugprone-random-generator-seed)
  std::mt19937 rng(20261202);
  std::uniform_int_distribution<size_t> len(0, 96);
  std::uniform_int_distribution<size_t> pick(0, sizeof(kAlphabet) - 1);
  std::uniform_int_distribution<int> raw(0, 255);
  bool keep_ok = true;
  for (int i = 0; i < 20000; ++i) {
    const size_t n = len(rng);
    const auto buf = std::make_unique<uint8_t[]>(n);
    for (size_t j = 0; j < n; ++j) {
      // Mostly the parser's own characters, sometimes any byte (also 0).
      buf[j] = (i % 4 == 0) ? static_cast<uint8_t>(raw(rng))
                            : static_cast<uint8_t>(kAlphabet[pick(rng)]);
    }
    const auto c = mlv::ParseConfig(buf.get(), n);
    keep_ok = keep_ok && c.keep_ms >= 0;
  }
  Check(keep_ok, "random params: keep_ms never negative");
  // A size without data must not be read.
  Check(mlv::ParseConfig(nullptr, 64).style.empty(), "null data, size 64");
}

void TestParseUnsigned() {
  using mlv::ParseUnsigned;
  Check(ParseUnsigned("0") == 0u, "zero");
  Check(ParseUnsigned("52428800") == 52428800u, "50 MB");
  Check(ParseUnsigned("18446744073709551615") == UINT64_MAX, "max");
  Check(!ParseUnsigned("18446744073709551616"), "overflow");
  Check(!ParseUnsigned(nullptr), "null");
  Check(!ParseUnsigned(""), "empty");
  Check(!ParseUnsigned("-1"), "negative");
  Check(!ParseUnsigned("+1"), "plus");
  Check(!ParseUnsigned(" 1"), "space");
  Check(!ParseUnsigned("1 "), "trailing space");
  Check(!ParseUnsigned("50MB"), "unit");
}

}  // namespace

int main() {
  TestChooseMode();
  TestParseConfig();
  TestParseConfigRandom();
  TestParseUnsigned();
  {
    const char* text = "key=nav\nkeep_ms=5000\n";
    const auto c = mlv::ParseConfig(reinterpret_cast<const uint8_t*>(text),
                                    std::strlen(text));
    Check(c.key == "nav" && c.keep_ms == 5000, "key and keep_ms");
    const char* neg = "keep_ms=-3";
    Check(mlv::ParseConfig(reinterpret_cast<const uint8_t*>(neg),
                           std::strlen(neg))
                  .keep_ms == 0,
          "negative keep_ms");
    Check(mlv::ParseConfig(nullptr, 0).key.empty(), "no key by default");
  }
  {
    auto parse = [](const char* text) {
      return mlv::ParseConfig(reinterpret_cast<const uint8_t*>(text),
                              std::strlen(text));
    };
    const auto d = mlv::ParseConfig(nullptr, 0);
    Check(d.pinch_pan && !d.zoom_at_center,
          "gestures: two fingers pan, zoom at the fingers by default");
    const auto c = parse("pinch_pan=0\nzoom_anchor=center\n");
    Check(!c.pinch_pan && c.zoom_at_center, "pinch_pan=0, zoom_anchor=center");
    const auto f = parse("pinch_pan=1\nzoom_anchor=focal\n");
    Check(f.pinch_pan && !f.zoom_at_center, "pinch_pan=1, zoom_anchor=focal");
    const auto bad = parse("pinch_pan=no\nzoom_anchor=middle\n");
    Check(bad.pinch_pan && !bad.zoom_at_center,
          "unknown gesture values keep the defaults");
  }
  if (g_failures == 0) {
    std::printf("view_config_test: ok\n");
  }
  return g_failures == 0 ? 0 : 1;
}

cmake_minimum_required(VERSION 3.16)
project(ihs_maplibre_view CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
add_compile_options(-Wall -Wextra)

# AddressSanitizer and UndefinedBehaviorSanitizer for the native tests (CI):
#   cmake -S native -B build/asan -DMLV_SANITIZE=ON
option(MLV_SANITIZE "Build with -fsanitize=address,undefined" OFF)
if (MLV_SANITIZE)
  add_compile_options(-fsanitize=address,undefined -fno-omit-frame-pointer
                      -fno-sanitize-recover=all -g)
  add_link_options(-fsanitize=address,undefined)
endif ()

# Device-free helpers (view_config.h), tested on the development machine and
# on the Pi.
include(CTest)
if (BUILD_TESTING)
  add_executable(view_config_test test/view_config_test.cc)
  target_include_directories(view_config_test PRIVATE src)
  add_test(NAME view_config_test COMMAND view_config_test)
endif ()

# Platform view plugin for ivi-homescreen, built against a shell build
# directory like video_grabber and ivi-homescreen's test/integration/pv_bench:
#   cmake -S native -B build -G Ninja -DCMAKE_BUILD_TYPE=Release \
#     -DIHS_BUILD_DIR=<shell-build> -DIHS_SOURCE_DIR=<ivi-homescreen> \
#     [-DMLN_DIR=<maplibre packages>] [-DCMAKE_TOOLCHAIN_FILE=<emb-toolchain>]
# MLN_DIR defaults to third_party/maplibre/<arch> (tools/fetch_maplibre.sh).
if (IHS_BUILD_DIR)
  if (NOT IHS_SOURCE_DIR)
    message(FATAL_ERROR "IHS_SOURCE_DIR (ivi-homescreen) is missing")
  endif ()
  set(_ihs_shared_so "${IHS_BUILD_DIR}/shell/lib/libihs_shared.so")
  if (NOT EXISTS "${_ihs_shared_so}")
    message(FATAL_ERROR "no libihs_shared.so in ${IHS_BUILD_DIR}")
  endif ()
  if (NOT MLN_DIR)
    if (CMAKE_SYSTEM_PROCESSOR MATCHES "aarch64|arm64")
      set(_mln_arch arm64)
    else ()
      set(_mln_arch x64)
    endif ()
    set(MLN_DIR "${CMAKE_CURRENT_SOURCE_DIR}/../third_party/maplibre-mln-rs/${_mln_arch}")
  endif ()
  set(_mln_lib "${MLN_DIR}/lib/libmaplibre-native-ffi-gobject-0.so.0")
  if (NOT EXISTS "${_mln_lib}")
    message(FATAL_ERROR "no MapLibre in ${MLN_DIR}: run tools/fetch_maplibre.sh")
  endif ()
  # pkg-config knows nothing about the cross build (hint from pv_bench).
  if (CMAKE_CROSSCOMPILING AND CMAKE_SYSROOT)
    file(GLOB _pc_dirs
         "${CMAKE_SYSROOT}/usr/lib/*/pkgconfig"
         "${CMAKE_SYSROOT}/usr/lib/pkgconfig"
         "${CMAKE_SYSROOT}/usr/share/pkgconfig")
    string(REPLACE ";" ":" _pc_path "${_pc_dirs}")
    set(ENV{PKG_CONFIG_SYSROOT_DIR} "${CMAKE_SYSROOT}")
    set(ENV{PKG_CONFIG_LIBDIR} "${_pc_path}")
  endif ()
  find_package(PkgConfig REQUIRED)
  pkg_check_modules(GLIB REQUIRED IMPORTED_TARGET glib-2.0 gobject-2.0 gio-2.0)
  pkg_check_modules(GL REQUIRED IMPORTED_TARGET egl glesv2)
  find_package(Threads REQUIRED)

  add_library(maplibre_view SHARED src/maplibre_view.cc)
  set_target_properties(maplibre_view PROPERTIES CXX_VISIBILITY_PRESET hidden
                        BUILD_RPATH "$ORIGIN" INSTALL_RPATH "$ORIGIN")
  target_include_directories(maplibre_view PRIVATE
                             src
                             ${IHS_SOURCE_DIR}/shared/include
                             ${IHS_BUILD_DIR}/shared/include
                             ${MLN_DIR}/include/maplibre-native-ffi-gobject-0)
  target_link_libraries(maplibre_view PRIVATE ${_ihs_shared_so} ${_mln_lib}
                        PkgConfig::GLIB PkgConfig::GL Threads::Threads)
  install(TARGETS maplibre_view LIBRARY DESTINATION lib)
  install(FILES ${MLN_DIR}/lib/libmaplibre-native-ffi-gobject-0.so.0
                ${MLN_DIR}/lib/libmaplibre-native-c.so
          DESTINATION lib)
endif ()

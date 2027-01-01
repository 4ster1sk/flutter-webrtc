cmake_minimum_required(VERSION 3.10)
set(PROJECT_NAME "flutter_webrtc")
project(${PROJECT_NAME} LANGUAGES CXX)

if (CMAKE_VERSION VERSION_GREATER_EQUAL "3.24.0")
  cmake_policy(SET CMP0135 NEW)
endif()

# Add the libwebrtc dependency
include("${CMAKE_CURRENT_SOURCE_DIR}/../third_party/CMakeLists.txt")

set(PLUGIN_NAME "${PROJECT_NAME}_plugin")
set (CMAKE_EXPORT_COMPILE_COMMANDS ON )
set(CMAKE_CXX_STANDARD 17)

add_definitions(-DRTC_DESKTOP_DEVICE)

# The encoded relay needs the patched libwebrtc API (receiver encoded-frame
# observer, encoded video frame, passthrough encoder). The patched libwebrtc
# release is only published for linux x64 (see libwebrtc_version.ini), so the
# option defaults to ON only on that arch; other archs compile the relay as a
# stub. third_party/CMakeLists.txt is included above and
# libwebrtc_resolve_paths() sets LIBWEBRTC_ARCH in this directory scope
# (include() does not open a new scope).
if(LIBWEBRTC_ARCH STREQUAL "x64")
  set(_flutter_webrtc_relay_default ON)
else()
  set(_flutter_webrtc_relay_default OFF)
endif()
option(FLUTTER_WEBRTC_ENCODED_RELAY
  "Enable the encoded relay (requires the patched libwebrtc, linux x64 only)"
  ${_flutter_webrtc_relay_default})
if(FLUTTER_WEBRTC_ENCODED_RELAY AND NOT LIBWEBRTC_ARCH STREQUAL "x64")
  message(FATAL_ERROR
    "flutter_webrtc: the encoded relay requires the patched libwebrtc, "
    "which is only built for linux x64")
endif()

# The process-global passthrough toggle
# (libwebrtc::SetEncodedRelayPassthroughEnabled) was added to the wrapper after
# the first encoded-relay artifact. Probe for its header so older artifacts
# still build; without it the method is compiled as a no-op.
set(FLUTTER_WEBRTC_HAS_PASSTHROUGH_TOGGLE OFF)
if(FLUTTER_WEBRTC_ENCODED_RELAY AND
   EXISTS "${LIBWEBRTC_DIR}/include/rtc_encoded_relay_control.h")
  set(FLUTTER_WEBRTC_HAS_PASSTHROUGH_TOGGLE ON)
endif()

add_library(${PLUGIN_NAME} SHARED
  "../common/cpp/src/flutter_data_channel.cc"
  "../common/cpp/src/flutter_data_packet_cryptor.cc"
  "../common/cpp/src/flutter_encoded_relay.cc"
  "../common/cpp/src/flutter_frame_cryptor.cc"
  "../common/cpp/src/flutter_media_stream.cc"
  "../common/cpp/src/flutter_utf8_sanitize.cc"
  "../common/cpp/src/flutter_peerconnection.cc"
  "../common/cpp/src/flutter_frame_capturer.cc"
  "../common/cpp/src/flutter_video_renderer.cc"
  "../common/cpp/src/flutter_screen_capture.cc"
  "../common/cpp/src/flutter_webrtc.cc"
  "../common/cpp/src/flutter_webrtc_base.cc"
  "../common/cpp/src/flutter_common.cc"
  "../common/cpp/src/miniaudio_rnnoise_capturer.cc"
  "../common/cpp/src/remote_audio_rnnoise_engine.cc"
  "loopback_capturer_factory.cc"
  "pulse_loopback_capturer.cc"
  "flutter_webrtc_plugin.cc"
  "flutter/core_implementations.cc"
  "flutter/standard_codec.cc"
  "flutter/plugin_registrar.cc"
  "task_runner_linux.cc"
)

include_directories(
  "${CMAKE_CURRENT_SOURCE_DIR}"
  "${CMAKE_CURRENT_SOURCE_DIR}/flutter/include"
  "${CMAKE_CURRENT_SOURCE_DIR}/../common/cpp/include"
  "${LIBWEBRTC_DIR}/include"
  "${CMAKE_CURRENT_SOURCE_DIR}/../third_party/svpng"
)

apply_standard_settings(${PLUGIN_NAME})
set_target_properties(${PLUGIN_NAME} PROPERTIES
  CXX_VISIBILITY_PRESET hidden)
target_compile_definitions(${PLUGIN_NAME} PRIVATE FLUTTER_PLUGIN_IMPL)
if(FLUTTER_WEBRTC_ENCODED_RELAY)
  target_compile_definitions(${PLUGIN_NAME} PRIVATE FLUTTER_WEBRTC_ENCODED_RELAY)
  if(FLUTTER_WEBRTC_HAS_PASSTHROUGH_TOGGLE)
    target_compile_definitions(${PLUGIN_NAME} PRIVATE
      FLUTTER_WEBRTC_HAS_PASSTHROUGH_TOGGLE)
  else()
    message(STATUS
      "flutter_webrtc: libwebrtc lacks rtc_encoded_relay_control.h; "
      "encodedRelaySetPassthroughEnabled will be a no-op until the "
      "libwebrtc-wrapper artifact is updated")
  endif()
endif()
target_include_directories(${PLUGIN_NAME} INTERFACE
  "${CMAKE_CURRENT_SOURCE_DIR}"
  "${CMAKE_CURRENT_SOURCE_DIR}/../common/cpp/include"
  "${LIBWEBRTC_DIR}/include"
)
target_link_libraries(${PLUGIN_NAME} PRIVATE flutter)
target_link_libraries(${PLUGIN_NAME} PRIVATE PkgConfig::GTK)

# GCC 14+ (and notably GCC 16) tightened transitive header inclusion, so the
# bundled libwebrtc headers (e.g. ${LIBWEBRTC_DIR}/include/rtc_types.h)
# now fail to compile because they use fixed-width integer types such as
# uint32_t without including <cstdint>. Force-include <cstdint> for every
# translation unit of this target so those headers build under strict
# toolchains, instead of editing the downloaded third-party headers in place.
if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
  target_compile_options(${PLUGIN_NAME} PRIVATE -include cstdint)
endif()

# ---------------------------------------------------------------------------
# System-audio (loopback) capture: PulseAudio async API (self-process exclusion).
# Guarded so a host without libpulse dev headers still builds the plugin; in
# that case pulse_loopback_capturer.cc compiles to nothing and the factory
# returns nullptr (getDisplayMedia audio degrades to no track), matching the
# previous Linux stub behaviour rather than breaking the whole plugin build.
# PipeWire ships a PulseAudio compat layer, so libpulse covers both stacks.
# On Manjaro/.41 the dev headers come from the base `libpulse` package.
# ---------------------------------------------------------------------------
find_package(PkgConfig)
if(PkgConfig_FOUND)
  pkg_check_modules(PULSE IMPORTED_TARGET libpulse)
endif()
if(TARGET PkgConfig::PULSE)
  message(STATUS "flutter_webrtc: libpulse found -- enabling Linux system-audio loopback capture.")
  target_compile_definitions(${PLUGIN_NAME} PRIVATE HAVE_LIBPULSE)
  target_link_libraries(${PLUGIN_NAME} PRIVATE PkgConfig::PULSE)
else()
  message(WARNING "flutter_webrtc: libpulse NOT found -- Linux system-audio loopback capture disabled (getDisplayMedia({audio:true}) yields no audio track). Install the libpulse dev package to enable it.")
endif()

# Optional Rust nnnoiseless RNNoise + miniaudio microphone capture (independent of libpulse).
get_filename_component(MV_PLUGIN_REAL_DIR "${CMAKE_CURRENT_SOURCE_DIR}" REALPATH)
get_filename_component(MV_RNNOISE_ROOT "${MV_PLUGIN_REAL_DIR}/../common/rust/rnnoise_bridge" ABSOLUTE)
if(EXISTS "${MV_RNNOISE_ROOT}/Cargo.toml")
  find_program(MV_CARGO_EXECUTABLE cargo HINTS "$ENV{HOME}/.cargo/bin")
  if(MV_CARGO_EXECUTABLE)
    set(MV_MINIAUDIO_VERSION "0.11.26")
    set(MV_MINIAUDIO_SHA256 "6b376c7fbb1352ba1e0e432ab66069b335ea9405e45cb6c30b97ef0f3c9c3e0e")
    set(MV_MINIAUDIO_DIR "${CMAKE_CURRENT_BINARY_DIR}/miniaudio")
    set(MV_MINIAUDIO_HEADER "${MV_MINIAUDIO_DIR}/miniaudio.h")
    set(MV_MINIAUDIO_READY FALSE)
    if(EXISTS "${MV_MINIAUDIO_HEADER}")
      file(SHA256 "${MV_MINIAUDIO_HEADER}" MV_EXISTING_SHA256)
      if(MV_EXISTING_SHA256 STREQUAL "${MV_MINIAUDIO_SHA256}")
        set(MV_MINIAUDIO_READY TRUE)
      else()
        file(REMOVE "${MV_MINIAUDIO_HEADER}")
      endif()
    endif()
    if(NOT MV_MINIAUDIO_READY)
      file(MAKE_DIRECTORY "${MV_MINIAUDIO_DIR}")
      file(DOWNLOAD
        "https://raw.githubusercontent.com/mackron/miniaudio/${MV_MINIAUDIO_VERSION}/miniaudio.h"
        "${MV_MINIAUDIO_HEADER}"
        EXPECTED_HASH SHA256=${MV_MINIAUDIO_SHA256}
        TLS_VERIFY ON
        STATUS MV_MA_STATUS
      )
      list(GET MV_MA_STATUS 0 MV_MA_CODE)
      if(MV_MA_CODE EQUAL 0)
        set(MV_MINIAUDIO_READY TRUE)
      else()
        file(REMOVE "${MV_MINIAUDIO_HEADER}")
        list(GET MV_MA_STATUS 1 MV_MA_ERR)
        message(WARNING "flutter_webrtc: failed to download miniaudio.h (${MV_MA_ERR}) -- mv_rnnoise disabled.")
      endif()
    endif()
    if(MV_MINIAUDIO_READY)
      set(MV_RNNOISE_TARGET_DIR "${CMAKE_CURRENT_BINARY_DIR}/mv_rnnoise_target")
      set(MV_RNNOISE_LIB "${MV_RNNOISE_TARGET_DIR}/release/libmv_rnnoise.a")
      add_custom_command(
        OUTPUT "${MV_RNNOISE_LIB}"
        COMMAND "${MV_CARGO_EXECUTABLE}" build --release --locked --manifest-path "${MV_RNNOISE_ROOT}/Cargo.toml" --target-dir "${MV_RNNOISE_TARGET_DIR}"
        DEPENDS "${MV_RNNOISE_ROOT}/Cargo.toml" "${MV_RNNOISE_ROOT}/Cargo.lock" "${MV_RNNOISE_ROOT}/src/lib.rs"
        COMMENT "Building mv_rnnoise (nnnoiseless) static library"
        VERBATIM
      )
      add_custom_target(mv_rnnoise_build DEPENDS "${MV_RNNOISE_LIB}")
      add_dependencies(${PLUGIN_NAME} mv_rnnoise_build)
      target_compile_definitions(${PLUGIN_NAME} PRIVATE HAVE_MV_RNNOISE)
      target_include_directories(${PLUGIN_NAME} PRIVATE "${MV_RNNOISE_ROOT}/include" "${MV_MINIAUDIO_DIR}")
      target_link_libraries(${PLUGIN_NAME} PRIVATE "${MV_RNNOISE_LIB}" dl pthread m)
      message(STATUS "flutter_webrtc: mv_rnnoise + miniaudio enabled (${MV_RNNOISE_ROOT})")
    endif()
  else()
    message(WARNING "flutter_webrtc: cargo not found -- mv_rnnoise disabled.")
  endif()
endif()


target_link_libraries(${PLUGIN_NAME} PRIVATE
  "${LIBWEBRTC_DIR}/lib/libwebrtc.so"
)

# List of absolute paths to libraries that should be bundled with the plugin
set(flutter_webrtc_bundled_libraries
  "${LIBWEBRTC_DIR}/lib/libwebrtc.so"
  PARENT_SCOPE
)

# Add $ORIGIN to RPATH so that lib/libflutter_webrtc_plugin.so can find lib/libwebrtc.so at runtime
set_property(
    TARGET ${PLUGIN_NAME}
    PROPERTY BUILD_RPATH
    "\$ORIGIN"
)

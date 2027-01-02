cmake_minimum_required(VERSION 3.15)
set(PROJECT_NAME "flutter_webrtc")
project(${PROJECT_NAME} LANGUAGES CXX)

if (CMAKE_VERSION VERSION_GREATER_EQUAL "3.24.0")
  cmake_policy(SET CMP0135 NEW)
endif()

# Add the libwebrtc dependency
include("${CMAKE_CURRENT_SOURCE_DIR}/../third_party/CMakeLists.txt")

# This value is used when generating builds using this plugin, so it must
# not be changed
set(PLUGIN_NAME "flutter_webrtc_plugin")

add_definitions(-DLIB_WEBRTC_API_DLL)
add_definitions(-DRTC_DESKTOP_DEVICE)

add_library(${PLUGIN_NAME} SHARED
  "../common/cpp/src/flutter_common.cc"
  "../common/cpp/src/flutter_data_channel.cc"
  "../common/cpp/src/flutter_data_packet_cryptor.cc"
  "../common/cpp/src/flutter_frame_cryptor.cc"
  "../common/cpp/src/flutter_media_stream.cc"
  "../common/cpp/src/flutter_utf8_sanitize.cc"
  "../common/cpp/src/flutter_peerconnection.cc"
  "../common/cpp/src/flutter_frame_capturer.cc"
  "../common/cpp/src/flutter_video_renderer.cc"
  "../common/cpp/src/flutter_screen_capture.cc"
  "../common/cpp/src/flutter_webrtc.cc"
  "../common/cpp/src/flutter_webrtc_base.cc"
  "../common/cpp/src/miniaudio_device_capturer.cc"
  "../common/cpp/src/miniaudio_rnnoise_capturer.cc"
  "../common/cpp/src/remote_audio_rnnoise_engine.cc"
  "application_loopback_capturer.cc"
  "loopback_capturer_factory.cc"
  "flutter_webrtc_plugin.cc"
  "task_runner_windows.cc"
)

include_directories(
  "${CMAKE_CURRENT_SOURCE_DIR}"
  "${CMAKE_CURRENT_SOURCE_DIR}/../common/cpp/include"
  "${CMAKE_CURRENT_SOURCE_DIR}/../third_party/svpng"
  "${CMAKE_CURRENT_SOURCE_DIR}/../third_party/libwebrtc/include"
)

apply_standard_settings(${PLUGIN_NAME})
set_target_properties(${PLUGIN_NAME} PROPERTIES
  CXX_VISIBILITY_PRESET hidden)
target_compile_definitions(${PLUGIN_NAME} PRIVATE FLUTTER_PLUGIN_IMPL NOMINMAX)
target_include_directories(${PLUGIN_NAME} INTERFACE
  "${CMAKE_CURRENT_SOURCE_DIR}"
  "${CMAKE_CURRENT_SOURCE_DIR}/../common/cpp/include"
  "${CMAKE_CURRENT_SOURCE_DIR}/../third_party/libwebrtc/include"
)
target_link_libraries(${PLUGIN_NAME} PRIVATE 
  flutter
  flutter_wrapper_plugin
  "${CMAKE_CURRENT_SOURCE_DIR}/../third_party/libwebrtc/lib/libwebrtc.dll.lib"
  avrt.lib
  ksuser.lib
  mmdevapi.lib
  ole32.lib
  runtimeobject.lib
  uuid.lib
  winmm.lib
)

# Optional Rust nnnoiseless RNNoise + miniaudio microphone capture for Windows (WASAPI).
get_filename_component(MV_PLUGIN_REAL_DIR "${CMAKE_CURRENT_SOURCE_DIR}" REALPATH)
get_filename_component(MV_RNNOISE_ROOT "${MV_PLUGIN_REAL_DIR}/../common/rust/rnnoise_bridge" ABSOLUTE)
if(EXISTS "${MV_RNNOISE_ROOT}/Cargo.toml")
  find_program(MV_CARGO_EXECUTABLE cargo HINTS "$ENV{USERPROFILE}/.cargo/bin" "$ENV{HOME}/.cargo/bin")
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
      set(MV_RNNOISE_LIB "${MV_RNNOISE_TARGET_DIR}/release/mv_rnnoise.lib")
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
      target_link_libraries(${PLUGIN_NAME} PRIVATE "${MV_RNNOISE_LIB}" ws2_32.lib userenv.lib bcrypt.lib ntdll.lib synchronization.lib)
      message(STATUS "flutter_webrtc: mv_rnnoise + miniaudio enabled for Windows (${MV_RNNOISE_ROOT})")
    endif()
  else()
    message(WARNING "flutter_webrtc: cargo not found -- mv_rnnoise disabled.")
  endif()
endif()

# List of absolute paths to libraries that should be bundled with the plugin
set(flutter_webrtc_bundled_libraries
  "${CMAKE_CURRENT_SOURCE_DIR}/../third_party/libwebrtc/lib/libwebrtc.dll"
  PARENT_SCOPE
)

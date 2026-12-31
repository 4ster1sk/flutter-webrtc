# Resolves the prebuilt libwebrtc release for the current target.
#
# The manifest (libwebrtc_version.ini) has one common set of keys and optional
# per-OS overrides. An override wins when it is present and non-empty:
#
#   binary_version[_linux|_windows]
#   download_url[_linux|_windows]
#   sha256[_linux|_windows]
#
# The encoded-relay fork's Linux artifact is published for the Linux x64
# desktop target only, so flutter-elinux targets
# (FLUTTER_TARGET_PLATFORM=elinux-*) and every non-x64 desktop target always
# resolve through the common upstream keys.
#
# When an OS override is used, the archive and extraction directory include
# the version so bumping the manifest cannot reuse an older tree. Targets
# using the common upstream release keep the legacy `third_party/libwebrtc`
# path so existing Windows/elinux/example runner CMake files keep working.
#
# Call this before downloading (third_party/CMakeLists.txt) or when only the
# resulting path is needed (the example runners). The function sets the
# following variables in the caller's scope:
#
#   LIBWEBRTC_BINARY_VERSION  release tag
#   LIBWEBRTC_DOWNLOAD_URL    full asset URL
#   LIBWEBRTC_SHA256          expected SHA-256, or empty when not pinned
#   LIBWEBRTC_OS              win / linux
#   LIBWEBRTC_ARCH            x64 / arm64
#   LIBWEBRTC_ASSET           release asset name without the .zip suffix
#   LIBWEBRTC_DIR             extraction directory
#   LIBWEBRTC_ZIPFILE         archive cache path
function(libwebrtc_resolve_paths third_party_dir)
  set(_ini "${third_party_dir}/libwebrtc_version.ini")
  if(NOT EXISTS "${_ini}")
    message(FATAL_ERROR "libwebrtc: missing version manifest at ${_ini}")
  endif()

  file(STRINGS "${_ini}" _lines)
  foreach(_line IN LISTS _lines)
    string(STRIP "${_line}" _line)
    if(_line STREQUAL "" OR _line MATCHES "^[#;]" OR _line MATCHES "^\\[.*\\]$")
      continue()
    endif()
    if(NOT _line MATCHES "^([^=]+)=(.*)$")
      continue()
    endif()
    string(STRIP "${CMAKE_MATCH_1}" _key)
    string(STRIP "${CMAKE_MATCH_2}" _value)
    set(_ini_value_${_key} "${_value}")
  endforeach()

  if(CMAKE_SYSTEM_NAME STREQUAL "Windows")
    set(_suffix windows)
    set(_os win)
  elseif(CMAKE_SYSTEM_NAME STREQUAL "Linux")
    set(_suffix linux)
    set(_os linux)
  else()
    message(FATAL_ERROR
      "libwebrtc: unsupported target OS '${CMAKE_SYSTEM_NAME}'")
  endif()

  # Resolve the target architecture before picking the release: the Linux and
  # Windows override rules below depend on it.
  if(CMAKE_SYSTEM_NAME STREQUAL "Windows")
    # Visual Studio exposes the selected arch through the generator platform.
    string(TOLOWER "${CMAKE_GENERATOR_PLATFORM}" _platform)
    if(_platform STREQUAL "arm64")
      set(_arch arm64)
    elseif(_platform STREQUAL "x64" OR _platform STREQUAL "")
      if(CMAKE_SIZEOF_VOID_P EQUAL 8)
        set(_arch x64)
      else()
        message(FATAL_ERROR "libwebrtc: 32-bit Windows is not supported")
      endif()
    else()
      message(FATAL_ERROR
        "libwebrtc: unsupported Windows arch '${CMAKE_GENERATOR_PLATFORM}'")
    endif()
  else()
    if(DEFINED FLUTTER_TARGET_PLATFORM AND
       FLUTTER_TARGET_PLATFORM MATCHES "arm64")
      set(_arch arm64)
    elseif(DEFINED FLUTTER_TARGET_PLATFORM AND
           FLUTTER_TARGET_PLATFORM MATCHES "x64")
      set(_arch x64)
    elseif(CMAKE_SYSTEM_PROCESSOR MATCHES "aarch64|arm64")
      set(_arch arm64)
    else()
      set(_arch x64)
    endif()
  endif()

  set(_per_os_override TRUE)
  if(_os STREQUAL "linux")
    # The fork's _linux release is a Linux x64 desktop build: its
    # libwebrtc.so links the desktop device stack (X11, gbm) and only the
    # x64 archive is published. flutter-elinux passes
    # FLUTTER_TARGET_PLATFORM=elinux-<arch> and desktop non-x64 targets
    # resolve the arm64 asset name; neither has a fork archive, so they
    # keep the common upstream release. This matches the encoded relay being
    # disabled on those targets (see the FLUTTER_WEBRTC_ENCODED_RELAY option
    # in linux/CMakeLists.txt).
    if((DEFINED FLUTTER_WEBRTC_ELINUX AND FLUTTER_WEBRTC_ELINUX) OR
       (DEFINED FLUTTER_TARGET_PLATFORM AND
        FLUTTER_TARGET_PLATFORM MATCHES "^elinux"))
      set(_per_os_override FALSE)
    elseif(NOT _arch STREQUAL "x64")
      set(_per_os_override FALSE)
    endif()
  elseif(_os STREQUAL "win")
    # No Windows override is pinned for the encoded relay port; Windows
    # resolves through the common upstream keys and compiles the relay as a
    # stub. Keep the rule in case a Windows x64 override is added later.
    if(NOT _arch STREQUAL "x64")
      set(_per_os_override FALSE)
    endif()
  endif()

  set(_version "${_ini_value_binary_version}")
  set(_url "${_ini_value_download_url}")
  set(_sha256 "${_ini_value_sha256}")
  set(_has_os_override FALSE)
  if(_per_os_override AND NOT "${_ini_value_binary_version_${_suffix}}" STREQUAL "")
    set(_version "${_ini_value_binary_version_${_suffix}}")
    set(_has_os_override TRUE)
  endif()
  if(_per_os_override AND NOT "${_ini_value_download_url_${_suffix}}" STREQUAL "")
    set(_url "${_ini_value_download_url_${_suffix}}")
    set(_has_os_override TRUE)
  endif()
  if(_per_os_override AND NOT "${_ini_value_sha256_${_suffix}}" STREQUAL "")
    set(_sha256 "${_ini_value_sha256_${_suffix}}")
    set(_has_os_override TRUE)
  endif()

  if(_version STREQUAL "" OR _url STREQUAL "")
    message(FATAL_ERROR
      "libwebrtc: ${_ini} must define binary_version and download_url "
      "(or the ${_suffix} overrides)")
  endif()

  # Strip any trailing slashes so the URL is composed with one separator.
  string(REGEX REPLACE "/+$" "" _url "${_url}")

  set(_asset "libwebrtc-${_os}-${_arch}-release")
  set(_download_url "${_url}/${_version}/${_asset}.zip")
  if(_has_os_override)
    set(_zipfile "${third_party_dir}/downloads/${_asset}-${_version}.zip")
    set(_dir "${third_party_dir}/libwebrtc-${_version}")
  else()
    set(_zipfile "${third_party_dir}/downloads/${_asset}.zip")
    set(_dir "${third_party_dir}/libwebrtc")
  endif()

  set(LIBWEBRTC_BINARY_VERSION "${_version}" PARENT_SCOPE)
  set(LIBWEBRTC_DOWNLOAD_URL "${_download_url}" PARENT_SCOPE)
  set(LIBWEBRTC_SHA256 "${_sha256}" PARENT_SCOPE)
  set(LIBWEBRTC_OS "${_os}" PARENT_SCOPE)
  set(LIBWEBRTC_ARCH "${_arch}" PARENT_SCOPE)
  set(LIBWEBRTC_ASSET "${_asset}" PARENT_SCOPE)
  set(LIBWEBRTC_DIR "${_dir}" PARENT_SCOPE)
  set(LIBWEBRTC_ZIPFILE "${_zipfile}" PARENT_SCOPE)
endfunction()

# Downloads the prebuilt libwebrtc release selected by libwebrtc_version.ini.
#
# The manifest can pin a different release per target OS; see
# libwebrtc_version.cmake. The Linux x64 encoded-relay override uses a
# versioned archive and extraction directory so bumping the manifest cannot
# reuse an older tree; targets on the common upstream release keep the legacy
# paths.
# Flutter adds plugins to example builds through .plugin_symlinks. Windows
# CMake refuses to extract archives through that symlink path, so resolve the
# real third_party directory before downloading or extracting libwebrtc.
get_filename_component(LIBWEBRTC_THIRD_PARTY_DIR
  "${CMAKE_CURRENT_LIST_DIR}" REALPATH)

include("${LIBWEBRTC_THIRD_PARTY_DIR}/libwebrtc_version.cmake")

# Resolve the release for this target. This also runs when the archive is
# already present, so an invalid manifest fails early.
libwebrtc_resolve_paths("${LIBWEBRTC_THIRD_PARTY_DIR}")

message(STATUS
  "libwebrtc: ${LIBWEBRTC_BINARY_VERSION} (${LIBWEBRTC_ASSET}) -> ${LIBWEBRTC_DIR}")

function(_libwebrtc_extract_and_normalize zip_path dest_dir)
  # Extract into an isolated staging dir so the archive's top-level layout does
  # not matter (libwebrtc-linux-x64-release/, libwebrtc/, or files at the root).
  set(_staging "${dest_dir}.extract")
  file(REMOVE_RECURSE "${_staging}")
  file(MAKE_DIRECTORY "${_staging}")
  file(ARCHIVE_EXTRACT INPUT "${zip_path}" DESTINATION "${_staging}")

  if(EXISTS "${dest_dir}")
    file(REMOVE_RECURSE "${dest_dir}")
  endif()

  file(GLOB _entries "${_staging}/*")
  list(LENGTH _entries _entry_count)
  set(_promoted FALSE)
  if(_entry_count EQUAL 1)
    list(GET _entries 0 _only)
    if(IS_DIRECTORY "${_only}")
      file(RENAME "${_only}" "${dest_dir}")
      set(_promoted TRUE)
    endif()
  endif()
  if(NOT _promoted)
    # The archive root holds the files directly, so create the target and move
    # every entry into it.
    file(MAKE_DIRECTORY "${dest_dir}")
    foreach(_entry IN LISTS _entries)
      get_filename_component(_name "${_entry}" NAME)
      file(RENAME "${_entry}" "${dest_dir}/${_name}")
    endforeach()
  endif()

  file(REMOVE_RECURSE "${_staging}")
endfunction()

function(_libwebrtc_download)
  message(STATUS "libwebrtc: download ${LIBWEBRTC_DOWNLOAD_URL}")
  file(MAKE_DIRECTORY "${LIBWEBRTC_THIRD_PARTY_DIR}/downloads")

  set(_args
    DOWNLOAD "${LIBWEBRTC_DOWNLOAD_URL}" "${LIBWEBRTC_ZIPFILE}"
    STATUS _status
    LOG _log)
  if(NOT LIBWEBRTC_SHA256 STREQUAL "")
    list(APPEND _args EXPECTED_HASH "SHA256=${LIBWEBRTC_SHA256}")
  endif()

  file(${_args})
  list(GET _status 0 _code)
  if(NOT _code EQUAL 0)
    # Do not leave a partial or hash-mismatched archive behind.
    file(REMOVE "${LIBWEBRTC_ZIPFILE}")
    list(GET _status 1 _error)
    message(FATAL_ERROR "libwebrtc: download failed: ${_error}\n${_log}")
  endif()
endfunction()

function(_libwebrtc_verify_cached_zip)
  if(LIBWEBRTC_SHA256 STREQUAL "")
    return()
  endif()
  file(SHA256 "${LIBWEBRTC_ZIPFILE}" _actual)
  if(_actual STREQUAL LIBWEBRTC_SHA256)
    return()
  endif()
  message(WARNING
    "libwebrtc: cached ${LIBWEBRTC_ZIPFILE} has SHA-256 ${_actual}, "
    "expected ${LIBWEBRTC_SHA256}; downloading it again")
  file(REMOVE "${LIBWEBRTC_ZIPFILE}")
  file(REMOVE_RECURSE "${LIBWEBRTC_DIR}")
endfunction()

if(EXISTS "${LIBWEBRTC_ZIPFILE}")
  _libwebrtc_verify_cached_zip()
endif()

if(NOT EXISTS "${LIBWEBRTC_ZIPFILE}")
  _libwebrtc_download()
endif()

if(NOT EXISTS "${LIBWEBRTC_DIR}")
  message(STATUS "libwebrtc: extract ${LIBWEBRTC_ZIPFILE}")
  _libwebrtc_extract_and_normalize("${LIBWEBRTC_ZIPFILE}" "${LIBWEBRTC_DIR}")
else()
  message(TRACE "libwebrtc: using existing ${LIBWEBRTC_DIR}")
endif()

if(NOT EXISTS "${LIBWEBRTC_DIR}")
  message(FATAL_ERROR
    "libwebrtc: extraction did not produce ${LIBWEBRTC_DIR}")
endif()

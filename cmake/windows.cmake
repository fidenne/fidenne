# SPDX-License-Identifier: Apache-2.0
# x64 static dependencies with the DLL CRT (vcpkg x64-windows-static-md,
# or provide CMAKE_PREFIX_PATH and the cache variables below).
if(NOT CMAKE_SIZEOF_VOID_P EQUAL 8)
  message(FATAL_ERROR "FIDENNE Core on Windows is x64 only")
endif()

# /MD everywhere: matches a static OpenSSL built with /MD.
set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>DLL")
add_compile_options(/utf-8 /W3 /permissive- /Zc:__cplusplus /EHsc /guard:cf /Zi)
add_compile_definitions(WIN32_LEAN_AND_MEAN NOMINMAX _WIN32_WINNT=0x0A00 WINVER=0x0A00 _CRT_SECURE_NO_WARNINGS)
add_link_options(/DEBUG /OPT:REF /OPT:ICF /guard:cf /CETCOMPAT /DYNAMICBASE /HIGHENTROPYVA /NXCOMPAT)

set(OPENSSL_USE_STATIC_LIBS TRUE)
find_package(OpenSSL 3.0 REQUIRED)
find_package(Threads REQUIRED)

find_package(ZLIB REQUIRED)
# SQLite must include FTS5 for library.db.
find_package(unofficial-sqlite3 CONFIG QUIET)
if(TARGET unofficial::sqlite3::sqlite3)
  add_library(PkgConfig::SQLITE3 ALIAS unofficial::sqlite3::sqlite3)
else()
  find_package(SQLite3 REQUIRED)
  add_library(PkgConfig::SQLITE3 ALIAS SQLite::SQLite3)
endif()
find_path(FLAC_INCLUDE_DIR FLAC/stream_decoder.h REQUIRED)
find_library(FLAC_LIBRARY NAMES FLAC libFLAC REQUIRED)
find_library(OGG_LIBRARY NAMES ogg libogg REQUIRED)
find_path(OGG_INCLUDE_DIR ogg/ogg.h REQUIRED)
find_path(OPUSENC_INCLUDE_DIR opusenc.h PATH_SUFFIXES opus REQUIRED)
find_path(OPUS_INCLUDE_DIR opus.h PATH_SUFFIXES opus REQUIRED)
find_library(OPUSENC_LIBRARY NAMES opusenc libopusenc REQUIRED)
find_library(OPUS_LIBRARY NAMES opus libopus REQUIRED)

add_library(PkgConfig::FLAC INTERFACE IMPORTED)
target_compile_definitions(PkgConfig::FLAC INTERFACE FLAC__NO_DLL)
target_include_directories(PkgConfig::FLAC INTERFACE "${FLAC_INCLUDE_DIR}")
target_link_libraries(PkgConfig::FLAC INTERFACE "${FLAC_LIBRARY}" "${OGG_LIBRARY}")
add_library(PkgConfig::OPUSENC INTERFACE IMPORTED)
target_include_directories(PkgConfig::OPUSENC INTERFACE "${OPUSENC_INCLUDE_DIR}" "${OPUS_INCLUDE_DIR}")
target_link_libraries(PkgConfig::OPUSENC INTERFACE "${OPUSENC_LIBRARY}" "${OPUS_LIBRARY}" "${OGG_LIBRARY}")

# The reference client remains optional, as in the pkg-config build.
find_path(OPUSFILE_INCLUDE_DIR opusfile.h PATH_SUFFIXES opus)
find_library(OPUSFILE_LIBRARY NAMES opusfile libopusfile)
if(OPUSFILE_INCLUDE_DIR AND OPUSFILE_LIBRARY)
  set(OPUSFILE_FOUND TRUE)
  add_library(PkgConfig::OPUSFILE INTERFACE IMPORTED)
  target_include_directories(PkgConfig::OPUSFILE INTERFACE "${OPUSFILE_INCLUDE_DIR}" "${OPUS_INCLUDE_DIR}" "${OGG_INCLUDE_DIR}")
  target_link_libraries(PkgConfig::OPUSFILE INTERFACE "${OPUSFILE_LIBRARY}" "${OPUS_LIBRARY}" "${OGG_LIBRARY}")
endif()

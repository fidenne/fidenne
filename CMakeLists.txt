# SPDX-License-Identifier: Apache-2.0
cmake_minimum_required(VERSION 3.20)
project(fidenne_core VERSION 0.2.0 LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
if(NOT CMAKE_BUILD_TYPE)
  set(CMAKE_BUILD_TYPE RelWithDebInfo)
endif()

option(FIDENNE_TEST_HOOKS "Enable crash/hang hooks in the scan worker and root probe (tests only)" OFF)
option(FIDENNE_BUILD_TESTS "Build unit tests" ON)
option(FIDENNE_FUZZ "Build libFuzzer targets (clang only; instruments every target)" OFF)

# ---- platform layer (C-08): one implementation file per module and OS ----
if(WIN32)
  set(FIDENNE_PLATFORM_OS win)
else()
  set(FIDENNE_PLATFORM_OS posix)
endif()
set(FIDENNE_PLATFORM_SOURCES)
foreach(m fspath proc ipc ifaces power signal)
  list(APPEND FIDENNE_PLATFORM_SOURCES src/platform/${m}_${FIDENNE_PLATFORM_OS}.cpp)
endforeach()

if(MSVC)
  include(cmake/windows.cmake)
else()
  find_package(PkgConfig REQUIRED)
  find_package(OpenSSL 3.0 REQUIRED)
  find_package(Threads REQUIRED)
  find_package(ZLIB REQUIRED)
  pkg_check_modules(SQLITE3 REQUIRED IMPORTED_TARGET sqlite3)
  pkg_check_modules(FLAC REQUIRED IMPORTED_TARGET flac)
  pkg_check_modules(OPUSENC REQUIRED IMPORTED_TARGET libopusenc)
  pkg_check_modules(OPUSFILE IMPORTED_TARGET opusfile)

  set(WARN -Wall -Wextra -Wno-unused-parameter)
  add_compile_options(-fstack-protector-strong -D_FORTIFY_SOURCE=2 -fPIE)
  add_link_options(-pie -Wl,-z,relro,-z,now)
  if(FIDENNE_FUZZ)
    if(NOT CMAKE_CXX_COMPILER_ID MATCHES "Clang")
      message(FATAL_ERROR "FIDENNE_FUZZ needs clang (CC=clang CXX=clang++)")
    endif()
    add_compile_options(-fsanitize=fuzzer-no-link,address,undefined -fno-omit-frame-pointer)
    add_link_options(-fsanitize=address,undefined)
  endif()
endif()

# ---- third party (vendored, permissive) ----
add_library(fid_utf8proc STATIC third_party/utf8proc/utf8proc.c)
target_compile_definitions(fid_utf8proc PUBLIC UTF8PROC_STATIC)
target_include_directories(fid_utf8proc PUBLIC third_party/utf8proc)
if(FIDENNE_FUZZ)
  # utf8proc's documented sizing pass offsets a NULL buffer by zero; harmless,
  # but UBSan reports it. Keep every other check on for the vendored code.
  target_compile_options(fid_utf8proc PRIVATE -fno-sanitize=pointer-overflow)
endif()

add_library(fid_thirdparty STATIC src/third_party_impl/impl.cpp third_party/qrcodegen/qrcodegen.cpp)
target_include_directories(fid_thirdparty PUBLIC third_party/dr_libs third_party/stb third_party/qrcodegen third_party/json)
target_compile_definitions(fid_thirdparty PUBLIC JSON_NOEXCEPTION=1)

add_library(fid_platform STATIC ${FIDENNE_PLATFORM_SOURCES})
target_include_directories(fid_platform PUBLIC src)
target_link_libraries(fid_platform PUBLIC Threads::Threads)
if(MSVC)
  target_link_libraries(fid_platform PUBLIC ws2_32 iphlpapi ole32 oleaut32 bcrypt advapi32 shell32 crypt32 user32 psapi)
endif()
target_compile_options(fid_platform PRIVATE ${WARN})

# ---- common ----
add_library(fid_common STATIC src/common/util.cpp src/common/log.cpp src/common/config.cpp src/common/qr_text.cpp)
target_include_directories(fid_common PUBLIC src)
target_link_libraries(fid_common PUBLIC fid_platform fid_utf8proc fid_thirdparty OpenSSL::Crypto Threads::Threads)
target_compile_options(fid_common PRIVATE ${WARN})

# ---- library (index, scanner, probe) ----
add_library(fid_library STATIC
  src/library/probe.cpp src/library/db.cpp src/library/library.cpp
  src/library/scanner.cpp src/library/artwork.cpp
  src/library/discover.cpp src/library/roots.cpp)
target_link_libraries(fid_library PUBLIC fid_common PkgConfig::SQLITE3)
target_compile_options(fid_library PRIVATE ${WARN})

# ---- net ----
add_library(fid_net STATIC src/net/tls.cpp src/net/ws.cpp src/net/iface.cpp src/net/http_status.cpp src/net/wake.cpp)
target_link_libraries(fid_net PUBLIC fid_common OpenSSL::SSL OpenSSL::Crypto)
target_compile_options(fid_net PRIVATE ${WARN})
# DNS-SD (C-06): own responder on Linux; the OS responder on macOS / Windows.
target_sources(fid_net PRIVATE src/net/mdns.cpp)
if(APPLE)
  target_sources(fid_net PRIVATE src/platform/mdns_mac.cpp)
elseif(WIN32)
  target_sources(fid_net PRIVATE src/platform/mdns_win.cpp)
  target_link_libraries(fid_net PUBLIC dnsapi iphlpapi ws2_32)
endif()

# ---- core ----
add_library(fid_core STATIC
  src/core/authdb.cpp src/core/listener.cpp src/core/pairing.cpp src/core/session.cpp src/core/pre_auth.cpp
  src/core/control.cpp src/core/media.cpp
  src/core/admin.cpp src/core/diag.cpp src/core/settings.cpp
  src/core/admin_rpc.cpp    # C-03 admin RPC + roles
  src/core/claim.cpp src/core/approval.cpp   # C-05 claim window, approvals + SAS
  src/core/roots_adapter.cpp    # core-wire: admin folders on C-02's RootsService
  src/core/host_checks.cpp)     # C-10: Docker host self-checks
if(WIN32)
  target_sources(fid_core PRIVATE src/daemon/existing_startup.cpp)
endif()
target_link_libraries(fid_core PUBLIC fid_library fid_net PkgConfig::FLAC PkgConfig::OPUSENC ZLIB::ZLIB)
target_compile_options(fid_core PRIVATE ${WARN})

add_executable(fidenne-cored src/daemon/main.cpp)
target_link_libraries(fidenne-cored PRIVATE fid_core)

add_executable(fidenne-scan-worker src/worker/main.cpp)
target_link_libraries(fidenne-scan-worker PRIVATE fid_library)
if(MSVC)
  # Keep /DEBUG and the private symbols, but omit the build directory from
  # the CodeView record in the two executables shipped with the desktop app.
  foreach(host IN ITEMS fidenne-cored fidenne-scan-worker)
    target_link_options(${host} PRIVATE "/PDBALTPATH:${host}.pdb")
  endforeach()
endif()
if(FIDENNE_TEST_HOOKS)
  target_compile_definitions(fid_platform PRIVATE FIDENNE_TEST_HOOKS=1)
  target_compile_definitions(fidenne-scan-worker PRIVATE FIDENNE_TEST_HOOKS=1)
  target_compile_definitions(fid_library PRIVATE FIDENNE_TEST_HOOKS=1)
  target_compile_definitions(fid_core PRIVATE FIDENNE_TEST_HOOKS=1)
endif()

add_executable(fidenne-core src/cli/main.cpp)
target_link_libraries(fidenne-core PRIVATE fid_common)

# ---- reference client ----
if(OPUSFILE_FOUND)
  add_library(fid_client STATIC client/client.cpp)
  target_include_directories(fid_client PUBLIC client)
  target_link_libraries(fid_client PUBLIC fid_net PkgConfig::OPUSFILE)
  target_compile_options(fid_client PRIVATE ${WARN})
  add_executable(fidenne-core-client client/tool_main.cpp)
  target_link_libraries(fidenne-core-client PRIVATE fid_client)
endif()

if(FIDENNE_BUILD_TESTS)
  enable_testing()
  add_executable(fidenne-unit-tests tests/unit_tests.cpp)
  target_link_libraries(fidenne-unit-tests PRIVATE fid_core)
  add_test(NAME unit COMMAND fidenne-unit-tests)
  add_executable(fidenne-idle-reservation-tests tests/idle_reservation_test.cpp)
  target_link_libraries(fidenne-idle-reservation-tests PRIVATE fid_core)
  add_test(NAME idle_reservation COMMAND fidenne-idle-reservation-tests)

  add_executable(fidenne-existing-profile-tests tests/core_existing_profile_tests.cpp)
  target_link_libraries(fidenne-existing-profile-tests PRIVATE fid_core)
  add_test(NAME existing_profile COMMAND fidenne-existing-profile-tests)

  if(WIN32)
    add_executable(fidenne-strict-profile-tests tests/strict_existing_profile_tests.cpp)
    target_link_libraries(fidenne-strict-profile-tests PRIVATE fid_core)
    add_test(NAME strict_profile COMMAND fidenne-strict-profile-tests)

    add_executable(fidenne-supervisor-stop-tests tests/supervisor_stop_tests.cpp)
    target_link_libraries(fidenne-supervisor-stop-tests PRIVATE fid_platform)
    add_test(NAME supervisor_stop COMMAND fidenne-supervisor-stop-tests)

    add_executable(fidenne-admin-stop-tests tests/admin_stop_tests.cpp)
    target_link_libraries(fidenne-admin-stop-tests PRIVATE fid_platform)
    add_test(NAME admin_stop COMMAND fidenne-admin-stop-tests)

    add_executable(fidenne-admin-marker-tests tests/admin_marker_tests.cpp)
    target_link_libraries(fidenne-admin-marker-tests PRIVATE fid_platform)
    add_test(NAME admin_marker COMMAND fidenne-admin-marker-tests)

    add_executable(fidenne-admin-parent-tests tests/admin_parent_tests.cpp src/core/admin_parent_win.cpp)
    target_link_libraries(fidenne-admin-parent-tests PRIVATE fid_platform OneCore)
    add_test(NAME admin_parent COMMAND fidenne-admin-parent-tests)

    add_executable(fidenne-existing-startup-tests tests/existing_startup_tests.cpp)
    target_link_libraries(fidenne-existing-startup-tests PRIVATE fid_core)
    add_test(NAME existing_startup COMMAND fidenne-existing-startup-tests)
  endif()

  if(NOT MSVC)
    # Linux fixture uses /proc, mkdtemp and POSIX permissions.
    add_executable(fidenne-library-db-tests tests/library_db_tests.cpp)
    target_link_libraries(fidenne-library-db-tests PRIVATE fid_library)
    add_test(NAME library_db COMMAND fidenne-library-db-tests)
  endif()

  # Contract v1.1 golden vectors (docs/PROTOCOL.md §5-8): consistency + crypto recomputation.
  add_executable(fidenne-contract-tests tests/contract_tests.cpp)
  target_link_libraries(fidenne-contract-tests PRIVATE fid_common)
  target_compile_options(fidenne-contract-tests PRIVATE ${WARN})
  target_compile_definitions(fidenne-contract-tests PRIVATE FIDENNE_CMAKE_VERSION="${PROJECT_VERSION}")
  add_test(NAME contract COMMAND fidenne-contract-tests ${CMAKE_CURRENT_SOURCE_DIR}/tests/contract)

  add_executable(fidenne-settings-tests tests/settings_tests.cpp)
  target_link_libraries(fidenne-settings-tests PRIVATE fid_core)
  add_test(NAME settings COMMAND fidenne-settings-tests)

  if(MSVC)
    # Native integration fixtures use a Windows config directory and the actual binaries.
    foreach(suite roots admin-rpc two)
      add_executable(fidenne-${suite}-tests tests/windows_core_tests.cpp)
      target_link_libraries(fidenne-${suite}-tests PRIVATE fid_core iphlpapi PkgConfig::FLAC)
      if(FIDENNE_TEST_HOOKS)
        target_compile_definitions(fidenne-${suite}-tests PRIVATE FIDENNE_TEST_HOOKS=1)
      endif()
      add_dependencies(fidenne-${suite}-tests fidenne-cored fidenne-core fidenne-scan-worker)
    endforeach()
    add_test(NAME roots COMMAND fidenne-roots-tests roots)
    add_test(NAME admin_rpc COMMAND fidenne-admin-rpc-tests admin)
    add_test(NAME two COMMAND fidenne-two-tests two)
    add_test(NAME kill COMMAND fidenne-roots-tests kill)
    add_test(NAME pipe COMMAND fidenne-roots-tests pipe)
    add_test(NAME paths COMMAND fidenne-roots-tests paths)
    add_test(NAME serve COMMAND fidenne-roots-tests serve)
    add_test(NAME parent COMMAND fidenne-roots-tests parent)
    add_test(NAME appready COMMAND fidenne-roots-tests appready)
    if(FIDENNE_TEST_HOOKS)
      add_test(NAME stop COMMAND fidenne-roots-tests stop)
      add_test(NAME power_scan COMMAND fidenne-roots-tests power)
    endif()
  else()
    # C-02: auto-detection, dynamic roots, root persistence (needs the scan worker to index fixture files).
    add_executable(fidenne-roots-tests tests/roots_tests.cpp)
    target_link_libraries(fidenne-roots-tests PRIVATE fid_core)
    if(FIDENNE_TEST_HOOKS)
      target_compile_definitions(fidenne-roots-tests PRIVATE FIDENNE_TEST_HOOKS=1)
    endif()
    add_test(NAME roots COMMAND fidenne-roots-tests $<TARGET_FILE:fidenne-scan-worker> fast)
    # 200k-directory tree for the 10 s / 2,000-dir bound (generating it takes 10-90 s depending on the filesystem)
    add_test(NAME roots_big COMMAND fidenne-roots-tests $<TARGET_FILE:fidenne-scan-worker> big)
    set_tests_properties(roots_big PROPERTIES TIMEOUT 900)

    # Track ids and playlist entries across moves, renames, absent drives and stopped scans (core-playlist-keep).
    add_executable(fidenne-playlist-keep-tests tests/playlist_keep_tests.cpp)
    target_link_libraries(fidenne-playlist-keep-tests PRIVATE fid_core)
    if(FIDENNE_TEST_HOOKS)
      target_compile_definitions(fidenne-playlist-keep-tests PRIVATE FIDENNE_TEST_HOOKS=1)
    endif()
    add_test(NAME playlist_keep COMMAND fidenne-playlist-keep-tests $<TARGET_FILE:fidenne-scan-worker>)

    # C-03: admin RPC, roles, auth.db v2 migration, browse confinement; driven by the contract vectors.
    add_executable(fidenne-admin-rpc-tests tests/admin_rpc_tests.cpp)
    target_link_libraries(fidenne-admin-rpc-tests PRIVATE fid_core)
    add_test(NAME admin_rpc COMMAND fidenne-admin-rpc-tests ${CMAKE_CURRENT_SOURCE_DIR}/tests/contract)

    # C-05: claim window, lockout, approval requests, SAS vectors, approve races, owners.
    add_executable(fidenne-pairing-tests tests/pairing_tests.cpp)
    target_link_libraries(fidenne-pairing-tests PRIVATE fid_core)
    target_compile_options(fidenne-pairing-tests PRIVATE ${WARN})
    add_test(NAME pairing COMMAND fidenne-pairing-tests ${CMAKE_CURRENT_SOURCE_DIR}/tests/contract)
  endif()

  # Fuzz targets. The saved corpus always replays as a regression test; with
  # FIDENNE_FUZZ=ON the same sources also build as libFuzzer binaries.
  foreach(t ws_handshake ws_frames probe text http_status pre_auth admin_socket admin_args)
    add_executable(fidenne-fuzz-replay-${t} tests/fuzz/fuzz_${t}.cpp tests/fuzz/corpus_main.cpp)
    target_link_libraries(fidenne-fuzz-replay-${t} PRIVATE fid_core)
    add_test(NAME fuzz_corpus_${t} COMMAND fidenne-fuzz-replay-${t} ${CMAKE_CURRENT_SOURCE_DIR}/tests/fuzz/corpus/${t})
    if(FIDENNE_FUZZ)
      add_executable(fidenne-fuzz-${t} tests/fuzz/fuzz_${t}.cpp)
      target_link_libraries(fidenne-fuzz-${t} PRIVATE fid_core)
      target_link_options(fidenne-fuzz-${t} PRIVATE -fsanitize=fuzzer)
    endif()
  endforeach()

  # DNS-SD codec (C-06): unit tests, corpus replay, libFuzzer target.
  add_executable(fidenne-mdns-tests tests/mdns_tests.cpp)
  target_link_libraries(fidenne-mdns-tests PRIVATE fid_net)
  add_test(NAME mdns COMMAND fidenne-mdns-tests)
  add_executable(fidenne-fuzz-replay-mdns tests/fuzz/fuzz_mdns.cpp tests/fuzz/corpus_main.cpp)
  target_link_libraries(fidenne-fuzz-replay-mdns PRIVATE fid_net)
  add_test(NAME fuzz_corpus_mdns COMMAND fidenne-fuzz-replay-mdns ${CMAKE_CURRENT_SOURCE_DIR}/tests/fuzz/corpus/mdns)
  if(FIDENNE_FUZZ)
    add_executable(fidenne-fuzz-mdns tests/fuzz/fuzz_mdns.cpp)
    target_link_libraries(fidenne-fuzz-mdns PRIVATE fid_net)
    target_link_options(fidenne-fuzz-mdns PRIVATE -fsanitize=fuzzer)
  endif()

  # Platform layer (C-08): the same tests run on MSVC (cmake/windows.cmake).
  add_executable(fidenne-platform-tests tests/platform_tests.cpp)
  target_link_libraries(fidenne-platform-tests PRIVATE fid_net)
  target_compile_options(fidenne-platform-tests PRIVATE ${WARN})
  add_test(NAME platform COMMAND fidenne-platform-tests)
  add_executable(fidenne-platform-settings-tests tests/platform_settings_tests.cpp)
  target_link_libraries(fidenne-platform-settings-tests PRIVATE fid_core)
  target_compile_options(fidenne-platform-settings-tests PRIVATE ${WARN})
  add_test(NAME platform_settings COMMAND fidenne-platform-settings-tests)
  add_subdirectory(tests/release)
endif()

# ---- shared client library for the apps ----
if(WIN32 AND NOT COMMAND pkg_check_modules)
  # clientlib's pkg-config branch is Linux-only; use its plain search here and
  # point it at the libraries/includes the root already found.
  set(FIDENNE_OPUSFILE_FOUND "${OPUSFILE_FOUND}")
  if(OPUSFILE_FOUND)
    set(FCC_OPUSFILE_INCLUDE "${OPUSFILE_INCLUDE_DIR}")
    set(FCC_OPUS_INCLUDE "${OPUS_INCLUDE_DIR}")
    set(FCC_OPUSFILE_LIB "${OPUSFILE_LIBRARY}")
    set(FCC_OPUS_LIB "${OPUS_LIBRARY}")
    set(FCC_OGG_LIB "${OGG_LIBRARY}")
  endif()
  set(OPUSFILE_FOUND FALSE)
  add_subdirectory(clientlib)
  if(TARGET fcc_opusfile)
    target_include_directories(fcc_opusfile INTERFACE "${OGG_INCLUDE_DIR}")
  endif()
  unset(FCC_OPUSFILE_INCLUDE)
  unset(FCC_OPUS_INCLUDE)
  unset(FCC_OPUSFILE_LIB)
  unset(FCC_OPUS_LIB)
  unset(FCC_OGG_LIB)
  set(OPUSFILE_FOUND "${FIDENNE_OPUSFILE_FOUND}")
else()
  add_subdirectory(clientlib)
endif()

install(TARGETS fidenne-cored fidenne-scan-worker fidenne-core RUNTIME DESTINATION bin)

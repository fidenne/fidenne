# SPDX-License-Identifier: Apache-2.0
# Also runnable without building the server on an offline signing host.
cmake_minimum_required(VERSION 3.20)
if(CMAKE_SOURCE_DIR STREQUAL CMAKE_CURRENT_SOURCE_DIR)
  project(core_release_checks NONE)
  enable_testing()
endif()
find_package(Python3 QUIET COMPONENTS Interpreter)
if(Python3_FOUND)
  set(PYTHON_FOR_CHECKS "${Python3_EXECUTABLE}")
  execute_process(COMMAND "${Python3_EXECUTABLE}" -c "import cryptography"
    RESULT_VARIABLE CRYPTOGRAPHY_RC OUTPUT_QUIET ERROR_QUIET)
else()
  set(PYTHON_FOR_CHECKS python3)
  set(CRYPTOGRAPHY_RC 1)
endif()
if(CRYPTOGRAPHY_RC EQUAL 0)
  add_test(NAME release_ed25519 COMMAND python3 -I "${CMAKE_CURRENT_SOURCE_DIR}/test_ed25519.py" -v)
else()
  # No python cryptography on this host: report the test as skipped by name.
  add_test(NAME release_ed25519 COMMAND "${PYTHON_FOR_CHECKS}" -c
    "import sys; print('SKIPPED release_ed25519 (python cryptography not installed)'); sys.exit(77)")
  set_tests_properties(release_ed25519 PROPERTIES SKIP_RETURN_CODE 77)
endif()
# test_bundle.py needs only python3 + openssl, so it is always registered.
add_test(NAME release_bundle COMMAND "${PYTHON_FOR_CHECKS}" -I "${CMAKE_CURRENT_SOURCE_DIR}/test_bundle.py" -v)
# test_push.py needs only python3 + openssl + bash, so it is always registered.
add_test(NAME release_push COMMAND "${PYTHON_FOR_CHECKS}" -I "${CMAKE_CURRENT_SOURCE_DIR}/test_push.py" -v)
if(MSVC AND TARGET fidenne-cored AND TARGET fidenne-scan-worker)
  foreach(host IN ITEMS fidenne-cored fidenne-scan-worker)
    add_test(NAME release_pdb_${host} COMMAND "${PYTHON_FOR_CHECKS}" -I
      "${CMAKE_CURRENT_SOURCE_DIR}/test_windows_pdb.py"
      "$<TARGET_FILE:${host}>" "$<TARGET_PDB_FILE:${host}>")
  endforeach()
  option(FIDENNE_VERIFY_OPUS_PATHS "Check the private Windows Opus rebuild" OFF)
  if(FIDENNE_VERIFY_OPUS_PATHS)
    add_test(NAME release_opus_paths COMMAND "${PYTHON_FOR_CHECKS}" -I
      "${CMAKE_CURRENT_SOURCE_DIR}/test_windows_opus.py" "$<TARGET_FILE:fidenne-cored>")
  endif()
endif()

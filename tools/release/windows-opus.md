# Desktop Core on Windows with local Opus 1.6.1

Use an isolated x64 MSVC developer shell with Python 3.12+, Git, CMake and
Ninja. Run from the Core source root. Set V to the verified offline vcpkg
tree, O to the hardened OpenSSL install and R to an empty private workspace.
The build does not install anything. The existing vcpkg libraries stay in place.

~~~bat
python -I -B tools\release\build_windows_opus.py "%V%" "%R%\opus" || exit /b 1
cmake -S . -B "%R%\core" -G Ninja -DCMAKE_BUILD_TYPE=RelWithDebInfo ^
  "-DCMAKE_TOOLCHAIN_FILE=%V%/scripts/buildsystems/vcpkg.cmake" ^
  -DVCPKG_TARGET_TRIPLET=x64-windows-static-md -DVCPKG_MANIFEST_MODE=OFF ^
  "-DOPENSSL_ROOT_DIR=%O%" "-DOPUS_LIBRARY:FILEPATH=%R%/opus/build/opus.lib" ^
  -DFIDENNE_TEST_HOOKS=OFF -DFIDENNE_BUILD_TESTS=ON -DFIDENNE_FUZZ=OFF ^
  -DFIDENNE_VERIFY_OPUS_PATHS=ON || exit /b 2
cmake --build "%R%\core" --parallel 2 --target fidenne-cored fidenne-scan-worker || exit /b 3
ctest --test-dir "%R%\core" -R "^release_(pdb_|opus_paths)" --no-tests=error -j 1 --output-on-failure
~~~

Expect three focused checks. Verify the private archive is the linked Opus
library and retain its SHA-256 with the build evidence. The launcher changes
only the source argument passed to cl.exe, preserving hardening and relative
diagnostic locations. Absolute paths in private debug symbols are expected.
These checks do not approve packaging, third-party notices or runtime paths.

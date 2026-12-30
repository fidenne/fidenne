// SPDX-License-Identifier: Apache-2.0
// Replays a fuzz corpus without libFuzzer, so the saved inputs run as an
// ordinary regression test with any compiler (ctest).
#include <cstdint>
#include <cstdio>
#include <string>
#include <vector>
#if defined(_WIN32)
#include <filesystem>   // C-08: MSVC replay
#else
#include <dirent.h>
#include <sys/stat.h>
#endif

extern "C" int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size);

static int run_file(const std::string& p) {
    FILE* f = std::fopen(p.c_str(), "rb");
    if (!f) { std::fprintf(stderr, "cannot open %s\n", p.c_str()); return 1; }
    std::vector<uint8_t> buf;
    uint8_t chunk[65536];
    size_t n;
    while ((n = std::fread(chunk, 1, sizeof chunk, f)) > 0) buf.insert(buf.end(), chunk, chunk + n);
    std::fclose(f);
    LLVMFuzzerTestOneInput(buf.data(), buf.size());
    return 0;
}

#if defined(_WIN32)
int main(int argc, char** argv) {
    namespace fs = std::filesystem;
    int files = 0, errors = 0;
    for (int i = 1; i < argc; ++i) {
        std::error_code ec;
        fs::path root(argv[i]);
        if (!fs::exists(root, ec)) { std::fprintf(stderr, "missing %s\n", argv[i]); return 1; }
        std::vector<fs::path> todo;
        if (fs::is_directory(root, ec)) {
            for (const auto& e : fs::directory_iterator(root, ec))
                if (e.path().filename().string()[0] != '.') todo.push_back(e.path());
        } else {
            todo.push_back(root);
        }
        for (const auto& p : todo) { errors += run_file(p.string()); ++files; }
    }
    std::printf("replayed %d inputs\n", files);
    return errors || files == 0 ? 1 : 0;
}
#else
int main(int argc, char** argv) {
    int files = 0, errors = 0;
    for (int i = 1; i < argc; ++i) {
        struct stat st{};
        if (::stat(argv[i], &st) != 0) { std::fprintf(stderr, "missing %s\n", argv[i]); return 1; }
        if (S_ISDIR(st.st_mode)) {
            DIR* d = ::opendir(argv[i]);
            while (dirent* e = d ? ::readdir(d) : nullptr) {
                if (e->d_name[0] == '.') continue;
                errors += run_file(std::string(argv[i]) + "/" + e->d_name);
                ++files;
            }
            if (d) ::closedir(d);
        } else { errors += run_file(argv[i]); ++files; }
    }
    std::printf("replayed %d inputs\n", files);
    return errors || files == 0 ? 1 : 0;
}
#endif

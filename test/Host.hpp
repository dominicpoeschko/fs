#pragma once
// What the FAT tests need of the host: an image in a file, the host's FAT tools run on it, their output.
#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <fstream>
#include <ios>
#include <iterator>
#include <span>
#include <string>
#include <sys/wait.h>
#include <vector>

namespace fs::test {

/// Where a test may write its images: the build directory (FS_TEST_DIR from the CMakeLists), else the
/// current directory.
inline std::string workDir() {
#ifdef FS_TEST_DIR
    return std::string{FS_TEST_DIR};
#else
    return std::string{"."};
#endif
}

/// Bytes [offset, offset + size) of an image into `path` (a partition as a file of its own).
inline bool writeFile(std::string const&         path,
                      std::span<std::byte const> bytes) {
    std::vector<char> chars(bytes.size());
    std::ranges::transform(bytes, chars.begin(), [](std::byte b) { return static_cast<char>(b); });
    std::ofstream f{path, std::ios::binary | std::ios::trunc};
    f.write(chars.data(), static_cast<std::streamsize>(chars.size()));
    f.close();
    return !f.fail();
}

inline std::vector<std::byte> readFile(std::string const& path) {
    std::ifstream f{path, std::ios::binary};
    if(!f) { return {}; }
    std::vector<char> const chars{std::istreambuf_iterator<char>{f},
                                  std::istreambuf_iterator<char>{}};
    std::vector<std::byte>  out(chars.size());
    std::ranges::transform(chars, out.begin(), [](char c) { return static_cast<std::byte>(c); });
    return out;
}

struct Run {
    int         status{-1};
    std::string output;
};

/// `cmd` through the shell, stdout and stderr together.
inline Run run(std::string const& cmd) {
    Run r;
    // NOLINTNEXTLINE(bugprone-command-processor) // the test runs the host's FAT tools on its own images
    auto* p = popen((cmd + " 2>&1").c_str(), "r");
    if(p == nullptr) { return r; }
    std::array<char, 4096> buf{};
    for(std::size_t n = 0; (n = std::fread(buf.data(), 1, buf.size(), p)) > 0;) {
        r.output.append(buf.data(), n);
    }
    auto const st = pclose(p);
    r.status      = WIFEXITED(st) ? WEXITSTATUS(st) : -1;
    return r;
}

inline bool have(char const* tool) { return run(std::string{"command -v "} + tool).status == 0; }

/// A value in [0, n) from a fixed-seed generator (xorshift), so a failing run can be run again.
struct Rng {
    std::uint64_t s{0x9E37'79B9'7F4A'7C15ULL};

    std::uint64_t next() {
        s ^= s << 13U;
        s ^= s >> 7U;
        s ^= s << 17U;
        return s;
    }

    std::uint32_t below(std::uint32_t n) { return static_cast<std::uint32_t>(next() % n); }
};

}   // namespace fs::test

// fs::log::crc32 (the log store's record CRC, written by firmwares in the field) against a bitwise
// CRC-32/ISO-HDLC written out the textbook way, whole and chained, over seeded random data. The Kvasir SDK checks its
// own Crc32 against the same textbook loop (tests/util_crc_tests.cpp), so the two copies agree byte for byte while
// both exist.
#include "Check.hpp"

#include <cstddef>
#include <cstdint>
#include <fs/log/Store.hpp>
#include <initializer_list>
#include <random>
#include <span>
#include <string>
#include <vector>

using namespace fs::test;

namespace {

// a bitwise CRC-32/ISO-HDLC written out the textbook way, as an independent reference
std::uint32_t referenceCrc32(std::span<std::byte const> data) {
    std::uint32_t crc = 0xFFFF'FFFFU;
    for(auto const b : data) {
        crc ^= std::to_integer<std::uint32_t>(b);
        for(int i = 0; i < 8; ++i) { crc = (crc >> 1U) ^ ((crc & 1U) != 0 ? 0xEDB8'8320U : 0U); }
    }
    return ~crc;
}

}   // namespace

int main() {
    namespace d = fs::log;

    std::mt19937           rng{3};
    std::vector<std::byte> data(70'000);
    for(auto& b : data) { b = static_cast<std::byte>(rng()); }

    testCase("the reference gives the CRC-32 check value");
    {
        std::string const      s = "123456789";
        std::vector<std::byte> b;
        for(char const c : s) { b.push_back(static_cast<std::byte>(c)); }
        check(referenceCrc32(b) == 0xCBF4'3926U, "check value");
    }

    testCase("fs::log::crc32 == the textbook loop, whole and chained");
    for(std::size_t const n :
        {std::size_t{0}, std::size_t{1}, std::size_t{9}, std::size_t{4096}, data.size()})
    {
        std::span<std::byte const> const all{data.data(), n};
        std::span<std::byte const> const half = all.first(n / 2);
        std::span<std::byte const> const rest = all.subspan(n / 2);
        check(d::crc32(0, all) == referenceCrc32(all), "whole, " + std::to_string(n) + " bytes");
        check(d::crc32(d::crc32(0, half), rest) == referenceCrc32(all),
              "chained, " + std::to_string(n) + " bytes");
    }
    return finish();
}

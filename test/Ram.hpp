#pragma once
// The storage the host tests run on: a RAM disk for the FAT code (fs::BlockDevice) and a NOR flash in RAM
// whose power can be cut in the middle of any operation (fs::log::Flash). Both allocate, so they live here
// and not in the library headers a firmware includes.
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <fs/BlockDevice.hpp>
#include <fs/log/Flash.hpp>
#include <map>
#include <span>
#include <vector>

namespace fs::test {

/// A RAM disk on the heap: the host tests' device, and a way to look at an image with the host's
/// own tools (`bytes()` is the raw image, as `mkfs.fat` / `mtools` read it from a file).
class RamBlockDevice {
public:
    explicit RamBlockDevice(std::uint32_t blocks) : data_(std::size_t{blocks} * blockBytes) {}

    [[nodiscard]] std::uint32_t blockCount() const {
        return static_cast<std::uint32_t>(data_.size() / blockBytes);
    }

    bool readBlock(std::uint32_t lba,
                   Block         out) {
        ++reads;
        if(lba >= blockCount() || failReads) { return false; }
        std::memcpy(out.data(), data_.data() + std::size_t{lba} * blockBytes, blockBytes);
        return true;
    }

    bool writeBlock(std::uint32_t lba,
                    ConstBlock    in) {
        ++writes;
        if(lba >= blockCount() || failWrites) { return false; }
        if(writesLeft >= 0) {
            if(writesLeft == 0) { return false; }
            --writesLeft;
        }
        std::memcpy(data_.data() + std::size_t{lba} * blockBytes, in.data(), blockBytes);
        return true;
    }

    [[nodiscard]] std::vector<std::byte>& bytes() { return data_; }

    [[nodiscard]] std::vector<std::byte> const& bytes() const { return data_; }

    std::uint64_t reads{};
    std::uint64_t writes{};
    bool          failReads{};
    bool          failWrites{};
    /// >= 0: that many more writes succeed, then every one fails (a card pulled mid-operation).
    std::int64_t writesLeft{-1};

private:
    std::vector<std::byte> data_;
};

static_assert(BlockDevice<RamBlockDevice>);

/// NOR flash in RAM: a program ANDs, an erase sets 0xFF, and the power can be cut in the middle of
/// any operation - the operation then does part of what it was asked (a random prefix of a program,
/// some bits of the byte after it; a random part of an erase, the rest as it was) and every call after
/// it fails until powerOn().
template<std::uint32_t Sector = 4096>
class RamFlash {
public:
    static constexpr std::uint32_t sectorBytes = Sector;

    explicit RamFlash(std::uint32_t sectors)
      : data_(std::size_t{sectors} * Sector,
              std::byte{0xFF})
      , erases_(sectors) {}

    [[nodiscard]] std::uint32_t sectorCount() const {
        return static_cast<std::uint32_t>(erases_.size());
    }

    bool read(std::uint32_t        addr,
              std::span<std::byte> out) {
        if(off_ || std::size_t{addr} + out.size() > data_.size()) { return false; }
        std::memcpy(out.data(), data_.data() + addr, out.size());
        return true;
    }

    bool program(std::uint32_t              addr,
                 std::span<std::byte const> in) {
        if(off_ || std::size_t{addr} + in.size() > data_.size()) { return false; }
        ++programs;
        // a program never crosses a page: what the RP boot ROM's page program and the store agree on
        if(addr / pageBytes != (addr + in.size() - 1U) / pageBytes) { ++pageCrossings; }
        ++pagePrograms[addr / pageBytes];
        auto n = in.size();
        if(cut_()) { n = static_cast<std::size_t>(next_() % (in.size() + 1U)); }
        for(std::size_t i = 0; i < n; ++i) {
            if((in[i] & ~data_[addr + i]) != std::byte{0}) {
                ++overprograms;
            }   // a 0 -> 1 the flash cannot do
            data_[addr + i] &= in[i];
        }
        if(off_) {
            if(n < in.size()) {
                data_[addr + n] &= (in[n] | std::byte{static_cast<std::uint8_t>(next_())});
            }
            return false;
        }
        return true;
    }

    bool erase(std::uint32_t sector) {
        if(off_ || sector >= sectorCount()) { return false; }
        ++erasesDone;
        auto const base = std::size_t{sector} * Sector;
        if(cut_()) {
            // part erased, part as it was, and the byte on the edge anything
            auto const k = static_cast<std::size_t>(next_() % Sector);
            for(std::size_t i = 0; i < k; ++i) { data_[base + i] = std::byte{0xFF}; }
            data_[base + k] = std::byte{static_cast<std::uint8_t>(next_())};
            return false;
        }
        std::memset(data_.data() + base, 0xFF, Sector);
        ++erases_[sector];
        for(std::size_t p = base / pageBytes; p < (base + Sector) / pageBytes; ++p) {
            pagePrograms[p] = 0;
        }
        return true;
    }

    /// The power goes out during the operation after `ops` more have completed (-1: never).
    void cutAfter(std::int64_t ops) { cutIn_ = ops; }

    void powerOn() {
        off_   = false;
        cutIn_ = -1;
    }

    [[nodiscard]] bool off() const { return off_; }

    [[nodiscard]] std::vector<std::uint32_t> const& eraseCounts() const { return erases_; }

    /// The most often any page was programmed since its last erase.
    [[nodiscard]] std::uint32_t maxPagePrograms() const {
        std::uint32_t m = 0;
        for(auto const& [page, n] : pagePrograms) { m = n > m ? n : m; }
        return m;
    }

    static constexpr std::size_t pageBytes = 256;

    std::uint64_t programs{};
    std::uint64_t erasesDone{};
    std::uint64_t overprograms{};    ///< programs that wanted a bit back to 1: a bug in the store
    std::uint64_t pageCrossings{};   ///< programs that spanned two pages: a bug in the store
    std::uint64_t seed{0x243F'6A88'85A3'08D3ULL};

private:
    std::vector<std::byte>               data_;
    std::vector<std::uint32_t>           erases_;
    std::map<std::size_t, std::uint32_t> pagePrograms;
    std::int64_t                         cutIn_{-1};
    bool                                 off_{};

    bool cut_() {
        if(cutIn_ < 0) { return false; }
        if(cutIn_-- == 0) {
            off_ = true;
            return true;
        }
        return false;
    }

    std::uint64_t next_() {
        seed ^= seed << 13U;
        seed ^= seed >> 7U;
        seed ^= seed << 17U;
        return seed;
    }
};

static_assert(fs::log::Flash<RamFlash<>>);

}   // namespace fs::test

#pragma once
// What the FAT code needs of the storage under it: 512-byte blocks by number, read and written
// one at a time, synchronously. An SD card is such a device (the SD protocol's block length is
// 512 bytes for SDHC/SDXC, SD Physical Layer 9.10, 7.2.3), and so is a RAM disk on the host.
//
// Synchronous on purpose: a file system that is a state machine over an asynchronous device is
// a different library. The adapter over kvasir_devices' asynchronous SdCard
// (SPI/SdBlockDevice.hpp) runs the card's handler until the block is done, with a timeout. The
// host tests' RAM disk is test/Ram.hpp.
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <span>

namespace fs {

inline constexpr std::size_t blockBytes = 512;

using Block      = std::span<std::byte, blockBytes>;
using ConstBlock = std::span<std::byte const, blockBytes>;

/// `blockCount()` blocks, numbered from 0; `readBlock`/`writeBlock` return false on any failure
/// of the device (the file system then reports Error::io and keeps nothing it did not write).
template<typename D>
concept BlockDevice = requires(D& d, std::uint32_t lba, Block out, ConstBlock in) {
    { d.blockCount() } -> std::convertible_to<std::uint32_t>;
    { d.readBlock(lba, out) } -> std::same_as<bool>;
    { d.writeBlock(lba, in) } -> std::same_as<bool>;
};

}   // namespace fs

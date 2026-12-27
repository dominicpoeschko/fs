#pragma once
// What the log-structured store needs of its flash: NOR semantics - an erase sets a whole sector to 0xFF,
// a program only turns 1 bits into 0 - over a region of equal sectors, addressed from 0.
//
//   F::sectorBytes              the erase unit (4096 on the RP2040/RP2350's QSPI flash, RP2350 data sheet 5.4.8.10)
//   f.sectorCount()             sectors in the region
//   f.read(addr, out)           any address, any length
//   f.program(addr, in)         any address, any length; the store only programs bytes that are erased
//   f.erase(sector)             one sector to 0xFF
//
// Every call returns false when the flash did not do it.
//
// How often a page is programmed between two erases: the store writes a record in one program per
// flash page it touches (Store.hpp, StageBytes), so a page takes one program for every record that
// starts or ends in it - eight for a page of 32-byte journal entries, two where one record ends and
// the next starts, one for a page inside a long record. A backend whose chip programs whole pages (the
// RP boot ROM's flash_range_program takes nothing smaller than 256 bytes, RP2350 data sheet 5.4.8.11)
// pads with 0xFF, which programs nothing, so every one of those is a program of the same page. What the
// flash chips say about that: the PY25Q128HA recommends "each Page being
// programmed only once" for "the very best performance", allows "from one byte up to a page size in
// each Page programming operation" and defers the rules for several programs of one page to an
// application note that is not on disk (PY25Q128HA data sheet V2.2, 10.30); the W25Q128JV allows a
// partial page program "without having any effect on other bytes within the same page" (8.2.13). Neither
// gives a count. The host tests' flash is test/Ram.hpp.
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <span>

namespace fs::log {

template<typename F>
concept Flash
  = requires(F& f, std::uint32_t addr, std::span<std::byte> out, std::span<std::byte const> in) {
        { F::sectorBytes } -> std::convertible_to<std::uint32_t>;
        { f.sectorCount() } -> std::convertible_to<std::uint32_t>;
        { f.read(addr, out) } -> std::same_as<bool>;
        { f.program(addr, in) } -> std::same_as<bool>;
        { f.erase(addr) } -> std::same_as<bool>;
    };

}   // namespace fs::log

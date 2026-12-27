#pragma once
// The FAT32 on-disk structures, byte by byte. Every offset and constant is from Microsoft's "FAT32
// File System Specification" 1.03 (fatgen103, cited as fatgen:<line> of its Markdown conversion) or, for the
// partition table in front of the volume, edk2's MdePkg/Include/IndustryStandard/Mbr.h
// (edk2 Mbr.h). All of it is little endian (fatgen:140).
#include "../BlockDevice.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string_view>

namespace fs::fat {

// ---- little-endian access ---------------------------------------------------------------------

constexpr std::uint16_t le16(std::span<std::byte const> b,
                             std::size_t                at) {
    return static_cast<std::uint16_t>(std::to_integer<unsigned>(b[at])
                                      | (std::to_integer<unsigned>(b[at + 1]) << 8U));
}

constexpr std::uint32_t le32(std::span<std::byte const> b,
                             std::size_t                at) {
    return static_cast<std::uint32_t>(le16(b, at))
         | (static_cast<std::uint32_t>(le16(b, at + 2)) << 16U);
}

constexpr void put16(std::span<std::byte> b,
                     std::size_t          at,
                     std::uint16_t        v) {
    b[at]     = std::byte{static_cast<std::uint8_t>(v)};
    b[at + 1] = std::byte{static_cast<std::uint8_t>(v >> 8U)};
}

constexpr void put32(std::span<std::byte> b,
                     std::size_t          at,
                     std::uint32_t        v) {
    put16(b, at, static_cast<std::uint16_t>(v));
    put16(b, at + 2, static_cast<std::uint16_t>(v >> 16U));
}

constexpr std::uint8_t u8(std::span<std::byte const> b,
                          std::size_t                at) {
    return std::to_integer<std::uint8_t>(b[at]);
}

// ---- boot sector and BPB (fatgen:186-282) -----------------------------------------------------

namespace Bpb {
    inline constexpr std::size_t jmpBoot    = 0;    // EB ?? 90 or E9 ?? ?? (fatgen:190)
    inline constexpr std::size_t oemName    = 3;    // 8 bytes, "MSWIN4.1" recommended (fatgen:192)
    inline constexpr std::size_t bytsPerSec = 11;   // 512 for maximum compatibility (fatgen:193)
    inline constexpr std::size_t secPerClus = 13;   // power of 2, <= 32 KB a cluster (fatgen:195)
    inline constexpr std::size_t rsvdSecCnt = 14;   // typically 32 on FAT32 (fatgen:196)
    inline constexpr std::size_t numFATs    = 16;   // should be 2 (fatgen:206)
    inline constexpr std::size_t rootEntCnt = 17;   // 0 on FAT32 (fatgen:209)
    inline constexpr std::size_t totSec16   = 19;   // 0 on FAT32 (fatgen:210)
    inline constexpr std::size_t media   = 21;   // 0xF8 fixed; also FAT[0]'s low byte (fatgen:211)
    inline constexpr std::size_t fatSz16 = 22;   // 0 on FAT32 (fatgen:212)
    inline constexpr std::size_t secPerTrk  = 24;
    inline constexpr std::size_t numHeads   = 26;
    inline constexpr std::size_t hiddSec    = 28;   // sectors before the partition (fatgen:215)
    inline constexpr std::size_t totSec32   = 32;
    inline constexpr std::size_t fatSz32    = 36;   // FAT32 from here on (fatgen:249-276)
    inline constexpr std::size_t extFlags   = 40;   // bit 7 = 0: FATs mirrored (fatgen:254-255)
    inline constexpr std::size_t fsVer      = 42;   // 0:0; do not mount anything else (fatgen:256)
    inline constexpr std::size_t rootClus   = 44;
    inline constexpr std::size_t fsInfo     = 48;   // usually 1
    inline constexpr std::size_t bkBootSec  = 50;   // 6 and nothing else (fatgen:259, :575)
    inline constexpr std::size_t drvNum     = 64;
    inline constexpr std::size_t bootSig    = 66;   // 0x29: the next three fields are present
    inline constexpr std::size_t volID      = 67;
    inline constexpr std::size_t volLab     = 71;   // 11 bytes, "NO NAME    " when there is none
    inline constexpr std::size_t filSysType = 82;   // "FAT32   ", informational only (fatgen:276)
    inline constexpr std::size_t signature
      = 510;   // 0x55 0xAA at 510/511 of a 512-byte sector (fatgen:280)
}   // namespace Bpb

// ---- FSInfo (fatgen:544-567) ------------------------------------------------------------------

namespace FsInfo {
    inline constexpr std::size_t   leadSig    = 0;
    inline constexpr std::size_t   strucSig   = 484;
    inline constexpr std::size_t   freeCount  = 488;   // 0xFFFFFFFF = unknown; range-check it
    inline constexpr std::size_t   nxtFree    = 492;   // 0xFFFFFFFF = no hint; check it
    inline constexpr std::size_t   trailSig   = 508;
    inline constexpr std::uint32_t leadValue  = 0x4161'5252;
    inline constexpr std::uint32_t strucValue = 0x6141'7272;
    inline constexpr std::uint32_t trailValue = 0xAA55'0000;
    inline constexpr std::uint32_t unknown    = 0xFFFF'FFFF;
}   // namespace FsInfo

// ---- the FAT itself (fatgen:288-456) ----------------------------------------------------------

inline constexpr std::uint32_t entryMask = 0x0FFF'FFFF;   // a FAT32 entry is 28 bits (fatgen:382)
inline constexpr std::uint32_t free      = 0;
inline constexpr std::uint32_t bad       = 0x0FFF'FFF7;   // fatgen:430
inline constexpr std::uint32_t eocMin    = 0x0FFF'FFF8;   // >= this ends a chain (fatgen:420)
inline constexpr std::uint32_t eoc = 0x0FFF'FFFF;   // what Microsoft's drivers write (fatgen:428)
inline constexpr std::uint32_t firstData = 2;       // the first data cluster (fatgen:290)
/// The FAT32 count-of-clusters floor: fewer is FAT16 (fatgen:352), and a formatter keeps 16 clear
/// of the cut-over (fatgen:356).
inline constexpr std::uint32_t minClusters = 65525;

// ---- directory entries (fatgen:595-706, 736-757) ----------------------------------------------

inline constexpr std::size_t entryBytes      = 32;
inline constexpr std::size_t entriesPerBlock = blockBytes / entryBytes;

namespace Dir {
    inline constexpr std::size_t name = 0;   // 11 bytes, 8 + 3, space padded
    inline constexpr std::size_t attr = 11;
    inline constexpr std::size_t ntRes
      = 12;   // reserved by fatgen (:605); see Names.hpp for what NT/Linux keep here
    inline constexpr std::size_t crtTimeTenth = 13;
    inline constexpr std::size_t crtTime      = 14;
    inline constexpr std::size_t crtDate      = 16;
    inline constexpr std::size_t lstAccDate   = 18;
    inline constexpr std::size_t fstClusHI    = 20;
    inline constexpr std::size_t wrtTime      = 22;
    inline constexpr std::size_t wrtDate      = 24;
    inline constexpr std::size_t fstClusLO    = 26;
    inline constexpr std::size_t fileSize     = 28;

    inline constexpr std::uint8_t freeMark = 0xE5;   // entry free (fatgen:626)
    inline constexpr std::uint8_t endMark  = 0x00;   // free and nothing after it (fatgen:628)
    inline constexpr std::uint8_t kanjiE5
      = 0x05;   // stands for a first character 0xE5 (fatgen:638)
}   // namespace Dir

namespace Attr {
    inline constexpr std::uint8_t readOnly  = 0x01;   // fatgen:600-604
    inline constexpr std::uint8_t hidden    = 0x02;
    inline constexpr std::uint8_t system    = 0x04;
    inline constexpr std::uint8_t volumeId  = 0x08;
    inline constexpr std::uint8_t directory = 0x10;
    inline constexpr std::uint8_t archive   = 0x20;
    inline constexpr std::uint8_t longName  = readOnly | hidden | system | volumeId;   // fatgen:728
    inline constexpr std::uint8_t longNameMask
      = readOnly | hidden | system | volumeId | directory | archive;   // fatgen:732
}   // namespace Attr

namespace Ldir {
    inline constexpr std::size_t  ord           = 0;
    inline constexpr std::size_t  name1         = 1;   // characters 1-5
    inline constexpr std::size_t  attr          = 11;
    inline constexpr std::size_t  type          = 12;   // 0 = part of a long name
    inline constexpr std::size_t  chksum        = 13;
    inline constexpr std::size_t  name2         = 14;   // characters 6-11
    inline constexpr std::size_t  fstClusLO     = 26;   // must be 0
    inline constexpr std::size_t  name3         = 28;   // characters 12-13
    inline constexpr std::uint8_t lastLongEntry = 0x40;
    inline constexpr std::size_t  charsPerEntry = 13;
    inline constexpr std::size_t  maxChars      = 255;   // fatgen:835
    /// Where in an entry its 13 UCS-2 characters sit.
    inline constexpr std::array<std::size_t, charsPerEntry>
      charOffsets{1, 3, 5, 7, 9, 14, 16, 18, 20, 22, 24, 28, 30};
}   // namespace Ldir

/// A directory holds at most 65 536 entries, 2 MB (fatgen:1013-1025).
inline constexpr std::uint32_t maxDirEntries = 65536;

/// The long-name set's checksum of the 11-byte short name (fatgen:798).
constexpr std::uint8_t shortNameChecksum(std::span<std::byte const,
                                                   11> name) {
    std::uint8_t sum = 0;
    for(auto const b : name) {
        sum = static_cast<std::uint8_t>(((sum & 1U) != 0 ? 0x80U : 0U) + (sum >> 1U)
                                        + std::to_integer<unsigned>(b));
    }
    return sum;
}

// ---- dates and times (fatgen:700-714) ---------------------------------------------------------

struct DateTime {
    std::uint16_t year{1980};   // 1980..2107
    std::uint8_t  month{1};     // 1..12
    std::uint8_t  day{1};       // 1..31
    std::uint8_t  hour{};
    std::uint8_t  minute{};
    std::uint8_t  second{};   // stored with 2 s granularity

    constexpr bool operator==(DateTime const&) const = default;
};

constexpr std::uint16_t fatDate(DateTime const& t) {
    auto const y = t.year < 1980 ? 0U : (t.year > 2107 ? 127U : t.year - 1980U);
    return static_cast<std::uint16_t>((y << 9U) | ((t.month & 0x0FU) << 5U) | (t.day & 0x1FU));
}

constexpr std::uint16_t fatTime(DateTime const& t) {
    return static_cast<std::uint16_t>(((t.hour & 0x1FU) << 11U) | ((t.minute & 0x3FU) << 5U)
                                      | ((t.second / 2U) & 0x1FU));
}

constexpr DateTime fromFat(std::uint16_t date,
                           std::uint16_t time) {
    return DateTime{.year   = static_cast<std::uint16_t>(1980U + (date >> 9U)),
                    .month  = static_cast<std::uint8_t>((date >> 5U) & 0x0FU),
                    .day    = static_cast<std::uint8_t>(date & 0x1FU),
                    .hour   = static_cast<std::uint8_t>(time >> 11U),
                    .minute = static_cast<std::uint8_t>((time >> 5U) & 0x3FU),
                    .second = static_cast<std::uint8_t>((time & 0x1FU) * 2U)};
}

static_assert(fromFat(fatDate({2026,
                               9,
                               26,
                               7,
                               30,
                               58}),
                      fatTime({2026,
                               9,
                               26,
                               7,
                               30,
                               58}))
              == DateTime{2026,
                          9,
                          26,
                          7,
                          30,
                          58});

// ---- the legacy MBR in front of a partitioned card (edk2 Mbr.h) -------------------------------

namespace Mbr {
    inline constexpr std::size_t partitions = 446;   // 440 boot code + 4 disk signature + 2 (Mbr.h)
    inline constexpr std::size_t entryBytes = 16;
    inline constexpr std::size_t bootIndicator = 0;
    inline constexpr std::size_t startChs      = 1;   // head, sector, track
    inline constexpr std::size_t osIndicator   = 4;
    inline constexpr std::size_t endChs        = 5;
    inline constexpr std::size_t startingLba   = 8;
    inline constexpr std::size_t sizeInLba     = 12;
    inline constexpr std::size_t diskSignature = 440;
    /// "W95 FAT32 (LBA)" (util-linux, its DOS partition type list).
    inline constexpr std::uint8_t fat32Lba      = 0x0C;
    inline constexpr std::uint8_t fat32Chs      = 0x0B;
    inline constexpr std::uint8_t protectiveGpt = 0xEE;   // PMBR_GPT_PARTITION (Mbr.h)
}   // namespace Mbr

}   // namespace fs::fat

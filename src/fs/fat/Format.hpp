#pragma once
// Making a FAT32 volume: the "format" step, as Microsoft's own formatter does it (fatgen:458-538), with
// the layout an SD card wants.
//
// - By default the card gets an MBR with one partition of type 0x0C (W95 FAT32 LBA) that starts on an
//   allocation-unit boundary, and the data region (cluster 2) starts on one too, so every cluster lies
//   inside one AU. The AU is at most 4 MB for cards up to 32 GB and at most 64 MB above (SD Physical
//   Layer 9.10, 4.10.2.4 / Table 4-48); the boundary used is that maximum unless `alignBlocks` says
//   otherwise. The SD Association's File System Specification, which says this for SD cards, is not
//   public any more.
// - Cluster size from fatgen's DskTableFAT32 (fatgen:526), the FAT size from its "clever arithmetic"
//   (fatgen:536), 32 reserved sectors, two mirrored FATs, the root directory in cluster 2, FSInfo in
//   sector 1 and the boot record's backup in sectors 6-8 (fatgen:571-577).
// - The FATs are padded so the data region lands on the boundary: fatgen allows a FAT larger than it
//   needs to be and asks that the extra sectors be zeroed (fatgen:456), which they are.
#include "../BlockDevice.hpp"
#include "../Error.hpp"
#include "Layout.hpp"
#include "Names.hpp"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string_view>

namespace fs::fat {

struct FormatOptions {
    /// Up to 11 characters for BS_VolLab and the root's volume-label entry; "NO NAME" = none (fatgen:236).
    std::string_view label{"NO NAME"};
    std::uint32_t    volumeId{
      0x2026'0926};   ///< BS_VolID; a real formatter mixes in the date (fatgen:235)
    /// Blocks between allocation-unit boundaries; 0 = the SD maximum AU for the card's size (Table 4-48).
    std::uint32_t alignBlocks{};
    /// Sectors per cluster; 0 = fatgen's table (fatgen:526).
    std::uint8_t sectorsPerCluster{};
    /// false: the volume starts at block 0 with no partition table ("superfloppy"), as some cameras do.
    bool partition{true};
};

/// What format() laid out; also what a test compares against.
struct Geometry {
    std::uint32_t partitionStart{};   ///< BPB_HiddSec
    std::uint32_t totalSectors{};     ///< BPB_TotSec32
    std::uint16_t reservedSectors{};
    std::uint32_t fatSectors{};   ///< one FAT
    std::uint8_t  sectorsPerCluster{};
    std::uint32_t clusters{};   ///< CountofClusters (fatgen:344)

    [[nodiscard]] constexpr std::uint32_t
    firstDataSector() const {   // fatgen:308, relative to the volume
        return reservedSectors + 2U * fatSectors;
    }
};

namespace Detail {
    /// SD Physical Layer 9.10, Table 4-48: the largest AU a card of this size may have, in blocks.
    constexpr std::uint32_t sdMaxAu(std::uint32_t blocks) {
        constexpr std::uint32_t blocksPerMb = 2048;   // blocks
        auto const              mb          = blocks / blocksPerMb;
        if(mb <= 64) { return blocksPerMb / 2; }
        if(mb <= 256) { return blocksPerMb; }
        if(mb <= 512) { return 2 * blocksPerMb; }
        if(mb <= 32U * 1024U) { return 4 * blocksPerMb; }
        return 64 * blocksPerMb;
    }

    /// DskTableFAT32 (fatgen:526): the first entry whose DiskSize is >= the volume's sectors.
    constexpr std::uint8_t fatgenSecPerClus(std::uint32_t sectors) {
        if(sectors <= 66'600U) { return 0; }   // "the 0 value ... trips an error"
        if(sectors <= 532'480U) { return 1; }
        if(sectors <= 16'777'216U) { return 8; }
        if(sectors <= 33'554'432U) { return 16; }
        if(sectors <= 67'108'864U) { return 32; }
        return 64;
    }

    /// fatgen:536 for FAT32: never too small, occasionally up to 8 sectors too large.
    constexpr std::uint32_t fatgenFatSize(std::uint32_t sectors,
                                          std::uint32_t reserved,
                                          std::uint32_t secPerClus) {
        auto const tmp1 = sectors - reserved;   // RootDirSectors is 0 on FAT32
        auto const tmp2 = ((256U * secPerClus) + 2U) / 2U;
        return (tmp1 + (tmp2 - 1U)) / tmp2;
    }

    constexpr Result<Geometry> plan(std::uint32_t        deviceBlocks,
                                    FormatOptions const& o) {
        auto const align = o.alignBlocks != 0 ? o.alignBlocks : sdMaxAu(deviceBlocks);
        Geometry   g{};
        g.partitionStart = o.partition ? align : 0U;
        if(deviceBlocks <= g.partitionStart) { return std::unexpected(Error::noSpace); }
        g.totalSectors = deviceBlocks - g.partitionStart;
        g.sectorsPerCluster
          = o.sectorsPerCluster != 0 ? o.sectorsPerCluster : fatgenSecPerClus(g.totalSectors);
        auto const spc = g.sectorsPerCluster;
        if(spc == 0 || spc > 64 || (spc & (spc - 1U)) != 0) {
            return std::unexpected(
              Error::unsupported);   // too small for FAT32, or a cluster over 32 KB (fatgen:195)
        }
        g.reservedSectors = 32;
        g.fatSectors      = fatgenFatSize(g.totalSectors, g.reservedSectors, spc);
        // Grow the FATs until cluster 2 sits on the boundary (both FATs grow, so the step is 2).
        auto const dataStart = g.partitionStart + g.firstDataSector();
        auto const rem       = (align - dataStart % align) % align;
        if(rem % 2U != 0) {
            return std::unexpected(Error::invalid);
        }   // an odd boundary: not an AU
        g.fatSectors += rem / 2U;
        if(g.firstDataSector() >= g.totalSectors) { return std::unexpected(Error::noSpace); }
        g.clusters = (g.totalSectors - g.firstDataSector()) / spc;   // rounds down (fatgen:346)
        // FAT32 and at least 16 clear of the FAT16 cut-over (fatgen:352, :356); no allocatable
        // cluster may be 0x0FFFFFF7 (fatgen:432); the FAT must hold an entry for every cluster.
        if(g.clusters < minClusters + 16U) { return std::unexpected(Error::unsupported); }
        if(g.clusters + 1U >= bad) { return std::unexpected(Error::unsupported); }
        if(std::uint64_t{g.fatSectors} * (blockBytes / 4U) < std::uint64_t{g.clusters} + 2U) {
            return std::unexpected(Error::invalid);
        }
        return g;
    }
}   // namespace Detail

/// Writes a new, empty FAT32 volume over whatever `dev` held. Everything the volume's structures
/// cover is written: the MBR, the reserved region, both FATs in full and the root cluster.
template<BlockDevice Dev>
Result<Geometry> format(Dev&                 dev,
                        FormatOptions const& o = {}) {
    std::array<std::byte, blockBytes> b{};
    auto const                        g = Detail::plan(dev.blockCount(), o);
    if(!g) { return g; }
    auto const write = [&](std::uint32_t lba) -> Result<> {
        if(!dev.writeBlock(lba, Block{b})) { return std::unexpected(Error::io); }
        return {};
    };
    auto const zero = [&] { b.fill(std::byte{0}); };

    // the label as 11 bytes, upper case and space padded; any character a short name cannot hold is refused
    std::array<std::byte, 11> label{};
    label.fill(std::byte{' '});
    if(o.label.size() > 11) { return std::unexpected(Error::nameInvalid); }
    for(std::size_t i = 0; i < o.label.size(); ++i) {
        auto const c = names::upper(o.label[i]);
        if(c != ' ' && !names::shortChar(c)) { return std::unexpected(Error::nameInvalid); }
        label[i] = std::byte{static_cast<std::uint8_t>(c)};
    }
    bool const hasLabel = o.label != "NO NAME" && !o.label.empty();

    // ---- MBR (edk2 Mbr.h) ----
    if(o.partition) {
        zero();
        put32(b, Mbr::diskSignature, o.volumeId);
        auto const e              = Mbr::partitions;
        b[e + Mbr::bootIndicator] = std::byte{0x00};
        // CHS fields: 0xFE 0xFF 0xFF, the "beyond what CHS can say" value partitioning tools write
        // (not from a spec here; everything since 1998 reads the LBA fields, as edk2 does).
        for(auto const at : {Mbr::startChs, Mbr::endChs}) {
            b[e + at]     = std::byte{0xFE};
            b[e + at + 1] = std::byte{0xFF};
            b[e + at + 2] = std::byte{0xFF};
        }
        b[e + Mbr::osIndicator] = std::byte{Mbr::fat32Lba};
        put32(b, e + Mbr::startingLba, g->partitionStart);
        put32(b, e + Mbr::sizeInLba, g->totalSectors);
        put16(b, Bpb::signature, 0xAA55);
        if(auto r = write(0); !r) { return std::unexpected(r.error()); }
    }

    auto const vol = g->partitionStart;

    // ---- boot sector (fatgen:186-282) ----
    auto const bootSector = [&] {
        zero();
        b[0] = std::byte{0xEB};   // jmp short past the BPB, nop (fatgen:190)
        b[1] = std::byte{0x58};
        b[2] = std::byte{0x90};
        constexpr std::string_view oem = "MSWIN4.1";   // fatgen:192
        for(std::size_t i = 0; i < 8; ++i) {
            b[Bpb::oemName + i] = std::byte{static_cast<std::uint8_t>(oem[i])};
        }
        put16(b, Bpb::bytsPerSec, blockBytes);
        b[Bpb::secPerClus] = std::byte{g->sectorsPerCluster};
        put16(b, Bpb::rsvdSecCnt, g->reservedSectors);
        b[Bpb::numFATs] = std::byte{2};
        put16(b, Bpb::rootEntCnt, 0);
        put16(b, Bpb::totSec16, 0);
        b[Bpb::media] = std::byte{0xF8};
        put16(b, Bpb::fatSz16, 0);
        put16(b, Bpb::secPerTrk, 63);   // geometry for INT 13h only (fatgen:213-214)
        put16(b, Bpb::numHeads, 255);
        put32(b, Bpb::hiddSec, vol);
        put32(b, Bpb::totSec32, g->totalSectors);
        put32(b, Bpb::fatSz32, g->fatSectors);
        put16(b, Bpb::extFlags, 0);   // mirrored
        put16(b, Bpb::fsVer, 0);
        put32(b, Bpb::rootClus, firstData);
        put16(b, Bpb::fsInfo, 1);
        put16(b, Bpb::bkBootSec, 6);
        b[Bpb::drvNum]  = std::byte{0x80};
        b[Bpb::bootSig] = std::byte{0x29};
        put32(b, Bpb::volID, o.volumeId);
        for(std::size_t i = 0; i < 11; ++i) {
            b[Bpb::volLab + i]
              = hasLabel ? label[i] : std::byte{static_cast<std::uint8_t>("NO NAME    "[i])};
        }
        constexpr std::string_view type = "FAT32   ";
        for(std::size_t i = 0; i < 8; ++i) {
            b[Bpb::filSysType + i] = std::byte{static_cast<std::uint8_t>(type[i])};
        }
        put16(b, Bpb::signature, 0xAA55);
    };
    auto const fsInfo = [&] {
        zero();
        put32(b, FsInfo::leadSig, FsInfo::leadValue);
        put32(b, FsInfo::strucSig, FsInfo::strucValue);
        put32(b, FsInfo::freeCount, g->clusters - 1U);   // the root directory has cluster 2
        put32(b, FsInfo::nxtFree, firstData + 1U);
        put32(b, FsInfo::trailSig, FsInfo::trailValue);
    };
    // The whole reserved region: sectors 0-2 and their backup 6-8, everything else zeroed.
    for(std::uint32_t s = 0; s < g->reservedSectors; ++s) {
        switch(s) {
        case 0:
        case 6: bootSector(); break;
        case 1:
        case 7: fsInfo(); break;
        case 2:
        case 8:
            zero();   // the third sector of the boot record: only the signature (fatgen:577)
            put16(b, Bpb::signature, 0xAA55);
            break;
        default: zero(); break;
        }
        if(auto r = write(vol + s); !r) { return std::unexpected(r.error()); }
    }

    // ---- both FATs: FAT[0] = media | 0x0FFFFF00, FAT[1] = EOC with the clean bits, FAT[2] = the root (fatgen:436) ----
    for(std::uint32_t f = 0; f < 2; ++f) {
        auto const first = vol + g->reservedSectors + f * g->fatSectors;
        for(std::uint32_t s = 0; s < g->fatSectors; ++s) {
            zero();
            if(s == 0) {
                put32(b, 0, 0x0FFF'FFF8U);
                put32(b, 4, eoc);
                put32(b, 8, eoc);
            }
            if(auto r = write(first + s); !r) { return std::unexpected(r.error()); }
        }
    }

    // ---- the root directory: one zeroed cluster, the label entry first if there is a label ----
    auto const root = vol + g->firstDataSector();
    for(std::uint32_t s = 0; s < g->sectorsPerCluster; ++s) {
        zero();
        if(s == 0 && hasLabel) {
            for(std::size_t i = 0; i < 11; ++i) { b[Dir::name + i] = label[i]; }
            b[Dir::attr] = std::byte{Attr::volumeId};
        }
        if(auto r = write(root + s); !r) { return std::unexpected(r.error()); }
    }
    return g;
}

}   // namespace fs::fat

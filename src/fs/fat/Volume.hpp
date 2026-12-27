#pragma once
// A mounted FAT32 volume: files, directories, long names. No allocation, no exceptions; two 512-byte
// block caches (one for the FAT, one for directory and partial data blocks) and a small table of open
// files are all the state there is. Whole blocks of file data go straight between the caller's buffer
// and the device.
//
// What it follows (fatgen = the FAT32 File System Specification 1.03, see Layout.hpp):
// - the FAT32 BPB and nothing else: a volume with fewer than 65 525 clusters is FAT16 by definition
//   (fatgen:352) and refused as Error::unsupported, as is BPB_FSVer != 0 (fatgen:256) and a sector size
//   other than 512;
// - FAT entries are 28 bits, the top 4 kept as found (fatgen:380-384); every FAT copy is written when
//   BPB_ExtFlags says they are mirrored, only the active one when it does not (fatgen:254);
// - FSInfo's free count and next-free hint are range-checked and kept up to date (fatgen:551-552);
// - long names: a set is taken only when its ordinals run N|0x40 ... 1 and every checksum matches the
//   short entry after it, else the entries are orphans and ignored (fatgen:778-788); new names get long
//   entries unless they are already exact upper-case 8.3, and a short alias made by the basis-name and
//   numeric-tail algorithms (fatgen:869-933);
// - a directory never grows past 65 536 entries (fatgen:1013), a file never past 4 GB - 1 (fatgen:1011);
// - "." and ".." in every directory but the root, ".." = 0 for a parent that is the root (fatgen:676-694).
//
// Not done: FAT12/FAT16, exFAT, sector sizes above 512, the "dirty volume" bits in FAT[1], and more than
// one open handle on a file.
#include "../BlockDevice.hpp"
#include "../Error.hpp"
#include "../Lifetimebound.hpp"
#include "Layout.hpp"
#include "Names.hpp"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <optional>
#include <span>
#include <string_view>
#include <type_traits>

namespace fs::fat {

enum class Mode : std::uint8_t {
    none      = 0x00,   ///< no access: the mode of a free slot
    read      = 0x01,
    write     = 0x02,
    create    = 0x04,   ///< make the file if it is not there
    truncate  = 0x08,   ///< cut an existing file to 0 bytes
    append    = 0x10,   ///< every write goes to the end
    exclusive = 0x20,   ///< with create: fail with Error::exists if it is there
};

constexpr Mode operator|(Mode a,
                         Mode b) {
    return static_cast<Mode>(static_cast<std::uint8_t>(a) | static_cast<std::uint8_t>(b));
}

constexpr bool has(Mode m,
                   Mode f) {
    return (static_cast<std::uint8_t>(m) & static_cast<std::uint8_t>(f)) != 0;
}

/// fopen's modes, for reading: "r", "w" (create + truncate), "a" (create + append), "r+".
namespace Open {
    inline constexpr Mode read      = Mode::read;
    inline constexpr Mode write     = Mode::write | Mode::create | Mode::truncate;
    inline constexpr Mode append    = Mode::write | Mode::create | Mode::append;
    inline constexpr Mode readWrite = Mode::read | Mode::write;
}   // namespace Open

struct VolumeDefaults {
    /// Files open at once (each costs ~40 bytes).
    static constexpr std::size_t maxOpenFiles = 4;
};

/// A file as open(), read(), write() know it. A handle stays tied to the one open: after close()
/// it is refused (Error::badHandle) even when its slot has been reused.
struct File {
    std::uint8_t slot{0xFF};
    std::uint8_t gen{};
};

struct Stat {
    std::uint32_t size{};
    bool          directory{};
    std::uint8_t  attributes{};
    DateTime      modified{};
    std::uint32_t firstCluster{};
};

/// One name in a directory, as readDir() hands it out; the name is UTF-8.
struct DirEntry {
    std::array<char, Ldir::maxChars * 3> nameBuf{};
    std::size_t                          nameLen{};
    std::uint32_t                        size{};
    bool                                 directory{};
    std::uint8_t                         attributes{};
    DateTime                             modified{};

    [[nodiscard]] std::string_view name() const { return {nameBuf.data(), nameLen}; }
};

/// Where readDir() is in a directory. Plain data: any number of them, none needs closing.
struct DirCursor {
    std::uint32_t first{};   ///< the directory's first cluster
    std::uint32_t index{};   ///< the next entry to look at
    std::uint32_t
      cluster{};   ///< the cluster number `clusterIdx` of the directory's chain, 0 = not known
    std::uint32_t clusterIdx{};
    bool          done{};
};

template<BlockDevice Dev, typename Config = VolumeDefaults>
class Volume {
public:
    using Clock = DateTime (*)();

    explicit Volume(Dev& dev FS_LIFETIMEBOUND) : dev_{dev} {}

    Volume(Volume const&)            = delete;
    Volume& operator=(Volume const&) = delete;

    /// Timestamps for new and written files; without one, 1980-01-01 00:00:00 (FAT's epoch).
    void setClock(Clock c) { clock_ = c; }

    // ---- mounting ----------------------------------------------------------------------------

    Result<> mount() {
        if(mounted_) { return std::unexpected(Error::busy); }
        fat_  = {};
        data_ = {};
        std::array<std::byte, blockBytes> b{};
        if(!dev_.readBlock(0, Block{b})) { return std::unexpected(Error::io); }
        std::uint32_t part = 0;
        if(!looksLikeBpb(b)) {
            // an MBR: the first partition of a FAT32 type (edk2 Mbr.h; 0x0B/0x0C, util-linux's table)
            if(le16(b, Bpb::signature) != 0xAA55) { return std::unexpected(Error::notFormatted); }
            bool found = false;
            for(std::size_t i = 0; i < 4 && !found; ++i) {
                auto const e    = Mbr::partitions + i * Mbr::entryBytes;
                auto const type = u8(b, e + Mbr::osIndicator);
                if(type == Mbr::protectiveGpt) {
                    return std::unexpected(Error::unsupported);   // a GPT-partitioned card
                }
                if((type == Mbr::fat32Lba || type == Mbr::fat32Chs)
                   && le32(b, e + Mbr::sizeInLba) != 0)
                {
                    part  = le32(b, e + Mbr::startingLba);
                    found = true;
                }
            }
            if(!found) { return std::unexpected(Error::notFormatted); }
            if(!dev_.readBlock(part, Block{b})) { return std::unexpected(Error::io); }
            if(!looksLikeBpb(b)) { return std::unexpected(Error::notFormatted); }
        }
        if(le16(b, Bpb::bytsPerSec) != blockBytes) { return std::unexpected(Error::unsupported); }
        if(le16(b, Bpb::fatSz16) != 0 || le16(b, Bpb::rootEntCnt) != 0) {
            return std::unexpected(Error::unsupported);
        }
        if(le16(b, Bpb::fsVer) != 0) { return std::unexpected(Error::unsupported); }
        auto const rsvd    = le16(b, Bpb::rsvdSecCnt);
        auto const numFats = u8(b, Bpb::numFATs);
        auto const fatSz   = le32(b, Bpb::fatSz32);
        auto const spc     = u8(b, Bpb::secPerClus);
        auto const totSec
          = le16(b, Bpb::totSec16) != 0 ? le16(b, Bpb::totSec16) : le32(b, Bpb::totSec32);
        auto const meta = std::uint64_t{rsvd} + std::uint64_t{numFats} * fatSz;
        if(numFats == 0 || fatSz == 0 || meta >= totSec) { return std::unexpected(Error::corrupt); }
        if(std::uint64_t{part} + totSec > dev_.blockCount()) {
            return std::unexpected(Error::corrupt);   // past the end of the device (fatgen:286)
        }
        auto const clusters = static_cast<std::uint32_t>((totSec - meta) / spc);   // fatgen:334-344
        if(clusters < minClusters) {
            return std::unexpected(Error::unsupported);
        }   // FAT12/16 (fatgen:352)
        if(std::uint64_t{fatSz} * (blockBytes / 4U) < std::uint64_t{clusters} + 2U) {
            return std::unexpected(Error::corrupt);
        }
        auto const ext = le16(b, Bpb::extFlags);
        part_          = part;
        numFats_       = numFats;
        fatSz_         = fatSz;
        spc_           = spc;
        clusters_      = clusters;
        mirrored_      = (ext & 0x80U) == 0;
        activeFat_     = mirrored_ ? 0U : (ext & 0x0FU);
        if(activeFat_ >= numFats_) { return std::unexpected(Error::corrupt); }
        fatStart_  = part + rsvd;
        dataStart_ = static_cast<std::uint32_t>(part + meta);
        rootClus_  = le32(b, Bpb::rootClus);
        if(!validCluster(rootClus_)) { return std::unexpected(Error::corrupt); }
        std::memcpy(label_.data(), b.data() + Bpb::volLab, label_.size());

        // FSInfo (fatgen:551-552): numbers taken only when both signatures are there and they are in range
        freeCount_     = FsInfo::unknown;
        nextFree_      = firstData;
        fsInfoLba_     = 0;
        auto const fsi = le16(b, Bpb::fsInfo);
        if(fsi != 0 && fsi < rsvd) {
            if(!dev_.readBlock(part + fsi, Block{b})) { return std::unexpected(Error::io); }
            if(le32(b, FsInfo::leadSig) == FsInfo::leadValue
               && le32(b, FsInfo::strucSig) == FsInfo::strucValue
               && le32(b, FsInfo::trailSig) == FsInfo::trailValue)
            {
                fsInfoLba_       = part + fsi;
                auto const count = le32(b, FsInfo::freeCount);
                auto const next  = le32(b, FsInfo::nxtFree);
                freeCount_       = count <= clusters_ ? count : FsInfo::unknown;
                nextFree_        = validCluster(next) ? next : firstData;
            }
        }
        freeCountExact_ = false;   // FSInfo's count "is not necessarily correct" (fatgen:551)
        fsInfoDirty_    = false;
        files_          = {};
        mounted_        = true;
        return {};
    }

    /// Writes everything back, closes every file.
    Result<> unmount() {
        if(!mounted_) { return {}; }
        auto r = sync();
        for(auto& f : files_) { f.used = false; }
        mounted_ = false;
        return r;
    }

    [[nodiscard]] bool mounted() const { return mounted_; }

    /// Every open file's directory entry, both caches and FSInfo on the device.
    Result<> sync() {
        if(!mounted_) { return std::unexpected(Error::busy); }
        for(std::size_t i = 0; i < files_.size(); ++i) {
            if(files_[i].used) {
                if(auto r = writeEntry_(files_[i]); !r) { return r; }
            }
        }
        return flushAll_();
    }

    // ---- facts -------------------------------------------------------------------------------

    [[nodiscard]] std::uint32_t clusterBytes() const { return std::uint32_t{spc_} * blockBytes; }

    [[nodiscard]] std::uint32_t clusterCount() const { return clusters_; }

    [[nodiscard]] std::uint32_t partitionStart() const { return part_; }

    /// BS_VolLab as it is on the disk, space padded.
    [[nodiscard]] std::string_view label() const {
        return {reinterpret_cast<char const*>(label_.data()), label_.size()};
    }

    /// Free space from FSInfo's count, counted from the FAT if it was not known.
    Result<std::uint64_t> freeBytes() {
        if(!mounted_) { return std::unexpected(Error::busy); }
        if(freeCount_ == FsInfo::unknown) {
            if(auto r = countFreeClusters(); !r) { return std::unexpected(r.error()); }
        }
        return std::uint64_t{freeCount_} * clusterBytes();
    }

    /// Counts the free clusters by reading the whole FAT (one block per 128 clusters), and puts the
    /// result into FSInfo.
    Result<std::uint32_t> countFreeClusters() {
        if(!mounted_) { return std::unexpected(Error::busy); }
        std::uint32_t n = 0;
        for(std::uint32_t c = firstData; c <= clusters_ + 1U; ++c) {
            auto const v = fatGet_(c);
            if(!v) { return std::unexpected(v.error()); }
            n += *v == free ? 1U : 0U;
        }
        freeCount_      = n;
        freeCountExact_ = true;
        fsInfoDirty_    = true;
        return n;
    }

    // ---- files -------------------------------------------------------------------------------

    Result<File> open(std::string_view path,
                      Mode             mode) {
        if(!mounted_) { return std::unexpected(Error::busy); }
        if(!has(mode, Mode::read) && !has(mode, Mode::write)) {
            return std::unexpected(Error::invalid);
        }
        auto const slot = freeSlot_();
        if(!slot) { return std::unexpected(Error::tooManyOpen); }
        auto loc = locate_(path);
        if(!loc) { return std::unexpected(loc.error()); }
        if(loc->isRoot) { return std::unexpected(Error::isDirectory); }
        OpenFile f{};
        if(loc->found) {
            if(has(mode, Mode::create) && has(mode, Mode::exclusive)) {
                return std::unexpected(Error::exists);
            }
            auto const attr = u8(loc->entry, Dir::attr);
            if((attr & Attr::directory) != 0) { return std::unexpected(Error::isDirectory); }
            if(has(mode, Mode::write) && (attr & Attr::readOnly) != 0) {
                return std::unexpected(Error::readOnly);
            }
            f.entryLba = loc->shortLba;
            f.entryOff = loc->shortOff;
            f.first    = entryCluster(loc->entry);
            f.size     = le32(loc->entry, Dir::fileSize);
            for(auto const& o : files_) {
                if(o.used && o.entryLba == f.entryLba && o.entryOff == f.entryOff) {
                    return std::unexpected(Error::busy);
                }
            }
        } else {
            if(!has(mode, Mode::create) || !has(mode, Mode::write)) {
                return std::unexpected(Error::notFound);
            }
            auto made = createEntry_(loc->parent, loc->name, Attr::archive, 0, 0);
            if(!made) { return std::unexpected(made.error()); }
            f.entryLba = made->lba;
            f.entryOff = made->off;
        }
        f.mode = mode;
        if(has(mode, Mode::write) && has(mode, Mode::truncate) && (f.size != 0 || f.first != 0)) {
            if(auto r = freeChain_(f.first); !r) { return std::unexpected(r.error()); }
            f.first = 0;
            f.size  = 0;
            f.dirty = true;
        }
        f.used        = true;
        f.gen         = static_cast<std::uint8_t>(files_[*slot].gen + 1U);
        files_[*slot] = f;
        return File{static_cast<std::uint8_t>(*slot), f.gen};
    }

    Result<std::size_t> read(File                 h,
                             std::span<std::byte> out) {
        auto* f = file_(h);
        if(f == nullptr) { return std::unexpected(Error::badHandle); }
        if(!has(f->mode, Mode::read)) { return std::unexpected(Error::invalid); }
        std::size_t done = 0;
        while(done < out.size() && f->pos < f->size) {
            auto const lba = blockAt_(*f, false);
            if(!lba) { return std::unexpected(lba.error()); }
            auto const off   = f->pos % blockBytes;
            auto const chunk = std::min<std::size_t>(
              {blockBytes - off, out.size() - done, std::size_t{f->size - f->pos}});
            if(off == 0 && chunk == blockBytes && data_.lba != *lba) {
                if(!dev_.readBlock(*lba, Block{out.subspan(done, blockBytes)})) {
                    return std::unexpected(Error::io);
                }
            } else {
                auto blk = load_(data_, *lba, false);
                if(!blk) { return std::unexpected(blk.error()); }
                std::memcpy(out.data() + done, blk->data() + off, chunk);
            }
            done += chunk;
            f->pos += static_cast<std::uint32_t>(chunk);
        }
        return done;
    }

    Result<std::size_t> write(File                       h,
                              std::span<std::byte const> in) {
        auto* f = file_(h);
        if(f == nullptr) { return std::unexpected(Error::badHandle); }
        if(!has(f->mode, Mode::write)) { return std::unexpected(Error::readOnly); }
        if(has(f->mode, Mode::append)) { f->pos = f->size; }
        if(std::uint64_t{f->pos} + in.size() > maxFileSize) {
            return std::unexpected(Error::tooLarge);
        }
        std::size_t done = 0;
        while(done < in.size()) {
            auto const lba = blockAt_(*f, true);
            if(!lba) {
                if(done != 0 && lba.error() == Error::noSpace) {
                    break;
                }   // a short write, as write(2)
                return std::unexpected(lba.error());
            }
            auto const off   = f->pos % blockBytes;
            auto const chunk = std::min<std::size_t>(blockBytes - off, in.size() - done);
            if(off == 0 && chunk == blockBytes) {
                if(data_.lba == *lba) { data_ = {}; }   // superseded whole
                if(!dev_.writeBlock(*lba, ConstBlock{in.subspan(done, blockBytes)})) {
                    return std::unexpected(Error::io);
                }
            } else {
                // A block past the old end holds nothing worth reading.
                bool const fresh = f->pos - off >= f->size;
                auto       blk   = load_(data_, *lba, fresh);
                if(!blk) { return std::unexpected(blk.error()); }
                std::memcpy(blk->data() + off, in.data() + done, chunk);
                data_.dirty = true;
            }
            done += chunk;
            f->pos += static_cast<std::uint32_t>(chunk);
            if(f->pos > f->size) { f->size = f->pos; }
            f->dirty = true;
        }
        return done;
    }

    /// To `pos`, which may not be past the end.
    Result<> seek(File          h,
                  std::uint32_t pos) {
        auto* f = file_(h);
        if(f == nullptr) { return std::unexpected(Error::badHandle); }
        if(pos > f->size) { return std::unexpected(Error::tooLarge); }
        f->pos = pos;
        return {};
    }

    [[nodiscard]] Result<std::uint32_t> tell(File h) const {
        auto const* f = file_(h);
        if(f == nullptr) { return std::unexpected(Error::badHandle); }
        return f->pos;
    }

    [[nodiscard]] Result<std::uint32_t> size(File h) const {
        auto const* f = file_(h);
        if(f == nullptr) { return std::unexpected(Error::badHandle); }
        return f->size;
    }

    /// Cuts the file at its position, freeing the clusters past it.
    Result<> truncate(File h) {
        auto* f = file_(h);
        if(f == nullptr) { return std::unexpected(Error::badHandle); }
        if(!has(f->mode, Mode::write)) { return std::unexpected(Error::readOnly); }
        auto const keep = (f->pos + clusterBytes() - 1U) / clusterBytes();   // clusters to keep
        if(keep == 0) {
            if(auto r = freeChain_(f->first); !r) { return r; }
            f->first = 0;
        } else {
            auto c = f->first;
            for(std::uint32_t i = 1; i < keep; ++i) {
                auto n = next_(c);
                if(!n) { return std::unexpected(n.error()); }
                if(*n == 0) { return std::unexpected(Error::corrupt); }
                c = *n;
            }
            auto rest = next_(c);
            if(!rest) { return std::unexpected(rest.error()); }
            if(auto r = fatSet_(c, eoc); !r) { return r; }
            if(*rest != 0) {
                if(auto r = freeChain_(*rest); !r) { return r; }
            }
        }
        f->size    = f->pos;
        f->cluster = 0;
        f->dirty   = true;
        return {};
    }

    /// The file's entry, both caches and FSInfo to the device; the file stays open.
    Result<> flush(File h) {
        auto* f = file_(h);
        if(f == nullptr) { return std::unexpected(Error::badHandle); }
        if(auto r = writeEntry_(*f); !r) { return r; }
        return flushAll_();
    }

    Result<> close(File h) {
        auto* f = file_(h);
        if(f == nullptr) { return std::unexpected(Error::badHandle); }
        auto r  = flush(h);
        f->used = false;
        return r;
    }

    // ---- names -------------------------------------------------------------------------------

    Result<Stat> stat(std::string_view path) {
        auto loc = locate_(path);
        if(!loc) { return std::unexpected(loc.error()); }
        if(loc->isRoot) {
            return Stat{.directory    = true,
                        .attributes   = Attr::directory,
                        .firstCluster = rootClus_};
        }
        if(!loc->found) { return std::unexpected(Error::notFound); }
        return statOf(loc->entry);
    }

    Result<> mkdir(std::string_view path) {
        auto loc = locate_(path);
        if(!loc) { return std::unexpected(loc.error()); }
        if(loc->isRoot || loc->found) { return std::unexpected(Error::exists); }
        auto c = allocate_(0, true);
        if(!c) { return std::unexpected(c.error()); }
        auto made = createEntry_(loc->parent, loc->name, Attr::directory, *c, 0);
        if(!made) {
            // Already failing: the entry's error is the one reported.
            [[maybe_unused]] auto const freed = freeChain_(*c);
            return std::unexpected(made.error());
        }
        // "." and ".." with the new entry's times (fatgen:676-694)
        auto blk = load_(data_, clusterLba_(*c), true);
        if(!blk) { return std::unexpected(blk.error()); }
        auto const now = clock_ != nullptr ? clock_() : DateTime{};
        auto const dot = [&](std::size_t at, std::string_view name, std::uint32_t cluster) {
            auto const e = blk->subspan(at, entryBytes);
            std::ranges::fill(e, std::byte{0});
            for(std::size_t i = 0; i < 11; ++i) {
                e[Dir::name + i]
                  = std::byte{static_cast<std::uint8_t>(i < name.size() ? name[i] : ' ')};
            }
            e[Dir::attr] = std::byte{Attr::directory};
            stamp(e, now, true);
            setCluster(e, cluster);
        };
        dot(0, ".", *c);
        dot(entryBytes, "..", loc->parent == rootClus_ ? 0U : loc->parent);
        data_.dirty = true;
        return flushAll_();
    }

    /// A file, or a directory that holds nothing but "." and "..".
    Result<> remove(std::string_view path) {
        auto loc = locate_(path);
        if(!loc) { return std::unexpected(loc.error()); }
        if(loc->isRoot) { return std::unexpected(Error::invalid); }
        if(!loc->found) { return std::unexpected(Error::notFound); }
        for(auto const& o : files_) {
            if(o.used && o.entryLba == loc->shortLba && o.entryOff == loc->shortOff) {
                return std::unexpected(Error::busy);
            }
        }
        auto const first = entryCluster(loc->entry);
        if((u8(loc->entry, Dir::attr) & Attr::directory) != 0) {
            auto empty = isEmptyDir_(first);
            if(!empty) { return std::unexpected(empty.error()); }
            if(!*empty) { return std::unexpected(Error::notEmpty); }
        }
        if(auto r = markFree_(loc->parent, loc->firstIndex, loc->shortIndex); !r) { return r; }
        if(first != 0) {
            if(auto r = freeChain_(first); !r) { return r; }
        }
        return flushAll_();
    }

    /// A new name, in the same directory or another one; `to` must not exist.
    Result<> rename(std::string_view from,
                    std::string_view to) {
        auto src = locate_(from);
        if(!src) { return std::unexpected(src.error()); }
        if(src->isRoot) { return std::unexpected(Error::invalid); }
        if(!src->found) { return std::unexpected(Error::notFound); }
        for(auto const& o : files_) {
            if(o.used && o.entryLba == src->shortLba && o.entryOff == src->shortOff) {
                return std::unexpected(Error::busy);
            }
        }
        auto const entry = src->entry;
        auto const isDir = (u8(entry, Dir::attr) & Attr::directory) != 0;
        auto const first = entryCluster(entry);
        auto       dst   = locate_(to);
        if(!dst) { return std::unexpected(dst.error()); }
        if(dst->isRoot || dst->found) { return std::unexpected(Error::exists); }
        if(isDir) {
            // not into itself: walk up from the target's directory through ".." to the root
            for(auto d = dst->parent; d != rootClus_;) {
                if(d == first) { return std::unexpected(Error::invalid); }
                auto up = parentOf_(d);
                if(!up) { return std::unexpected(up.error()); }
                d = *up;
            }
        }
        auto made = createEntry_(dst->parent,
                                 dst->name,
                                 u8(entry, Dir::attr),
                                 first,
                                 le32(entry, Dir::fileSize));
        if(!made) { return std::unexpected(made.error()); }
        // the new short entry takes the old one's times
        {
            auto blk = load_(data_, made->lba, false);
            if(!blk) { return std::unexpected(blk.error()); }
            auto const e = blk->subspan(made->off, entryBytes);
            for(auto const at : {Dir::crtTimeTenth}) { e[at] = entry[at]; }
            for(auto const at :
                {Dir::crtTime, Dir::crtDate, Dir::lstAccDate, Dir::wrtTime, Dir::wrtDate})
            {
                put16(e, at, le16(entry, at));
            }
            data_.dirty = true;
        }
        // the old entry is where it was: `src` was found before the new one was made
        if(auto r = markFree_(src->parent, src->firstIndex, src->shortIndex); !r) { return r; }
        if(isDir && dst->parent != src->parent) {
            // its ".." (the second entry of its first cluster) points at the new parent
            auto blk = load_(data_, clusterLba_(first), false);
            if(!blk) { return std::unexpected(blk.error()); }
            setCluster(blk->subspan(entryBytes, entryBytes),
                       dst->parent == rootClus_ ? 0U : dst->parent);
            data_.dirty = true;
        }
        return flushAll_();
    }

    // ---- directories -------------------------------------------------------------------------

    Result<DirCursor> openDir(std::string_view path) {
        auto loc = locate_(path);
        if(!loc) { return std::unexpected(loc.error()); }
        if(loc->isRoot) { return DirCursor{.first = rootClus_}; }
        if(!loc->found) { return std::unexpected(Error::notFound); }
        if((u8(loc->entry, Dir::attr) & Attr::directory) == 0) {
            return std::unexpected(Error::notDirectory);
        }
        auto const c = entryCluster(loc->entry);
        return DirCursor{.first = c == 0 ? rootClus_ : c};   // 0 stands for the root (fatgen:688)
    }

    /// The next name, or nullopt at the end; "." and "..", volume labels and orphaned long entries
    /// are left out.
    Result<std::optional<DirEntry>> readDir(DirCursor& d) {
        if(!mounted_) { return std::unexpected(Error::busy); }
        LongAcc lfn{};
        while(!d.done) {
            auto raw = entryAt_(d);
            if(!raw) { return std::unexpected(raw.error()); }
            if(!*raw) {
                d.done = true;
                break;
            }
            ++d.index;
            auto const& e  = (*raw)->bytes;
            auto const  b0 = u8(e, Dir::name);
            if(b0 == Dir::endMark) {
                d.done = true;
                break;
            }
            if(b0 == Dir::freeMark) {
                lfn = {};
                continue;
            }
            if((u8(e, Dir::attr) & Attr::longNameMask) == Attr::longName) {   // fatgen:977
                lfn.add(e);
                continue;
            }
            auto const attr = u8(e, Dir::attr);
            if((attr & Attr::volumeId) != 0 || b0 == '.') {
                lfn = {};
                continue;
            }
            DirEntry out{};
            if(auto const ln = lfn.take(shortOf(e))) {
                out.nameLen = names::longToUtf8(ln->view(), out.nameBuf);
            } else {
                out.nameLen = names::shortToUtf8(shortOf(e), u8(e, Dir::ntRes), out.nameBuf);
            }
            auto const st  = statOf(e);
            out.size       = st.size;
            out.directory  = st.directory;
            out.attributes = st.attributes;
            out.modified   = st.modified;
            return out;
        }
        return std::optional<DirEntry>{};
    }

private:
    static constexpr std::uint32_t noLba       = 0xFFFF'FFFF;
    static constexpr std::uint32_t maxFileSize = 0xFFFF'FFFF;   // fatgen:1011

    struct Cache {
        alignas(4) std::array<std::byte,
                              blockBytes> buf{};
        std::uint32_t lba{noLba};
        bool          dirty{};
    };

    struct OpenFile {
        bool          used{};
        std::uint8_t  gen{};
        Mode          mode{Mode::none};
        bool          dirty{};      ///< the directory entry is behind
        std::uint32_t entryLba{};   ///< the short entry's block and offset in it
        std::uint16_t entryOff{};
        std::uint32_t first{};   ///< first cluster, 0 = no data
        std::uint32_t size{};
        std::uint32_t pos{};
        std::uint32_t cluster{};   ///< the cluster number `clusterIdx` of the chain, 0 = not known
        std::uint32_t clusterIdx{};
    };

    /// An entry as read from a directory, copied out of the cache.
    struct RawEntry {
        std::array<std::byte, entryBytes> bytes{};
        std::uint32_t                     lba{};
        std::uint16_t                     off{};
    };

    struct Located {
        bool            isRoot{};
        bool            found{};
        std::uint32_t   parent{};   ///< first cluster of the directory the name is in
        names::LongName name{};     ///< the last component
        std::array<std::byte, entryBytes> entry{};   ///< its short entry, when found
        std::uint32_t                     shortLba{};
        std::uint16_t                     shortOff{};
        std::uint32_t firstIndex{};   ///< its first long entry (or the short one)
        std::uint32_t shortIndex{};
    };

    struct Made {
        std::uint32_t lba{};
        std::uint16_t off{};
    };

    /// A long name being put together entry by entry while walking a directory (fatgen:767-788).
    struct LongAcc {
        names::LongName name{};
        std::uint8_t    expect{};   ///< the next ordinal wanted, 0 = none in progress
        std::uint8_t    count{};
        std::uint8_t    checksum{};
        bool            valid{};

        void add(std::span<std::byte const,
                           entryBytes> e) {
            auto const ord = u8(e, Ldir::ord);
            auto const n   = static_cast<std::uint8_t>(ord & 0x3FU);
            if((ord & Ldir::lastLongEntry) != 0) {
                *this = {};
                if(n == 0 || n > 20) { return; }   // 20 x 13 >= 255
                count    = n;
                expect   = n;
                checksum = u8(e, Ldir::chksum);
                valid    = true;
            }
            if(!valid || n != expect || u8(e, Ldir::chksum) != checksum || u8(e, Ldir::type) != 0) {
                valid = false;
                return;
            }
            for(std::size_t i = 0; i < Ldir::charsPerEntry; ++i) {
                auto const at = std::size_t{n - 1U} * Ldir::charsPerEntry + i;
                auto const c  = static_cast<char16_t>(le16(e, Ldir::charOffsets[i]));
                if(at < name.chars.size()) { name.chars[at] = c; }
            }
            --expect;
        }

        /// The long name, if a complete, matching set came right before this short entry.
        std::optional<names::LongName> take(std::span<std::byte const,
                                                      11> shortName) {
            auto const ok
              = valid && expect == 0 && count != 0 && checksum == shortNameChecksum(shortName);
            if(!ok) {
                *this = {};
                return std::nullopt;
            }
            names::LongName out = name;
            out.size
              = std::min<std::size_t>(std::size_t{count} * Ldir::charsPerEntry, name.chars.size());
            for(std::size_t i = 0; i < out.size; ++i) {
                if(out.chars[i] == 0) {   // NUL ends it; 0xFFFF pads after (fatgen:804)
                    out.size = i;
                    break;
                }
            }
            *this = {};
            if(out.size == 0) { return std::nullopt; }
            return out;
        }
    };

    Dev&                      dev_;
    Clock                     clock_{};
    bool                      mounted_{};
    std::uint32_t             part_{};
    std::uint32_t             fatStart_{};   ///< the first FAT's first block
    std::uint32_t             fatSz_{};
    std::uint8_t              numFats_{};
    std::uint8_t              activeFat_{};
    bool                      mirrored_{true};
    std::uint32_t             dataStart_{};   ///< cluster 2's first block
    std::uint8_t              spc_{};
    std::uint32_t             clusters_{};
    std::uint32_t             rootClus_{};
    std::uint32_t             fsInfoLba_{};
    std::uint32_t             freeCount_{FsInfo::unknown};
    bool                      freeCountExact_{};   ///< counted from the FAT by this mount
    std::uint32_t             nextFree_{firstData};
    bool                      fsInfoDirty_{};
    std::array<std::byte, 11> label_{};
    Cache                     fat_{};
    Cache                     data_{};
    std::array<OpenFile, Config::maxOpenFiles> files_{};

    // ---- helpers on raw entries --------------------------------------------------------------

    static bool looksLikeBpb(std::span<std::byte const,
                                       blockBytes> b) {
        auto const j0   = u8(b, 0);
        auto const bps  = le16(b, Bpb::bytsPerSec);
        auto const spc  = u8(b, Bpb::secPerClus);
        bool const jump = (j0 == 0xEB && u8(b, 2) == 0x90) || j0 == 0xE9;   // fatgen:190
        return jump && le16(b, Bpb::signature) == 0xAA55
            && (bps == 512 || bps == 1024 || bps == 2048 || bps == 4096) && spc != 0
            && (spc & (spc - 1U)) == 0 && u8(b, Bpb::numFATs) != 0 && le16(b, Bpb::rsvdSecCnt) != 0;
    }

    static std::span<std::byte const,
                     11>
    shortOf(std::span<std::byte const,
                      entryBytes> e) {
        return e.template first<11>();
    }

    static std::uint32_t entryCluster(std::span<std::byte const,
                                                entryBytes> e) {
        return (std::uint32_t{le16(e, Dir::fstClusHI)} << 16U) | le16(e, Dir::fstClusLO);
    }

    static void setCluster(std::span<std::byte> e,
                           std::uint32_t        c) {
        put16(e, Dir::fstClusHI, static_cast<std::uint16_t>(c >> 16U));
        put16(e, Dir::fstClusLO, static_cast<std::uint16_t>(c));
    }

    static void stamp(std::span<std::byte> e,
                      DateTime const&      t,
                      bool                 created) {
        if(created) {
            e[Dir::crtTimeTenth] = std::byte{static_cast<std::uint8_t>((t.second % 2U) * 100U)};
            put16(e, Dir::crtTime, fatTime(t));
            put16(e, Dir::crtDate, fatDate(t));
        }
        put16(e, Dir::wrtTime, fatTime(t));
        put16(e, Dir::wrtDate, fatDate(t));
        put16(e,
              Dir::lstAccDate,
              fatDate(t));   // "set to the same date as DIR_WrtDate" on a write (fatgen:613)
    }

    static Stat statOf(std::span<std::byte const,
                                 entryBytes> e) {
        auto const attr = u8(e, Dir::attr);
        return Stat{.size         = le32(e, Dir::fileSize),
                    .directory    = (attr & Attr::directory) != 0,
                    .attributes   = attr,
                    .modified     = fromFat(le16(e, Dir::wrtDate), le16(e, Dir::wrtTime)),
                    .firstCluster = entryCluster(e)};
    }

    [[nodiscard]] bool validCluster(std::uint32_t c) const {
        return c >= firstData && c <= clusters_ + 1U;
    }

    [[nodiscard]] std::uint32_t clusterLba_(std::uint32_t c) const {
        return dataStart_ + (c - firstData) * spc_;
    }

    // ---- caches ------------------------------------------------------------------------------

    Result<> flush_(Cache& c,
                    bool   isFat) {
        if(!c.dirty) { return {}; }
        if(isFat) {
            // c.lba is in the active FAT; mirrored: every copy (fatgen:254-255)
            auto const rel = c.lba - (fatStart_ + std::uint32_t{activeFat_} * fatSz_);
            for(std::uint32_t k = 0; k < numFats_; ++k) {
                if(!mirrored_ && k != activeFat_) { continue; }
                if(!dev_.writeBlock(fatStart_ + k * fatSz_ + rel, ConstBlock{c.buf})) {
                    return std::unexpected(Error::io);
                }
            }
        } else if(!dev_.writeBlock(c.lba, ConstBlock{c.buf})) {
            return std::unexpected(Error::io);
        }
        c.dirty = false;
        return {};
    }

    /// The block `lba` in cache `c`; `fresh`: its old content does not matter (zeros instead of a read).
    Result<Block> load_(Cache&        c,
                        std::uint32_t lba,
                        bool          fresh) {
        if(c.lba == lba) { return Block{c.buf}; }
        if(auto r = flush_(c, &c == &fat_); !r) { return std::unexpected(r.error()); }
        c.lba = noLba;
        if(fresh) {
            c.buf.fill(std::byte{0});
        } else if(!dev_.readBlock(lba, Block{c.buf})) {
            return std::unexpected(Error::io);
        }
        c.lba = lba;
        return Block{c.buf};
    }

    Result<> flushAll_() {
        if(auto r = flush_(data_, false); !r) { return r; }
        if(auto r = flush_(fat_, true); !r) { return r; }
        if(fsInfoDirty_ && fsInfoLba_ != 0) {
            std::array<std::byte, blockBytes> b{};
            if(!dev_.readBlock(fsInfoLba_, Block{b})) { return std::unexpected(Error::io); }
            put32(b, FsInfo::freeCount, freeCount_);
            put32(b, FsInfo::nxtFree, nextFree_);
            if(!dev_.writeBlock(fsInfoLba_, ConstBlock{b})) { return std::unexpected(Error::io); }
        }
        fsInfoDirty_ = false;
        return {};
    }

    // ---- the FAT -----------------------------------------------------------------------------

    Result<std::uint32_t> fatGet_(std::uint32_t c) {
        if(!validCluster(c)) { return std::unexpected(Error::corrupt); }
        auto const at  = std::uint64_t{c} * 4U;   // fatgen:362-364
        auto const lba = fatStart_ + std::uint32_t{activeFat_} * fatSz_
                       + static_cast<std::uint32_t>(at / blockBytes);
        auto       blk = load_(fat_, lba, false);
        if(!blk) { return std::unexpected(blk.error()); }
        return le32(*blk, static_cast<std::size_t>(at % blockBytes)) & entryMask;
    }

    Result<> fatSet_(std::uint32_t c,
                     std::uint32_t v) {
        if(!validCluster(c)) { return std::unexpected(Error::corrupt); }
        auto const at  = std::uint64_t{c} * 4U;
        auto const lba = fatStart_ + std::uint32_t{activeFat_} * fatSz_
                       + static_cast<std::uint32_t>(at / blockBytes);
        auto       blk = load_(fat_, lba, false);
        if(!blk) { return std::unexpected(blk.error()); }
        auto const off = static_cast<std::size_t>(at % blockBytes);
        put32(*blk,
              off,
              (le32(*blk, off) & ~entryMask)
                | (v & entryMask));   // the top 4 bits stay (fatgen:380)
        fat_.dirty = true;
        return {};
    }

    /// The cluster after `c` in its chain, 0 at the end of the chain.
    Result<std::uint32_t> next_(std::uint32_t c) {
        auto v = fatGet_(c);
        if(!v) { return v; }
        if(*v >= eocMin) { return 0U; }
        if(!validCluster(*v)) {
            return std::unexpected(Error::corrupt);
        }   // free, bad or out of range inside a chain
        return *v;
    }

    /// A free cluster, marked as the end of a chain and linked behind `prev` (0: a new chain);
    /// `zero`: every block of it written with zeros (directories).
    Result<std::uint32_t> allocate_(std::uint32_t prev,
                                    bool          zero) {
        // A count of 0 ends the search only once this mount has counted the FAT itself: FSInfo's word
        // "is not necessarily correct" (fatgen:551), and a card whose last writer left 0 there must
        // not be read-only here. The scan below corrects it either way.
        if(freeCount_ == 0 && freeCountExact_) { return std::unexpected(Error::noSpace); }
        auto const    start = validCluster(nextFree_) ? nextFree_ : firstData;
        std::uint32_t found = 0;
        for(std::uint32_t i = 0; i < clusters_ && found == 0; ++i) {
            auto const c = firstData + (start - firstData + i) % clusters_;
            auto       v = fatGet_(c);
            if(!v) { return std::unexpected(v.error()); }
            if(*v == free) { found = c; }
        }
        if(found == 0) {
            freeCount_      = 0;
            freeCountExact_ = true;
            fsInfoDirty_    = true;
            return std::unexpected(Error::noSpace);
        }
        if(freeCount_ == 0) {
            freeCount_ = FsInfo::unknown;
        }   // it was wrong: unknown until counted
        if(auto r = fatSet_(found, eoc); !r) { return std::unexpected(r.error()); }
        if(prev != 0) {
            if(auto r = fatSet_(prev, found); !r) { return std::unexpected(r.error()); }
        }
        if(freeCount_ != FsInfo::unknown) { --freeCount_; }
        nextFree_    = found + 1U <= clusters_ + 1U ? found + 1U : firstData;
        fsInfoDirty_ = true;
        if(zero) {
            std::array<std::byte, blockBytes> z{};
            for(std::uint32_t s = 0; s < spc_; ++s) {
                auto const lba = clusterLba_(found) + s;
                if(data_.lba == lba) { data_ = {}; }
                if(!dev_.writeBlock(lba, ConstBlock{z})) { return std::unexpected(Error::io); }
            }
        }
        return found;
    }

    Result<> freeChain_(std::uint32_t c) {
        for(std::uint32_t n = 0; c != 0; ++n) {
            if(n > clusters_) { return std::unexpected(Error::corrupt); }   // a loop
            auto next = next_(c);
            if(!next) { return std::unexpected(next.error()); }
            if(auto r = fatSet_(c, free); !r) { return r; }
            if(freeCount_ != FsInfo::unknown) { ++freeCount_; }
            fsInfoDirty_ = true;
            c            = *next;
        }
        return {};
    }

    // ---- file positions ----------------------------------------------------------------------

    /// The block that holds byte `f.pos`; `grow`: clusters are added to reach it.
    Result<std::uint32_t> blockAt_(OpenFile& f,
                                   bool      grow) {
        auto const idx = f.pos / clusterBytes();
        if(f.first == 0) {
            if(!grow) { return std::unexpected(Error::corrupt); }
            auto c = allocate_(0, false);
            if(!c) { return std::unexpected(c.error()); }
            f.first      = *c;
            f.cluster    = *c;
            f.clusterIdx = 0;
            f.dirty      = true;
        }
        if(f.cluster == 0 || f.clusterIdx > idx) {
            f.cluster    = f.first;
            f.clusterIdx = 0;
        }
        while(f.clusterIdx < idx) {
            auto n = next_(f.cluster);
            if(!n) { return std::unexpected(n.error()); }
            if(*n == 0) {
                if(!grow) {
                    return std::unexpected(Error::corrupt);
                }   // the chain is shorter than the size says
                auto c = allocate_(f.cluster, false);
                if(!c) { return std::unexpected(c.error()); }
                n = c;
            }
            f.cluster = *n;
            ++f.clusterIdx;
        }
        return clusterLba_(f.cluster) + (f.pos % clusterBytes()) / blockBytes;
    }

    /// The open file of a handle, or nullptr; const on a const volume.
    template<typename Self>
    auto file_(this Self& self FS_LIFETIMEBOUND,
               File            h) -> decltype(&self.files_[0]) {
        if(!self.mounted_ || h.slot >= self.files_.size()) { return nullptr; }
        auto& f = self.files_[h.slot];
        return f.used && f.gen == h.gen ? &f : nullptr;
    }

    [[nodiscard]] std::optional<std::size_t> freeSlot_() const {
        for(std::size_t i = 0; i < files_.size(); ++i) {
            if(!files_[i].used) { return i; }
        }
        return std::nullopt;
    }

    Result<> writeEntry_(OpenFile& f) {
        if(!f.dirty) { return {}; }
        auto blk = load_(data_, f.entryLba, false);
        if(!blk) { return std::unexpected(blk.error()); }
        auto const e = blk->subspan(f.entryOff, entryBytes);
        put32(e, Dir::fileSize, f.size);
        setCluster(e, f.first);
        e[Dir::attr]
          = std::byte{static_cast<std::uint8_t>(u8(e, Dir::attr) | Attr::archive)};   // fatgen:664
        stamp(e, clock_ != nullptr ? clock_() : DateTime{}, false);
        data_.dirty = true;
        f.dirty     = false;
        return {};
    }

    // ---- directories -------------------------------------------------------------------------

    /// Entry `d.index` of a directory, or nullopt past its last cluster.
    Result<std::optional<RawEntry>> entryAt_(DirCursor& d) {
        auto const perCluster = static_cast<std::uint32_t>(clusterBytes() / entryBytes);
        auto const want       = d.index / perCluster;
        if(d.index >= maxDirEntries) { return std::optional<RawEntry>{}; }
        // the cluster: walked on from where the cursor is, from the start when it is behind
        if(d.cluster == 0 || d.clusterIdx > want) {
            d.cluster    = d.first;
            d.clusterIdx = 0;
        }
        while(d.clusterIdx < want) {
            auto n = next_(d.cluster);
            if(!n) { return std::unexpected(n.error()); }
            if(*n == 0) { return std::optional<RawEntry>{}; }
            d.cluster = *n;
            ++d.clusterIdx;
        }
        auto const within = d.index % perCluster;
        auto const lba
          = clusterLba_(d.cluster) + static_cast<std::uint32_t>(within / entriesPerBlock);
        auto blk = load_(data_, lba, false);
        if(!blk) { return std::unexpected(blk.error()); }
        RawEntry r{};
        r.lba = lba;
        r.off = static_cast<std::uint16_t>((within % entriesPerBlock) * entryBytes);
        std::memcpy(r.bytes.data(), blk->data() + r.off, entryBytes);
        return r;
    }

    struct Found {
        std::array<std::byte, entryBytes> entry{};
        std::uint32_t                     lba{};
        std::uint16_t                     off{};
        std::uint32_t                     firstIndex{};
        std::uint32_t                     shortIndex{};
    };

    /// `name` in the directory starting at `dir`: its long name or its short name, case-insensitive.
    Result<std::optional<Found>> find_(std::uint32_t          dir,
                                       names::LongName const& name) {
        DirCursor     d{.first = dir};
        LongAcc       lfn{};
        std::uint32_t setStart = 0;
        for(;;) {
            auto raw = entryAt_(d);
            if(!raw) { return std::unexpected(raw.error()); }
            if(!*raw) { return std::optional<Found>{}; }
            auto const  idx = d.index++;
            auto const& e   = (*raw)->bytes;
            auto const  b0  = u8(e, Dir::name);
            if(b0 == Dir::endMark) { return std::optional<Found>{}; }
            if(b0 == Dir::freeMark) {
                lfn = {};
                continue;
            }
            if((u8(e, Dir::attr) & Attr::longNameMask) == Attr::longName) {
                if((u8(e, Ldir::ord) & Ldir::lastLongEntry) != 0) { setStart = idx; }
                lfn.add(e);
                continue;
            }
            auto const ln = lfn.take(shortOf(e));
            if((u8(e, Dir::attr) & Attr::volumeId) != 0) { continue; }
            bool const hit = (ln && names::sameName(ln->view(), name.view()))
                          || names::matchesShort(name, shortOf(e));
            if(hit) {
                return Found{.entry      = e,
                             .lba        = (*raw)->lba,
                             .off        = (*raw)->off,
                             .firstIndex = ln ? setStart : idx,
                             .shortIndex = idx};
            }
        }
    }

    /// Resolves a '/'-separated path: every component but the last must be a directory.
    Result<Located> locate_(std::string_view path) {
        if(!mounted_) { return std::unexpected(Error::busy); }
        Located loc{};
        loc.parent = rootClus_;
        // split, dropping empty components ("//a/", a leading '/')
        std::array<std::string_view, 32> parts{};
        std::size_t                      n = 0;
        while(!path.empty()) {
            auto const slash = path.find('/');
            auto const part  = path.substr(0, slash);
            if(!part.empty()) {
                if(n == parts.size()) { return std::unexpected(Error::nameInvalid); }
                parts[n++] = part;
            }
            if(slash == std::string_view::npos) { break; }
            path.remove_prefix(slash + 1);
        }
        if(n == 0) {
            loc.isRoot = true;
            return loc;
        }
        for(std::size_t i = 0; i < n; ++i) {
            auto const ln = names::parseLong(parts[i]);
            if(!ln || parts[i] == "." || parts[i] == "..") {
                return std::unexpected(Error::nameInvalid);
            }
            auto f = find_(loc.parent, *ln);
            if(!f) { return std::unexpected(f.error()); }
            if(i + 1 == n) {
                loc.name = *ln;
                if(*f) {
                    loc.found      = true;
                    loc.entry      = (*f)->entry;
                    loc.shortLba   = (*f)->lba;
                    loc.shortOff   = (*f)->off;
                    loc.firstIndex = (*f)->firstIndex;
                    loc.shortIndex = (*f)->shortIndex;
                }
                return loc;
            }
            if(!*f) { return std::unexpected(Error::notFound); }
            if((u8((*f)->entry, Dir::attr) & Attr::directory) == 0) {
                return std::unexpected(Error::notDirectory);
            }
            auto const c = entryCluster((*f)->entry);
            loc.parent   = c == 0 ? rootClus_ : c;
        }
        return loc;
    }

    /// The largest numeric tail "~n" among the directory's short entries whose primary part before the
    /// '~' is a prefix of `basis`'s primary part and whose extension is `basis`'s; 0 when there is none.
    /// Every short name that names::withTail(basis, t) could produce is of that form, so t = max + 1
    /// is free of collisions.
    Result<std::uint32_t> maxTail_(std::uint32_t           dir,
                                   names::ShortName const& basis) {
        std::size_t primary = 0;
        while(primary < 8 && basis[primary] != std::byte{' '}) { ++primary; }
        std::uint32_t mx = 0;
        DirCursor     d{.first = dir};
        for(;;) {
            auto raw = entryAt_(d);
            if(!raw) { return std::unexpected(raw.error()); }
            if(!*raw) { return mx; }
            ++d.index;
            auto const& e  = (*raw)->bytes;
            auto const  b0 = u8(e, Dir::name);
            if(b0 == Dir::endMark) { return mx; }
            if(b0 == Dir::freeMark || (u8(e, Dir::attr) & Attr::longNameMask) == Attr::longName) {
                continue;
            }
            if(std::memcmp(e.data() + 8, basis.data() + 8, 3) != 0) { continue; }
            // "PPP~nnn " in the primary part: the digits run to the first space
            std::size_t tilde = 8;
            for(std::size_t i = 1; i < 8; ++i) {
                if(e[i] == std::byte{'~'}) {
                    tilde = i;
                    break;
                }
            }
            if(tilde == 8 || tilde > primary || std::memcmp(e.data(), basis.data(), tilde) != 0) {
                continue;
            }
            std::uint32_t n = 0;
            std::size_t   i = tilde + 1;
            for(; i < 8 && e[i] != std::byte{' '}; ++i) {
                auto const c = std::to_integer<std::uint8_t>(e[i]);
                if(c < '0' || c > '9') {
                    n = 0;
                    break;
                }
                n = n * 10U + (c - '0');
            }
            if(i == tilde + 1) { continue; }   // a '~' with no digits
            mx = std::max(mx, n);
        }
    }

    /// Is there a short entry named `n` in the directory?
    Result<bool> shortExists_(std::uint32_t           dir,
                              names::ShortName const& n) {
        DirCursor d{.first = dir};
        for(;;) {
            auto raw = entryAt_(d);
            if(!raw) { return std::unexpected(raw.error()); }
            if(!*raw) { return false; }
            ++d.index;
            auto const& e  = (*raw)->bytes;
            auto const  b0 = u8(e, Dir::name);
            if(b0 == Dir::endMark) { return false; }
            if(b0 == Dir::freeMark || (u8(e, Dir::attr) & Attr::longNameMask) == Attr::longName) {
                continue;
            }
            if(std::memcmp(e.data(), n.data(), 11) == 0) { return true; }
        }
    }

    /// A new entry (with long entries in front when the name needs them) for a name that is not there.
    Result<Made> createEntry_(std::uint32_t          dir,
                              names::LongName const& name,
                              std::uint8_t           attr,
                              std::uint32_t          first,
                              std::uint32_t          size) {
        // the short name: the name itself when it is exact 8.3, else basis + "~n" (fatgen:917-933)
        names::ShortName sn{};
        bool             needLong = false;
        if(auto const exact = names::exactShort(name)) {
            sn = *exact;
        } else {
            needLong           = true;
            auto const basis   = names::basisName(name);
            bool       settled = false;
            if(!basis.lossy) {   // 8.3 apart from case: the upper-cased name, if free
                auto e = shortExists_(dir, basis.name);
                if(!e) { return std::unexpected(e.error()); }
                if(!*e) {
                    sn      = basis.name;
                    settled = true;
                }
            }
            // The tail: fatgen:927-933 asks for one that does not collide and says a driver "absolutely
            // cannot" be counted on to pick the next number in sequence. One scan of the directory finds
            // the largest "~n" behind a prefix of this basis with this extension; n + 1 collides with
            // nothing (a colliding name would have been counted), so the check below is one more scan
            // at most - not a scan per candidate.
            std::uint32_t t = 1;
            if(!settled) {
                auto mx = maxTail_(dir, basis.name);
                if(!mx) { return std::unexpected(mx.error()); }
                t = *mx + 1U;
            }
            for(; !settled && t <= 999'999U; ++t) {
                auto const cand = names::withTail(basis.name, t);
                auto       e    = shortExists_(dir, cand);
                if(!e) { return std::unexpected(e.error()); }
                if(!*e) {
                    sn      = cand;
                    settled = true;
                }
            }
            if(!settled) { return std::unexpected(Error::noSpace); }
        }
        auto const longCount
          = needLong ? (name.size + Ldir::charsPerEntry - 1U) / Ldir::charsPerEntry : 0U;
        auto const need = static_cast<std::uint32_t>(longCount + 1U);

        // a run of `need` free entries, growing the directory by a zeroed cluster when there is none
        DirCursor     d{.first = dir};
        std::uint32_t runStart = 0;
        std::uint32_t runLen   = 0;
        std::uint32_t last     = dir;   // the directory's last cluster, to grow it
        for(;;) {
            auto raw = entryAt_(d);
            if(!raw) { return std::unexpected(raw.error()); }
            if(!*raw) {
                // past the last cluster: add one (a directory stays under 65 536 entries, fatgen:1013)
                auto const perCluster = static_cast<std::uint32_t>(clusterBytes() / entryBytes);
                if(d.index + perCluster > maxDirEntries) { return std::unexpected(Error::noSpace); }
                auto c = allocate_(last, true);
                if(!c) { return std::unexpected(c.error()); }
                if(runLen == 0) { runStart = d.index; }
                runLen += perCluster;
                if(runLen >= need) { break; }
                d.cluster = 0;   // look again from the start: the new cluster is now in the chain
                d.index += perCluster;
                last = *c;
                continue;
            }
            last           = d.cluster;
            auto const b0  = u8((*raw)->bytes, Dir::name);
            auto const idx = d.index++;
            if(b0 == Dir::freeMark || b0 == Dir::endMark) {
                if(runLen == 0) { runStart = idx; }
                if(++runLen >= need) { break; }
            } else {
                runLen = 0;
            }
        }

        // write the entries: long ones last-first (ordinal N|0x40 down to 1), then the short one
        auto const sum = shortNameChecksum(sn);
        auto const now = clock_ != nullptr ? clock_() : DateTime{};
        Made       made{};
        for(std::uint32_t i = 0; i < need; ++i) {
            DirCursor at{.first = dir, .index = runStart + i};
            auto      raw = entryAt_(at);
            if(!raw) { return std::unexpected(raw.error()); }
            if(!*raw) { return std::unexpected(Error::corrupt); }
            auto blk = load_(data_, (*raw)->lba, false);
            if(!blk) { return std::unexpected(blk.error()); }
            auto const e = blk->subspan((*raw)->off, entryBytes);
            std::ranges::fill(e, std::byte{0});
            if(i < longCount) {
                auto const ord = static_cast<std::uint8_t>(longCount - i);
                e[Ldir::ord]
                  = std::byte{static_cast<std::uint8_t>(ord | (i == 0 ? Ldir::lastLongEntry : 0U))};
                e[Ldir::attr]   = std::byte{Attr::longName};
                e[Ldir::chksum] = std::byte{sum};
                for(std::size_t k = 0; k < Ldir::charsPerEntry; ++k) {
                    auto const at2 = std::size_t{ord - 1U} * Ldir::charsPerEntry + k;
                    // the name, then one NUL, then 0xFFFF padding; none when it fills the entry (fatgen:804)
                    std::uint16_t c = 0xFFFF;
                    if(at2 < name.size) {
                        c = name.chars[at2];
                    } else if(at2 == name.size) {
                        c = 0;
                    }
                    put16(e, Ldir::charOffsets[k], c);
                }
            } else {
                std::memcpy(e.data(), sn.data(), 11);
                e[Dir::attr] = std::byte{attr};
                stamp(e, now, true);
                setCluster(e, first);
                put32(e, Dir::fileSize, size);
                made = Made{(*raw)->lba, (*raw)->off};
            }
            data_.dirty = true;
        }
        return made;
    }

    /// Marks entries [first, last] of a directory free (a name's long entries and its short one).
    Result<> markFree_(std::uint32_t dir,
                       std::uint32_t first,
                       std::uint32_t last) {
        for(auto i = first; i <= last; ++i) {
            DirCursor at{.first = dir, .index = i};
            auto      raw = entryAt_(at);
            if(!raw) { return std::unexpected(raw.error()); }
            if(!*raw) { return std::unexpected(Error::corrupt); }
            auto blk = load_(data_, (*raw)->lba, false);
            if(!blk) { return std::unexpected(blk.error()); }
            (*blk)[(*raw)->off + Dir::name] = std::byte{Dir::freeMark};
            data_.dirty                     = true;
        }
        return {};
    }

    Result<bool> isEmptyDir_(std::uint32_t dir) {
        DirCursor d{.first = dir == 0 ? rootClus_ : dir};   // 0 stands for the root (fatgen:688)
        for(;;) {
            auto raw = entryAt_(d);
            if(!raw) { return std::unexpected(raw.error()); }
            if(!*raw) { return true; }
            ++d.index;
            auto const& e  = (*raw)->bytes;
            auto const  b0 = u8(e, Dir::name);
            if(b0 == Dir::endMark) { return true; }
            if(b0 == Dir::freeMark || b0 == '.') { continue; }
            return false;   // a long entry or a name
        }
    }

    /// The directory a (non-root) directory is in, from its ".." entry.
    Result<std::uint32_t> parentOf_(std::uint32_t dir) {
        auto blk = load_(data_, clusterLba_(dir), false);
        if(!blk) { return std::unexpected(blk.error()); }
        auto const c = entryCluster(blk->template subspan<entryBytes, entryBytes>());
        return c == 0 ? rootClus_ : c;
    }
};

}   // namespace fs::fat

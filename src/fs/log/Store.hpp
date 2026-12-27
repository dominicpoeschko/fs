#pragma once
// A log-structured file store for NOR flash that only this code reads: named files, written whole or
// appended to, each change atomic across a power loss, the wear spread evenly over the region.
//
// On the flash (all little endian, every record 4-byte aligned):
//
//   sector   +0  magic 'KLFS'  +4 erase count  +8 CRC32 of +0..+7          part A, written right after an erase
//            +12 sector seq    +16 CRC32 of seq and erase count           part B, written when the sector is taken into use
//            +20 records, up to the first one that is all 0xFF
//   record   +0  seq  +4 kind  +5 name length  +6 flags  +7 0  +8 gen  +12 segment  +16 offset  +20 length
//            +24 name, payload, then a CRC32 of everything before it
//
// A write() or an append() is a segment: data records whose segment is the seq of the segment's first record,
// the last of them flagged `final`. A segment counts once its final record is on the flash; one the power cut
// short never counts, however much of it is there. A write() starts a new generation (gen = its segment), an
// append() adds a segment to the current one at the current size. remove() writes a delete record. For each
// name, the newest of its delete records and the final records of its writes decides whether it exists and
// which generation it is; its content is every counting segment of that generation.
//
// A record whose CRC does not match - one the power cut short - ends its sector: nothing after it is read,
// nothing more is written there. When the head sector is full the next one in the region is taken (round
// robin); when that would leave fewer than Config::ReserveSectors free, the oldest sector is collected: its
// live records are copied to the head, flagged `complete` (so a copy never has to wait for a final record that
// may now be older than it), and the sector is erased. Every sector takes its turn, so the erase counts stay
// within a few of each other.
//
// What a power cut can leave, and what mount() makes of it:
// - a record cut short (bad CRC): ignored, its sector closed;
// - a segment without its final record: never part of the file - noted per file (Config::MaxStaleSegments),
//   left out of reads and collections, and a later append simply writes the same offsets again; a file with
//   more of them than its list holds keeps the rule the slow way (every record's segment is checked for its
//   final record on the flash when it is read or collected) until its next append rewrites it whole;
// - a sector erased halfway, or with part A but not part B: erased again before it is used;
// - live records copied by a collection that did not finish: two copies of the same bytes, either is right,
//   and the collection that finishes the job copies only what the first one did not.
#include "../Error.hpp"
#include "../Lifetimebound.hpp"
#include "Flash.hpp"

#include <algorithm>
#include <array>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string_view>

namespace fs::log {

struct Stats {
    std::uint32_t sectors{};
    std::uint32_t freeSectors{};
    std::uint32_t minErases{};
    std::uint32_t maxErases{};
    std::uint64_t liveBytes{};     ///< file content, without record overhead
    std::uint32_t collections{};   ///< since mount()
    std::uint32_t files{};
    /// Appends and writes cut short that still have records on the flash, as far as the files' lists
    /// remember them (Config::MaxStaleSegments each).
    std::uint32_t staleSegments{};
    /// Deciding records (a write's final record, a delete) found at mount for names that got no entry:
    /// more names on the flash than Config::MaxFiles. Not 0 means files are invisible; append() then
    /// refuses names it does not know (Error::tooManyFiles), so an invisible file is never replaced by
    /// what was meant to be added to it.
    std::uint32_t hiddenNames{};
};

// The store's on-flash format helpers: the record CRC and the little-endian words (a test that writes records itself
// builds them with these).
/// CRC-32 (IEEE, reflected 0xEDB88320) with a 16-entry table: 64 bytes of flash instead of 1 KB.
constexpr std::uint32_t crc32(std::uint32_t              crc,
                              std::span<std::byte const> data) {
    constexpr std::array<std::uint32_t, 16> table = [] {
        std::array<std::uint32_t, 16> t{};
        for(std::uint32_t i = 0; i < 16; ++i) {
            std::uint32_t c = i;
            for(int k = 0; k < 4; ++k) { c = (c & 1U) != 0 ? (c >> 1U) ^ 0xEDB8'8320U : c >> 1U; }
            t[i] = c;
        }
        return t;
    }();
    crc = ~crc;
    for(auto const b : data) {
        crc ^= std::to_integer<std::uint32_t>(b);
        crc = (crc >> 4U) ^ table[crc & 0x0FU];
        crc = (crc >> 4U) ^ table[crc & 0x0FU];
    }
    return ~crc;
}

static_assert([] {
    constexpr std::string_view s = "123456789";
    std::array<std::byte, 9>   b{};
    for(std::size_t i = 0; i < 9; ++i) { b[i] = std::byte{static_cast<std::uint8_t>(s[i])}; }
    return crc32(0, b) == 0xCBF4'3926U;   // the CRC-32 check value
}());

constexpr std::uint32_t get32(std::span<std::byte const> b,
                              std::size_t                at) {
    return std::to_integer<std::uint32_t>(b[at]) | (std::to_integer<std::uint32_t>(b[at + 1]) << 8U)
         | (std::to_integer<std::uint32_t>(b[at + 2]) << 16U)
         | (std::to_integer<std::uint32_t>(b[at + 3]) << 24U);
}

constexpr void set32(std::span<std::byte> b,
                     std::size_t          at,
                     std::uint32_t        v) {
    for(std::size_t i = 0; i < 4; ++i) {
        b[at + i] = std::byte{static_cast<std::uint8_t>(v >> (8U * i))};
    }
}

/// The store's CRC engine by default (StoreDefaults::Crc): crc32() above, a 16-entry table.
struct SoftwareCrc {
    static constexpr std::uint32_t crc32(std::uint32_t              previous,
                                         std::span<std::byte const> piece) {
        return fs::log::crc32(previous, piece);
    }
};

struct StoreDefaults {
    /// Names the store keeps track of (a removed name counts until its records are collected).
    static constexpr std::size_t maxFiles = 16;
    /// Longest name in bytes.
    static constexpr std::size_t maxName = 31;
    /// Most sectors a region may have (the per-sector state is 16 bytes each).
    static constexpr std::size_t maxSectors = 256;
    /// Sectors always kept free: one for a collection's copies, and one more for the collection after a power
    /// cut that left the first one's copies half done in a sector that can take no more (the power-cut test
    /// found every write refusing with noSpace after such a cut when this was 1).
    static constexpr std::uint32_t reserveSectors = 2;
    /// Appends cut short a file remembers by segment. One more, and until its next append (which then
    /// rewrites the file whole) every record of the file is checked against the flash for its segment's
    /// final record on every read and collection - correct, but a scan per record.
    static constexpr std::size_t maxStaleSegments = 4;
    /// The record and sector CRCs' engine (SoftwareCrc above): a type with `static std::uint32_t crc32(std::uint32_t
    /// previous, std::span<std::byte const> piece)` and zlib's contract - CRC-32/ISO-HDLC, crc32(crc32(0, a), b) ==
    /// crc32(0, a + b) - so an image can hand the store its hardware (a chip's DMA CRC). It must give the CRC the
    /// software gives, always (the flash holds it): an engine whose hardware fails takes the software for that piece.
    using Crc = SoftwareCrc;
};

template<Flash F, typename Config = StoreDefaults>
class Store {
public:
    static_assert(
      requires(std::uint32_t              c,
               std::span<std::byte const> d) {
          { Config::Crc::crc32(c, d) } -> std::same_as<std::uint32_t>;
      },
      "Config::Crc: static std::uint32_t crc32(std::uint32_t previous, std::span<std::byte const> "
      "piece)");

    explicit Store(F& flash FS_LIFETIMEBOUND) : flash_{flash} {}

    Store(Store const&)            = delete;
    Store& operator=(Store const&) = delete;

    /// Erases the whole region and marks every sector ready (erase counts kept where they are known).
    Result<> format() {
        mounted_     = false;
        auto const n = flash_.sectorCount();
        if(n < Config::reserveSectors + 2U || n > Config::maxSectors) {
            return std::unexpected(Error::invalid);
        }
        for(std::uint32_t s = 0; s < n; ++s) {
            std::array<std::byte, 12> a{};
            if(!flash_.read(base_(s), a)) { return std::unexpected(Error::io); }
            bool const known
              = get32(a, 0) == magic && crc_(0, std::span{a}.first(8)) == get32(a, 8);
            auto const erases = known ? get32(a, 4) + 1U : 1U;
            if(!flash_.erase(s)) { return std::unexpected(Error::io); }
            if(auto r = writePartA_(s, erases); !r) { return r; }
        }
        return mount();
    }

    /// Reads every sector's header and every record's CRC once. A blank flash mounts as an empty store; one
    /// with nothing but data this code did not write is Error::notFormatted.
    Result<> mount() {
        mounted_     = false;
        collections_ = 0;
        hiddenNames_ = 0;
        auto const n = flash_.sectorCount();
        if(n < Config::reserveSectors + 2U || n > Config::maxSectors) {
            return std::unexpected(Error::invalid);
        }
        files_                     = {};
        std::uint32_t maxSectorSeq = 0;
        std::uint32_t maxSeq       = 0;
        std::uint32_t garbage      = 0;
        std::uint32_t valid        = 0;
        for(std::uint32_t s = 0; s < n; ++s) {
            auto& si = sectors_[s];
            si       = {};
            std::array<std::byte, sectorHeader> h{};
            if(!flash_.read(base_(s), h)) { return std::unexpected(Error::io); }
            if(allFF(h)) {
                si.state = State::blank;
                continue;
            }
            if(get32(h, 0) != magic || crc_(0, std::span{h}.first(8)) != get32(h, 8)) {
                si.state = State::garbage;
                ++garbage;
                continue;
            }
            ++valid;
            si.erases    = get32(h, 4);
            auto const b = std::span{h}.subspan(12, 8);
            if(allFF(b)) {
                si.state = State::ready;
                continue;
            }
            if(partBCrc_(get32(b, 0), si.erases) != get32(b, 4)) {
                si.state = State::garbage;   // taken into use and cut short before any record
                continue;
            }
            si.state     = State::used;
            si.seq       = get32(b, 0);
            maxSectorSeq = std::max(maxSectorSeq, si.seq);
        }
        if(valid == 0 && garbage != 0) { return std::unexpected(Error::notFormatted); }

        // pass 1, in the order the records were written: which names exist, and in which generation
        auto const order = usedInOrder_();
        head_            = noSector;
        for(std::uint32_t k = 0; k < order.count; ++k) {
            auto const s = order.list[k];
            auto       r = scan_(s, [&](Rec const& rec) -> Result<bool> {
                maxSeq = std::max(maxSeq, rec.seq);
                decide_(rec);
                return true;
            });
            if(!r) { return std::unexpected(r.error()); }
            head_ = s;
        }
        headOff_
          = head_ != noSector && !sectors_[head_].closed ? sectors_[head_].end : F::sectorBytes;
        nextSeq_       = maxSeq + 1U;
        nextSectorSeq_ = maxSectorSeq + 1U;

        // pass 2: the current generation's segments that never got their final record
        for(std::uint32_t k = 0; k < order.count; ++k) {
            auto r = scan_(order.list[k], [&](Rec const& rec) -> Result<bool> {
                auto* e = rec.kind == Kind::data ? find_(rec.name()) : nullptr;
                if(e == nullptr || !e->alive || rec.gen != e->gen) { return true; }
                if((rec.flags & (final_ | complete)) == 0) {
                    e->markStale(rec.seg);   // open until its final record comes
                } else if((rec.flags & final_) != 0) {
                    e->unmarkStale(rec.seg);
                }
                return true;
            });
            if(!r) { return std::unexpected(r.error()); }
        }
        // pass 3: the sizes, from the segments that count
        for(std::uint32_t k = 0; k < order.count; ++k) {
            auto r = scan_(order.list[k], [&](Rec const& rec) -> Result<bool> {
                auto* e = rec.kind == Kind::data ? find_(rec.name()) : nullptr;
                if(e == nullptr || !e->alive || rec.gen != e->gen) { return true; }
                auto st = stale_(*e, rec);
                if(!st) { return std::unexpected(st.error()); }
                if(*st) { return true; }
                e->size = std::max(e->size, rec.off + rec.len);
                return true;
            });
            if(!r) { return std::unexpected(r.error()); }
        }
        mounted_ = true;
        return {};
    }

    [[nodiscard]] bool mounted() const { return mounted_; }

    /// The file's content becomes `data` - all of it, or (after a power loss) none of it.
    Result<> write(std::string_view           name,
                   std::span<std::byte const> data) {
        if(auto r = checkName_(name); !r) { return r; }
        if(data.size() > maxFileBytes) { return std::unexpected(Error::tooLarge); }
        if(find_(name) == nullptr && newEntry_(name) == nullptr) {
            return std::unexpected(Error::tooManyFiles);
        }
        if(auto r = room_(data.size()); !r) { return r; }
        auto const gen = nextSeq_;
        auto       fin = putSegment_(name, gen, gen, 0, data);
        if(!fin) { return std::unexpected(fin.error()); }
        // a collection on the way may have forgotten a removed name this write brings back
        auto* e = find_(name);
        if(e == nullptr) { e = newEntry_(name); }
        if(e == nullptr) { return std::unexpected(Error::corrupt); }
        e->alive = true;
        e->gen   = gen;
        e->size  = static_cast<std::uint32_t>(data.size());
        e->newGeneration(*fin);
        return {};
    }

    /// `data` added at the end - all of it, or none of it. A name the store does not have is created
    /// (as write() would) - unless the mount found more names than it keeps track of (Stats::hiddenNames):
    /// the name may then be one of the invisible ones, and appending to it must not replace it.
    Result<> append(std::string_view           name,
                    std::span<std::byte const> data) {
        if(auto r = checkName_(name); !r) { return r; }
        auto* e = find_(name);
        if(e == nullptr || !e->alive) {
            if(e == nullptr && hiddenNames_ != 0) { return std::unexpected(Error::tooManyFiles); }
            return write(name, data);
        }
        if(std::uint64_t{e->size} + data.size() > maxFileBytes) {
            return std::unexpected(Error::tooLarge);
        }
        if(e->rewrite) { return rewriteAppend_(*e, data); }
        if(auto r = room_(data.size()); !r) { return r; }
        auto const gen  = e->gen;
        auto const size = e->size;
        auto const seg  = nextSeq_;
        auto       fin  = putSegment_(name, gen, seg, size, data);
        e               = find_(name);
        if(!fin) {
            if(e != nullptr) { e->markStale(seg); }   // whatever of it is on the flash never counts
            return std::unexpected(fin.error());
        }
        if(e == nullptr) { return std::unexpected(Error::corrupt); }
        e->size = static_cast<std::uint32_t>(size + data.size());
        return {};
    }

    Result<> remove(std::string_view name) {
        if(auto r = checkName_(name); !r) { return r; }
        auto* e = find_(name);
        if(e == nullptr || !e->alive) { return std::unexpected(Error::notFound); }
        auto d = putRecord_(Kind::remove, 0, name, 0, 0, 0, {});
        if(!d) { return std::unexpected(d.error()); }
        e = find_(name);
        if(e == nullptr) { return std::unexpected(Error::corrupt); }
        e->alive   = false;
        e->lastSeq = *d;
        return {};
    }

    [[nodiscard]] bool exists(std::string_view name) const {
        auto const* e = findConst_(name);
        return mounted_ && e != nullptr && e->alive;
    }

    [[nodiscard]] Result<std::uint32_t> size(std::string_view name) const {
        if(!mounted_) { return std::unexpected(Error::busy); }
        auto const* e = findConst_(name);
        if(e == nullptr || !e->alive) { return std::unexpected(Error::notFound); }
        return e->size;
    }

    /// Up to `out.size()` bytes of the file from `offset`.
    Result<std::size_t> read(std::string_view     name,
                             std::uint32_t        offset,
                             std::span<std::byte> out) {
        if(!mounted_) { return std::unexpected(Error::busy); }
        auto const* e = findConst_(name);
        if(e == nullptr || !e->alive) { return std::unexpected(Error::notFound); }
        if(offset >= e->size) { return std::size_t{0}; }
        auto const  n     = std::min<std::size_t>(out.size(), e->size - offset);
        auto const  order = usedInOrder_();
        std::size_t got
          = 0;   // bytes placed; a collection's duplicate copies may count twice, never less
        for(std::uint32_t k = 0; k < order.count; ++k) {
            auto const s = order.list[k];
            auto       r = scan_(s, [&](Rec const& rec) -> Result<bool> {
                if(rec.kind != Kind::data || rec.gen != e->gen || rec.name() != name) {
                    return true;
                }
                auto st = stale_(*e, rec);
                if(!st) { return std::unexpected(st.error()); }
                if(*st) { return true; }
                auto const lo = std::max<std::uint64_t>(rec.off, offset);
                auto const hi = std::min<std::uint64_t>(std::uint64_t{rec.off} + rec.len,
                                                        std::uint64_t{offset} + n);
                if(lo >= hi) { return true; }
                auto const from = base_(s) + rec.at + recordHeader + rec.nameLen
                                + static_cast<std::uint32_t>(lo - rec.off);
                if(!flash_.read(from,
                                out.subspan(static_cast<std::size_t>(lo - offset),
                                            static_cast<std::size_t>(hi - lo))))
                {
                    return std::unexpected(Error::io);
                }
                got += static_cast<std::size_t>(hi - lo);
                return true;
            });
            if(!r) { return std::unexpected(r.error()); }
        }
        if(got < n) { return std::unexpected(Error::corrupt); }   // part of the file with no record
        return n;
    }

    /// Calls `fn(name, size)` for every file.
    template<typename Fn>
    void forEach(Fn&& fn) const {
        for(auto const& e : files_) {
            if(e.used && e.alive) { fn(e.view(), e.size); }
        }
    }

    [[nodiscard]] Stats stats() const {
        Stats st{};
        st.sectors     = flash_.sectorCount();
        st.minErases   = 0xFFFF'FFFF;
        st.collections = collections_;
        for(std::uint32_t s = 0; s < st.sectors; ++s) {
            auto const& si = sectors_[s];
            st.freeSectors += si.state != State::used ? 1U : 0U;
            st.minErases = std::min(st.minErases, si.erases);
            st.maxErases = std::max(st.maxErases, si.erases);
        }
        for(auto const& e : files_) {
            if(e.used && e.alive) {
                st.liveBytes += e.size;
                st.staleSegments += e.staleCount;
                ++st.files;
            }
        }
        st.hiddenNames = hiddenNames_;
        return st;
    }

    /// Collects the oldest sector now (normally done when space runs short).
    Result<> collect() {
        if(!mounted_) { return std::unexpected(Error::busy); }
        return collect_();
    }

private:
    enum class Kind : std::uint8_t { data = 1, remove = 3 };
    enum class State : std::uint8_t { blank, ready, used, garbage };

    static constexpr std::uint8_t final_ = 0x01;   ///< the last record of its segment
    static constexpr std::uint8_t complete
      = 0x02;   ///< a collection's copy of a record of a counting segment
    static constexpr std::uint32_t magic        = 0x5346'4C4B;   // "KLFS"
    static constexpr std::uint32_t sectorHeader = 20;
    static constexpr std::uint32_t recordHeader = 24;
    static constexpr std::uint32_t noSector     = 0xFFFF'FFFF;
    static constexpr std::uint32_t payload      = F::sectorBytes - sectorHeader;
    static constexpr std::uint32_t maxFileBytes = 0x7FFF'FFFF;
    /// A flash page (the RP2040/RP2350 boot ROM programs whole 256-byte pages, RP2350 data sheet
    /// 5.4.8.11): a record is programmed in pieces that never cross one.
    static constexpr std::uint32_t stageBytes = 256;

    static_assert(F::sectorBytes >= 512 && F::sectorBytes % 4 == 0,
                  "sectors of at least 512 bytes");
    static_assert(Config::maxName < 256);

    struct SectorInfo {
        std::uint32_t seq{};
        std::uint32_t erases{};
        std::uint32_t end{sectorHeader};   ///< first byte after the last good record
        State         state{State::blank};
        bool          closed{};    ///< a bad record: nothing more goes here
        bool          scanned{};   ///< its records' CRCs checked and its end known
    };

    struct Entry {
        bool used{};
        bool alive{};
        /// The next append rewrites the file whole under a new generation (a stale list that ran over).
        bool rewrite{};
        /// The stale list ran over: a segment not in it may still be stale, and only the flash can tell
        /// (Store::stale_). Cleared with the next generation.
        bool                              overflowed{};
        std::uint8_t                      nameLen{};
        std::uint8_t                      staleCount{};
        std::array<char, Config::maxName> name{};
        std::uint32_t                     gen{};
        std::uint32_t                     size{};
        std::uint32_t lastSeq{};   ///< seq of the final or delete record that decides
        std::array<std::uint32_t, Config::maxStaleSegments> stale{};

        [[nodiscard]] std::string_view view() const { return {name.data(), nameLen}; }

        /// In the list. Not the whole truth once `overflowed`: ask Store::stale_.
        [[nodiscard]] bool listedStale(std::uint32_t seg) const {
            return std::find(stale.begin(), stale.begin() + staleCount, seg)
                != stale.begin() + staleCount;
        }

        void markStale(std::uint32_t seg) {
            if(listedStale(seg)) { return; }
            if(staleCount == stale.size()) {
                // the segment is not forgotten - it is answered from the flash from now on - and the
                // next append starts a new generation, which leaves every old segment behind
                overflowed = true;
                rewrite    = true;
                return;
            }
            stale[staleCount++] = seg;
        }

        /// A new generation: nothing of the old one counts any more.
        void newGeneration(std::uint32_t finalSeq) {
            lastSeq    = finalSeq;
            staleCount = 0;
            rewrite    = false;
            overflowed = false;
        }

        void unmarkStale(std::uint32_t seg) {
            auto const it = std::find(stale.begin(), stale.begin() + staleCount, seg);
            if(it == stale.begin() + staleCount) { return; }
            *it = stale[--staleCount];
        }
    };

    /// A record as scan_() hands it out: its header and name (the payload stays on the flash).
    struct Rec {
        std::uint32_t at{};   ///< offset in its sector
        std::uint32_t seq{};
        Kind          kind;   // no default: scan_() builds a Rec from the header
        std::uint8_t  nameLen{};
        std::uint8_t  flags{};
        std::uint32_t gen{};
        std::uint32_t seg{};
        std::uint32_t off{};
        std::uint32_t len{};
        std::array<char, Config::maxName> nameBuf{};

        [[nodiscard]] std::string_view name() const { return {nameBuf.data(), nameLen}; }
    };

    struct Order {
        std::array<std::uint32_t, Config::maxSectors> list{};
        std::uint32_t                                 count{};
    };

    F&                                         flash_;
    bool                                       mounted_{};
    bool                                       inCollect_{};
    std::array<SectorInfo, Config::maxSectors> sectors_{};
    std::array<Entry, Config::maxFiles>        files_{};
    std::uint32_t                              head_{noSector};
    std::uint32_t                              headOff_{};
    std::uint32_t                              nextSeq_{1};
    std::uint32_t                              nextSectorSeq_{1};
    std::uint32_t                              collections_{};
    std::uint32_t                              hiddenNames_{};

    static bool allFF(std::span<std::byte const> b) {
        return std::ranges::all_of(b, [](std::byte x) { return x == std::byte{0xFF}; });
    }

    static constexpr std::uint32_t align4(std::uint64_t v) {
        return static_cast<std::uint32_t>((v + 3U) & ~std::uint64_t{3});
    }

    static constexpr std::uint32_t recordBytes(std::size_t nameLen,
                                               std::size_t len) {
        return align4(std::uint64_t{recordHeader} + nameLen + len + 4U);
    }

    [[nodiscard]] std::uint32_t base_(std::uint32_t s) const { return s * F::sectorBytes; }

    // every record and sector CRC: the configured engine (StoreDefaults::Crc), chained as zlib's crc32
    static std::uint32_t crc_(std::uint32_t              previous,
                              std::span<std::byte const> piece) {
        return Config::Crc::crc32(previous, piece);
    }

    static std::uint32_t partBCrc_(std::uint32_t seq,
                                   std::uint32_t erases) {
        std::array<std::byte, 8> sb{};
        set32(sb, 0, seq);
        set32(sb, 4, erases);
        return crc_(0, sb);
    }

    [[nodiscard]] Result<> checkName_(std::string_view name) const {
        if(!mounted_) { return std::unexpected(Error::busy); }
        if(name.empty() || name.size() > Config::maxName || name.contains('\0')) {
            return std::unexpected(Error::nameInvalid);
        }
        return {};
    }

    // The slot of the file `name`, files_.size() for none: one search for find_ and findConst_.
    [[nodiscard]] std::size_t slotOf_(std::string_view name) const {
        std::size_t i = 0;
        while(i != files_.size() && !(files_[i].used && files_[i].view() == name)) { ++i; }
        return i;
    }

    Entry* find_(std::string_view name) FS_LIFETIMEBOUND {
        auto const i = slotOf_(name);
        return i != files_.size() ? &files_[i] : nullptr;
    }

    [[nodiscard]] Entry const* findConst_(std::string_view name) const FS_LIFETIMEBOUND {
        auto const i = slotOf_(name);
        return i != files_.size() ? &files_[i] : nullptr;
    }

    Entry* newEntry_(std::string_view name) FS_LIFETIMEBOUND {
        for(auto& e : files_) {
            if(!e.used) {
                e         = {};
                e.used    = true;
                e.nameLen = static_cast<std::uint8_t>(name.size());
                std::ranges::copy(name, e.name.begin());
                return &e;
            }
        }
        return nullptr;
    }

    /// Pass 1: the final record of a write, or a delete record - the newest one of a name decides.
    void decide_(Rec const& r) {
        bool const writeDone = r.kind == Kind::data && (r.flags & final_) != 0 && r.seg == r.gen;
        if(!writeDone && r.kind != Kind::remove) { return; }
        auto* e = find_(r.name());
        if(e == nullptr) {
            e = newEntry_(r.name());
            if(e == nullptr) {
                // more names than MaxFiles: this one is invisible - counted, so that the store says so
                // (Stats::hiddenNames) and append() does not take it for a new name
                ++hiddenNames_;
                return;
            }
        }
        if(r.seq < e->lastSeq) { return; }
        e->alive = writeDone;
        if(writeDone) {
            e->gen  = r.gen;
            e->size = 0;   // pass 3 adds it up
            e->newGeneration(r.seq);
        } else {
            e->lastSeq = r.seq;
        }
    }

    /// Is the data record `r` of entry `e`'s generation part of a segment that never got its final
    /// record? The entry's list answers when it is complete; when it ran over, the flash is asked: a
    /// segment counts iff one of its records carries Final (or Complete, a collection's copy of a
    /// counting segment's record).
    Result<bool> stale_(Entry const& e,
                        Rec const&   r) {
        if(e.listedStale(r.seg)) { return true; }
        if(!e.overflowed) { return false; }
        if((r.flags & (final_ | complete)) != 0) { return false; }
        bool       completeHere = false;
        auto const order        = usedInOrder_();
        for(std::uint32_t k = 0; k < order.count && !completeHere; ++k) {
            auto sc = scan_(order.list[k], [&](Rec const& x) -> Result<bool> {
                if(x.kind == Kind::data && x.gen == r.gen && x.seg == r.seg
                   && (x.flags & (final_ | complete)) != 0 && x.name() == r.name())
                {
                    completeHere = true;
                }
                return !completeHere;
            });
            if(!sc) { return std::unexpected(sc.error()); }
        }
        return !completeHere;
    }

    Result<> writePartA_(std::uint32_t s,
                         std::uint32_t erases) {
        std::array<std::byte, 12> a{};
        set32(a, 0, magic);
        set32(a, 4, erases);
        set32(a, 8, crc_(0, std::span{a}.first(8)));
        if(!flash_.program(base_(s), a)) { return std::unexpected(Error::io); }
        sectors_[s] = SectorInfo{.erases = erases, .state = State::ready};
        return {};
    }

    /// The used sectors, oldest first.
    [[nodiscard]] Order usedInOrder_() const {
        Order o{};
        for(std::uint32_t s = 0; s < flash_.sectorCount(); ++s) {
            if(sectors_[s].state != State::used) { continue; }
            auto i = o.count++;
            while(i > 0 && sectors_[o.list[i - 1]].seq > sectors_[s].seq) {
                o.list[i] = o.list[i - 1];
                --i;
            }
            o.list[i] = s;
        }
        return o;
    }

    /// Walks the good records of sector `s` (the first time: checks each CRC and finds where they end); `fn`
    /// returns false to stop, or an error.
    template<typename Fn>
    Result<> scan_(std::uint32_t s,
                   Fn&&          fn) {
        auto&         si     = sectors_[s];
        bool const    verify = !si.scanned;
        std::uint32_t at     = sectorHeader;
        while(at + recordHeader + 4U <= F::sectorBytes) {
            if(!verify && at >= si.end) { break; }
            std::array<std::byte, recordHeader> h{};
            if(!flash_.read(base_(s) + at, h)) { return std::unexpected(Error::io); }
            if(verify && allFF(h)) { break; }   // the end of what was written
            Rec        r{.at      = at,
                         .seq     = get32(h, 0),
                         .kind    = static_cast<Kind>(std::to_integer<std::uint8_t>(h[4])),
                         .nameLen = std::to_integer<std::uint8_t>(h[5]),
                         .flags   = std::to_integer<std::uint8_t>(h[6]),
                         .gen     = get32(h, 8),
                         .seg     = get32(h, 12),
                         .off     = get32(h, 16),
                         .len     = get32(h, 20),
                         .nameBuf = {}};
            bool const sane
              = (r.kind == Kind::data || r.kind == Kind::remove) && r.nameLen != 0
             && r.nameLen <= Config::maxName && h[7] == std::byte{0}
             && (r.flags & ~(final_ | complete)) == 0
             && r.len <= F::sectorBytes   // first: a cut-short header's length can be anything
             && std::uint64_t{at} + recordBytes(r.nameLen, r.len) <= F::sectorBytes
             && (r.kind == Kind::data || r.len == 0)
             && std::uint64_t{r.off} + r.len <= maxFileBytes;
            if(!sane) {
                if(verify) { si.closed = true; }
                break;
            }
            if(!flash_.read(base_(s) + at + recordHeader,
                            std::as_writable_bytes(std::span{r.nameBuf}.first(r.nameLen))))
            {
                return std::unexpected(Error::io);
            }
            if(verify) {
                // the CRC over header, name and payload, read in pieces
                auto crc = crc_(0, h);
                crc      = crc_(crc, std::as_bytes(std::span{r.nameBuf}.first(r.nameLen)));
                std::array<std::byte, 64> buf{};
                auto const                payloadAt = base_(s) + at + recordHeader + r.nameLen;
                for(std::uint32_t k = 0; k < r.len; k += static_cast<std::uint32_t>(buf.size())) {
                    auto const m
                      = std::min<std::uint32_t>(static_cast<std::uint32_t>(buf.size()), r.len - k);
                    if(!flash_.read(payloadAt + k, std::span{buf}.first(m))) {
                        return std::unexpected(Error::io);
                    }
                    crc = crc_(crc, std::span{buf}.first(m));
                }
                std::array<std::byte, 4> stored{};
                if(!flash_.read(payloadAt + r.len, stored)) { return std::unexpected(Error::io); }
                if(get32(stored, 0) != crc) {
                    si.closed = true;
                    break;
                }
            }
            at += recordBytes(r.nameLen, r.len);
            if(verify) { si.end = at; }
            auto go = fn(r);
            if(!go) { return std::unexpected(go.error()); }
            if(!*go) { break; }
        }
        if(verify) {
            si.scanned = true;
            if(si.end + recordHeader + 4U > F::sectorBytes) { si.closed = true; }
        }
        return {};
    }

    // ---- writing ------------------------------------------------------------------------------

    [[nodiscard]] std::uint32_t freeSectors_() const {
        std::uint32_t n = 0;
        for(std::uint32_t s = 0; s < flash_.sectorCount(); ++s) {
            n += sectors_[s].state != State::used ? 1U : 0U;
        }
        return n;
    }

    /// Is there room for `bytes` more file content, counting what collections can free? Conservative: the old
    /// content of a file being replaced counts until the new one is complete.
    [[nodiscard]] Result<> room_(std::size_t bytes) const {
        auto const    chunk = payload - recordBytes(Config::maxName, 0);
        std::uint64_t live  = 0;
        for(auto const& e : files_) {
            if(!e.used) { continue; }
            live += recordBytes(e.nameLen, 0);
            if(e.alive) {
                live += std::uint64_t{e.size} + (e.size / chunk + 1U) * recordBytes(e.nameLen, 0);
            }
        }
        live += bytes + (bytes / chunk + 2U) * recordBytes(Config::maxName, 0);
        // the reserve, and one more for the head's unusable tail
        auto const usable
          = std::uint64_t{flash_.sectorCount() - Config::reserveSectors - 1U} * payload;
        if(live > usable) { return std::unexpected(Error::noSpace); }
        return {};
    }

    /// The records of one segment, the last one flagged final; returns the final record's seq.
    Result<std::uint32_t> putSegment_(std::string_view           name,
                                      std::uint32_t              gen,
                                      std::uint32_t              seg,
                                      std::uint32_t              offset,
                                      std::span<std::byte const> data) {
        auto const maxChunk = payload - recordBytes(name.size(), 0);
        for(;;) {
            // what still fits in the head, else a full chunk in the next sector
            auto const left = headOff_ < F::sectorBytes ? F::sectorBytes - headOff_ : 0U;
            auto       n = static_cast<std::uint32_t>(std::min<std::size_t>(data.size(), maxChunk));
            if(left > recordBytes(name.size(), 0) + 64U) {   // not worth a record for a few bytes
                n = std::min(n, (left - recordBytes(name.size(), 0)) & ~3U);
            }
            bool const last = n == data.size();
            auto       r    = putRecord_(Kind::data,
                                         last ? final_ : std::uint8_t{0},
                                         name,
                                         gen,
                                         seg,
                                         offset,
                                         data.first(n));
            if(!r || last) { return r; }
            offset += n;
            data = data.subspan(n);
        }
    }

    /// Appends one record to the head; returns its seq.
    Result<std::uint32_t> putRecord_(Kind                       kind,
                                     std::uint8_t               flags,
                                     std::string_view           name,
                                     std::uint32_t              gen,
                                     std::uint32_t              seg,
                                     std::uint32_t              off,
                                     std::span<std::byte const> payloadArg) {
        return putRecordFrom_(kind,
                              flags,
                              name,
                              gen,
                              seg,
                              off,
                              static_cast<std::uint32_t>(payloadArg.size()),
                              [&](std::uint32_t at, std::span<std::byte> buf) -> bool {
                                  std::ranges::copy(payloadArg.subspan(at, buf.size()),
                                                    buf.begin());
                                  return true;
                              });
    }

    template<typename Source>
    Result<std::uint32_t> putRecordFrom_(Kind             kind,
                                         std::uint8_t     flags,
                                         std::string_view name,
                                         std::uint32_t    gen,
                                         std::uint32_t    seg,
                                         std::uint32_t    off,
                                         std::uint32_t    len,
                                         Source&&         source) {
        auto const total = recordBytes(name.size(), len);
        if(total > payload) { return std::unexpected(Error::tooLarge); }
        if(head_ == noSector || sectors_[head_].closed || headOff_ + total > F::sectorBytes) {
            if(auto r = newHead_(); !r) { return std::unexpected(r.error()); }
        }
        auto const                                            seq  = nextSeq_++;
        auto const                                            addr = base_(head_) + headOff_;
        std::array<std::byte, recordHeader + Config::maxName> h{};
        set32(h, 0, seq);
        h[4] = std::byte{static_cast<std::uint8_t>(kind)};
        h[5] = std::byte{static_cast<std::uint8_t>(name.size())};
        h[6] = std::byte{flags};
        set32(h, 8, gen);
        set32(h, 12, seg);
        set32(h, 16, off);
        set32(h, 20, len);
        for(std::size_t i = 0; i < name.size(); ++i) {
            h[recordHeader + i] = std::byte{static_cast<std::uint8_t>(name[i])};
        }
        auto const head = std::span{h}.first(recordHeader + name.size());
        auto       crc  = crc_(0, head);
        // from here on anything that fails leaves a record a later mount will not take: close the sector
        auto const fail = [&](Error e) -> Result<std::uint32_t> {
            sectors_[head_].closed = true;
            return std::unexpected(e);
        };
        // The record goes out in one program per flash page it touches: header, name, payload and CRC
        // are gathered in a page-sized stage that is written when it reaches a page boundary or the
        // record ends. A page is thus programmed once for every record that touches it (a 32-byte
        // record: once), not three times a record as before (header, payload, CRC each on its own).
        std::array<std::byte, stageBytes> stage{};
        std::uint32_t                     stageAt = addr;   // the flash address of stage[0]
        std::uint32_t                     staged  = 0;
        auto const                        flush   = [&]() -> bool {
            if(staged == 0) { return true; }
            bool const ok = flash_.program(stageAt, std::span{stage}.first(staged));
            stageAt += staged;
            staged = 0;
            return ok;
        };
        // bytes to the next page boundary from where the stage ends
        auto const room
          = [&]() -> std::uint32_t { return stageBytes - (stageAt + staged) % stageBytes; };
        auto const put = [&](std::span<std::byte const> bytes) -> bool {
            while(!bytes.empty()) {
                auto const n
                  = std::min<std::uint32_t>(static_cast<std::uint32_t>(bytes.size()), room());
                std::ranges::copy(bytes.first(n),
                                  stage.begin() + static_cast<std::ptrdiff_t>(staged));
                staged += n;
                bytes = bytes.subspan(n);
                if(room() == stageBytes && !flush()) { return false; }
            }
            return true;
        };
        if(!put(head)) { return fail(Error::io); }
        for(std::uint32_t k = 0; k < len;) {
            auto const n   = std::min<std::uint32_t>(len - k, room());
            auto const dst = std::span{stage}.subspan(staged, n);
            if(!source(k, dst)) { return fail(Error::io); }
            crc = crc_(crc, dst);
            staged += n;
            k += n;
            if(room() == stageBytes && !flush()) { return fail(Error::io); }
        }
        std::array<std::byte, 4> c{};
        set32(c, 0, crc);
        if(!put(c) || !flush()) { return fail(Error::io); }
        headOff_ += total;
        auto& si   = sectors_[head_];
        si.end     = headOff_;
        si.scanned = true;
        if(headOff_ + recordHeader + 4U > F::sectorBytes) { si.closed = true; }
        return seq;
    }

    /// Takes the next free sector after the head (round robin) as the new head, collecting first when that
    /// would leave fewer than ReserveSectors free.
    Result<> newHead_() {
        if(!inCollect_) {
            for(std::uint32_t tries = 0; freeSectors_() <= Config::reserveSectors; ++tries) {
                // a round of the whole region can pass without gain when the garbage is in the newest sectors
                if(tries > 2U * flash_.sectorCount()) { return std::unexpected(Error::noSpace); }
                if(auto r = collect_(); !r) { return r; }
            }
        }
        auto const n     = flash_.sectorCount();
        auto const start = head_ == noSector ? 0U : head_ + 1U;
        for(std::uint32_t k = 0; k < n; ++k) {
            auto const s  = (start + k) % n;
            auto&      si = sectors_[s];
            if(si.state == State::used) { continue; }
            if(auto r = prepare_(s); !r) { return r; }
            // part B: this sector's place in the order
            std::array<std::byte, 8> b{};
            set32(b, 0, nextSectorSeq_);
            set32(b, 4, partBCrc_(nextSectorSeq_, si.erases));
            if(!flash_.program(base_(s) + 12, b)) {
                si.state = State::garbage;
                return std::unexpected(Error::io);
            }
            si       = SectorInfo{.seq     = nextSectorSeq_++,
                                  .erases  = si.erases,
                                  .end     = sectorHeader,
                                  .state   = State::used,
                                  .scanned = true};
            head_    = s;
            headOff_ = sectorHeader;
            return {};
        }
        return std::unexpected(Error::noSpace);
    }

    /// A free sector made ready: erased (again) unless everything after part A is blank, part A written.
    Result<> prepare_(std::uint32_t s) {
        auto& si = sectors_[s];
        if(si.state == State::ready || si.state == State::blank) {
            auto const from  = si.state == State::ready ? 12U : 0U;
            auto       blank = blankFrom_(s, from);
            if(!blank) { return std::unexpected(blank.error()); }
            if(*blank) {
                return si.state == State::ready ? Result<>{} : writePartA_(s, si.erases + 1U);
            }
        }
        auto const erases = si.erases + 1U;
        if(!flash_.erase(s)) {
            si.state = State::garbage;
            return std::unexpected(Error::io);
        }
        return writePartA_(s, erases);
    }

    Result<bool> blankFrom_(std::uint32_t s,
                            std::uint32_t from) {
        std::array<std::byte, 64> buf{};
        for(std::uint32_t at = from; at < F::sectorBytes;
            at += static_cast<std::uint32_t>(buf.size()))
        {
            auto const m = std::min<std::uint32_t>(static_cast<std::uint32_t>(buf.size()),
                                                   F::sectorBytes - at);
            if(!flash_.read(base_(s) + at, std::span{buf}.first(m))) {
                return std::unexpected(Error::io);
            }
            if(!allFF(std::span{buf}.first(m))) { return false; }
        }
        return true;
    }

    /// Is `r` (a record in sector `s`) still part of a file?
    Result<bool> live_(std::uint32_t s,
                       Rec const&    r) {
        auto const* e = find_(r.name());
        if(e == nullptr) { return false; }
        if(r.kind == Kind::data) {
            if(!e->alive || r.gen != e->gen) { return false; }
            auto st = stale_(*e, r);
            if(!st) { return std::unexpected(st.error()); }
            return !*st;
        }
        if(e->alive || r.seq != e->lastSeq) { return false; }
        // a delete record is needed while any other sector still has records of its name
        bool elsewhere = false;
        for(std::uint32_t o = 0; o < flash_.sectorCount() && !elsewhere; ++o) {
            if(o == s || sectors_[o].state != State::used) { continue; }
            auto sc = scan_(o, [&](Rec const& x) -> Result<bool> {
                if(x.name() == r.name()) { elsewhere = true; }
                return !elsewhere;
            });
            if(!sc) { return std::unexpected(sc.error()); }
        }
        return elsewhere;
    }

    /// Is there a copy of the data record `r` of sector `s` in another sector already - a collection the
    /// power cut before it could erase `s`? Then the copy is the live one, and `r` need not be copied again.
    /// Without this every retry of that collection copied the whole victim once more: two cuts in a row
    /// used up the reserve sectors and every write ended in noSpace (the power-cut test, scenario 123).
    Result<bool> copiedElsewhere_(std::uint32_t s,
                                  Rec const&    r) {
        bool found = false;
        for(std::uint32_t o = 0; o < flash_.sectorCount() && !found; ++o) {
            if(o == s || sectors_[o].state != State::used) { continue; }
            auto sc = scan_(o, [&](Rec const& x) -> Result<bool> {
                if(x.kind == Kind::data && (x.flags & complete) != 0 && x.gen == r.gen
                   && x.seg == r.seg && x.off == r.off && x.len == r.len && x.name() == r.name())
                {
                    found = true;
                }
                return !found;
            });
            if(!sc) { return std::unexpected(sc.error()); }
        }
        return found;
    }

    /// The oldest sector that can be collected: its live records copied to the head, then erased. When
    /// the oldest one's copies have nowhere to go (the head closed or full and no sector free - two power
    /// cuts in a row, each inside a copy, leave that), the next oldest is tried, and so on: a sector with
    /// nothing live needs no copies and frees itself. The copies a failed try made stay as duplicates
    /// that the next try of that sector skips (copiedElsewhere_).
    Result<> collect_() {
        auto const order = usedInOrder_();
        for(std::uint32_t k = 0; k < order.count; ++k) {
            auto const victim = order.list[k];
            if(victim == head_) { continue; }
            auto r = collectSector_(victim);
            if(r || r.error() != Error::noSpace) { return r; }
        }
        return std::unexpected(Error::noSpace);
    }

    Result<> collectSector_(std::uint32_t victim) {
        inCollect_      = true;
        auto const done = [&](Result<> r) {
            inCollect_ = false;
            return r;
        };
        // names whose last delete record is dropped here: forgotten after the erase
        std::array<bool, Config::maxFiles> forget{};
        auto                               sc = scan_(victim, [&](Rec const& r) -> Result<bool> {
            auto l = live_(victim, r);
            if(!l) { return std::unexpected(l.error()); }
            if(!*l) {
                if(r.kind == Kind::remove) {
                    auto* e = find_(r.name());
                    if(e != nullptr && !e->alive && r.seq == e->lastSeq) {
                        forget[static_cast<std::size_t>(e - files_.data())] = true;
                    }
                }
                return true;
            }
            if(r.kind == Kind::data) {
                auto dup = copiedElsewhere_(victim, r);
                if(!dup) { return std::unexpected(dup.error()); }
                if(*dup) { return true; }   // already copied by a collection the power cut short
            }
            auto const payloadAt = base_(victim) + r.at + recordHeader + r.nameLen;
            // a copied data record counts on its own: its segment is known to be complete
            auto const flags
              = r.kind == Kind::data ? static_cast<std::uint8_t>(r.flags | complete) : r.flags;
            auto c = putRecordFrom_(r.kind,
                                    flags,
                                    r.name(),
                                    r.gen,
                                    r.seg,
                                    r.off,
                                    r.len,
                                    [&](std::uint32_t at, std::span<std::byte> buf) {
                                        return flash_.read(payloadAt + at, buf);
                                    });
            if(!c) { return std::unexpected(c.error()); }
            // the copy of the deciding record decides now
            auto* e = find_(r.name());
            if(e != nullptr && r.seq == e->lastSeq) { e->lastSeq = *c; }
            return true;
        });
        if(!sc) { return done(std::unexpected(sc.error())); }
        auto const erases = sectors_[victim].erases + 1U;
        if(!flash_.erase(victim)) {
            sectors_[victim].state = State::garbage;
            return done(std::unexpected(Error::io));
        }
        if(auto r = writePartA_(victim, erases); !r) { return done(r); }
        for(std::size_t i = 0; i < files_.size(); ++i) {
            if(forget[i]) { files_[i] = {}; }
        }
        ++collections_;
        return done({});
    }

    /// An append to a file with more stale segments than it can remember: the whole file again under a new
    /// generation, the new bytes behind it, as one segment.
    Result<> rewriteAppend_(Entry&                     e,
                            std::span<std::byte const> data) {
        if(auto r = room_(std::size_t{e.size} + data.size()); !r) { return r; }
        std::array<char, Config::maxName> nameCopy{};
        std::ranges::copy(e.view(), nameCopy.begin());
        std::string_view const n{nameCopy.data(), e.nameLen};
        auto const             oldSize = e.size;
        auto const             gen     = nextSeq_;
        auto const             size    = static_cast<std::uint32_t>(oldSize + data.size());
        // the old content, then the new bytes, in records of this segment: only the last one final
        std::array<std::byte, 256> buf{};
        for(std::uint32_t at = 0; at < oldSize;) {
            auto const m
              = std::min<std::uint32_t>(static_cast<std::uint32_t>(buf.size()), oldSize - at);
            auto got = read(n, at, std::span{buf}.first(m));
            if(!got) { return std::unexpected(got.error()); }
            auto const lastOne = data.empty() && at + m == oldSize;
            auto       r       = putRecord_(Kind::data,
                                            lastOne ? final_ : std::uint8_t{0},
                                            n,
                                            gen,
                                            gen,
                                            at,
                                            std::span{buf}.first(m));
            if(!r) { return std::unexpected(r.error()); }
            at += m;
        }
        std::uint32_t last = nextSeq_ - 1U;
        if(!data.empty() || oldSize == 0) {
            auto fin = putSegment_(n, gen, gen, oldSize, data);
            if(!fin) { return std::unexpected(fin.error()); }
            last = *fin;
        }
        auto* f = find_(n);
        if(f == nullptr) { return std::unexpected(Error::corrupt); }
        f->gen  = gen;
        f->size = size;
        f->newGeneration(last);
        return {};
    }
};

}   // namespace fs::log

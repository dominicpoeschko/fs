// What a card that fails or a volume that is damaged does to the library: every such case must end in an error (io,
// corrupt) or a correct result - never a hang, a crash, or undefined behaviour (this runs under ASan/UBSan).
#include "Check.hpp"
#include "Host.hpp"
#include "Ram.hpp"

#include <fs/fat/Format.hpp>
#include <fs/fat/Volume.hpp>
#include <string>
#include <vector>

using namespace fs;
using namespace fs::fat;
using namespace fs::test;

namespace {

using Vol = Volume<RamBlockDevice, VolumeDefaults>;

RamBlockDevice freshVolume() {
    RamBlockDevice dev{40U * 2048U};
    static_cast<void>(format(dev, FormatOptions{.partition = false}));
    return dev;
}

void writeFile(Vol&        v,
               char const* path,
               std::size_t size) {
    std::vector<std::byte> data(size, std::byte{0x5A});
    auto                   f = v.open(path, Open::write);
    if(f) {
        static_cast<void>(v.write(*f, data));
        static_cast<void>(v.close(*f));
    }
}

/// The FAT entry of cluster `c` in the first FAT, written directly into the image.
void poke(RamBlockDevice& dev,
          Vol const&      v,
          std::uint32_t   c,
          std::uint32_t   value) {
    // superfloppy: the BPB is block 0
    auto const b   = std::span<std::byte const>{dev.bytes()}.first(blockBytes);
    auto const fat = std::size_t{le16(b, Bpb::rsvdSecCnt)} * blockBytes;
    put32(std::span{dev.bytes()}, fat + std::size_t{c} * 4U, value);
    static_cast<void>(v);
}

}   // namespace

int main() {
    testCase("FSInfo says 0 free clusters while the FAT has plenty: the volume is not read-only");
    {
        auto dev = freshVolume();
        // superfloppy: the BPB is block 0, FSInfo the sector it names (fatgen:551: the count "is not
        // necessarily correct")
        auto const b   = std::span<std::byte const>{dev.bytes()}.first(blockBytes);
        auto const fsi = std::size_t{le16(b, Bpb::fsInfo)} * blockBytes;
        put32(std::span{dev.bytes()}, fsi + FsInfo::freeCount, 0);
        Vol v{dev};
        check(v.mount().has_value(), "mounts");
        writeFile(v, "/still writable.bin", 5000);
        auto const st = v.stat("/still writable.bin");
        check(st.has_value() && st->size == 5000, "a file was written all the same");
        auto const counted = v.countFreeClusters();
        check(counted.has_value() && *counted > 0, "the count is corrected from the FAT");
        check(v.unmount().has_value(), "unmount");
        auto const after = le32(std::span<std::byte const>{dev.bytes()}.subspan(fsi, blockBytes),
                                FsInfo::freeCount);
        check(after == *counted, "and written back to FSInfo");
    }

    testCase("the device stops writing after N blocks, for every N of a whole operation");
    {
        for(std::int64_t n = 0; n < 60; ++n) {
            auto dev = freshVolume();
            Vol  v{dev};
            if(!v.mount()) { continue; }
            dev.writesLeft = n;
            // make a directory with a long name, a file in it, write 20 KB, close
            auto const             a = v.mkdir("/a directory");
            auto                   f = v.open("/a directory/some file.bin", Open::write);
            std::vector<std::byte> data(20000, std::byte{1});
            Result<std::size_t>    w = std::unexpected(Error::io);
            if(f) { w = v.write(*f, data); }
            Result<> c = std::unexpected(Error::io);
            if(f) { c = v.close(*f); }
            bool const allOk = a && f && w && c;
            if(!allOk) {
                auto const e = !a ? a.error() : !f ? f.error() : !w ? w.error() : c.error();
                check(e == Error::io,
                      "a refused write is Error::io, not " + std::string{name(e)}
                        + " (n=" + std::to_string(n) + ")");
            }
            // the device comes back: the library must still work without crashing, whatever it left behind
            dev.writesLeft = -1;
            static_cast<void>(v.unmount());
            Vol again{dev};
            if(again.mount()) {
                auto d = again.openDir("/");
                for(int i = 0; d && i < 100; ++i) {
                    auto e = again.readDir(*d);
                    if(!e || !*e) { break; }
                }
            }
        }
    }

    testCase("reads that fail");
    {
        auto dev = freshVolume();
        Vol  v{dev};
        check(v.mount().has_value(), "mount");
        writeFile(v, "/file.bin", 5000);
        check(v.unmount().has_value(), "unmount");
        dev.failReads = true;
        Vol w{dev};
        check(w.mount().error() == Error::io, "mount: io");
        dev.failReads = false;
        check(w.mount().has_value(), "mount again");
        auto f = w.open("/file.bin", Open::read);
        check(f.has_value(), "open");
        dev.failReads = true;
        std::array<std::byte, 4096> buf{};
        auto const                  r = w.read(*f, buf);
        check(!r && r.error() == Error::io, "read: io");
    }

    testCase("a cluster chain that loops");
    {
        auto dev = freshVolume();
        Vol  v{dev};
        check(v.mount().has_value(), "mount");
        writeFile(v, "/loop.bin", 3000);   // 6 clusters of 512 bytes: 3, 4, 5, 6, 7, 8
        auto const st = v.stat("/loop.bin");
        check(st.has_value(), "stat");
        check(v.unmount().has_value(), "unmount");
        poke(dev,
             v,
             st->firstCluster + 2U,
             st->firstCluster);   // the third points back at the first
        Vol w{dev};
        check(w.mount().has_value(), "mount");
        check(w.remove("/loop.bin").error() == Error::corrupt, "freeing a loop stops: corrupt");
    }

    testCase("a chain that points outside the volume, and one that ends early");
    {
        auto dev = freshVolume();
        Vol  v{dev};
        check(v.mount().has_value(), "mount");
        writeFile(v, "/out.bin", 3000);
        writeFile(v, "/short.bin", 3000);
        auto const out = v.stat("/out.bin");
        auto const sh  = v.stat("/short.bin");
        check(v.unmount().has_value(), "unmount");
        poke(dev, v, out->firstCluster, 0x0FFF'FFF0U);   // a cluster number far past the end
        poke(dev, v, sh->firstCluster + 1U, eoc);        // two clusters for 3000 bytes
        Vol w{dev};
        check(w.mount().has_value(), "mount");
        std::array<std::byte, 4096> buf{};
        auto                        f = w.open("/out.bin", Open::read);
        auto                        r = w.read(*f, buf);
        check(!r && r.error() == Error::corrupt, "read into nowhere: corrupt");
        static_cast<void>(w.close(*f));
        f = w.open("/short.bin", Open::read);
        r = w.read(*f, buf);
        check(!r && r.error() == Error::corrupt, "a file bigger than its chain: corrupt");
    }

    testCase("a long name whose checksum does not match is ignored (an orphan, fatgen:788)");
    {
        auto dev = freshVolume();
        Vol  v{dev};
        check(v.mount().has_value(), "mount");
        writeFile(v, "/a long name.txt", 10);
        check(v.unmount().has_value(), "unmount");
        // the root is cluster 2, right after the FATs; its first entry is the long entry: break its checksum
        auto const b = std::span<std::byte const>{dev.bytes()}.first(blockBytes);
        auto const data
          = (std::size_t{le16(b, Bpb::rsvdSecCnt)} + std::size_t{2} * le32(b, Bpb::fatSz32))
          * blockBytes;
        dev.bytes()[data + Ldir::chksum] ^= std::byte{0xFF};
        Vol w{dev};
        check(w.mount().has_value(), "mount");
        check(w.stat("/a long name.txt").error() == Error::notFound, "the long name is gone");
        auto d = w.openDir("/");
        auto e = w.readDir(*d);
        check(e && *e && (*e)->name() == "ALONGN~1.TXT",
              "the short alias is still there: "
                + (e && *e ? std::string{(*e)->name()} : std::string{"-"}));
    }

    testCase("handles: closed, reused slot, too many");
    {
        auto dev = freshVolume();
        Vol  v{dev};
        check(v.mount().has_value(), "mount");
        writeFile(v, "/f", 10);
        auto a = v.open("/f", Open::read);
        check(v.open("/f", Open::read).error() == Error::busy, "a file is open once");
        check(v.close(*a).has_value(), "close");
        check(v.read(*a, {}).error() == Error::badHandle, "a closed handle");
        auto b = v.open("/f", Open::read);
        check(b && b->slot == a->slot && v.read(*a, {}).error() == Error::badHandle,
              "the old handle stays dead when the slot is reused");
        check(v.remove("/f").error() == Error::busy, "an open file is not removed");
        std::array<File, 3> g{};
        for(int i = 0; i < 3; ++i) {
            g[static_cast<std::size_t>(i)]
              = v.open("/g" + std::to_string(i), Open::write).value_or(File{});
        }
        check(v.open("/h", Open::write).error() == Error::tooManyOpen, "MaxOpenFiles");
        for(auto const h : g) { static_cast<void>(v.close(h)); }
        check(v.open("/nope", Open::read).error() == Error::notFound, "not there");
        check(v.open("/f/x", Open::read).error() == Error::notDirectory, "through a file");
        check(v.open("/", Open::read).error() == Error::isDirectory, "the root");
        check(v.open("/bad:name", Open::write).error() == Error::nameInvalid, "a ':'");
    }
    return finish();
}

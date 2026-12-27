// Both directions against the host's FAT: what this library writes, fsck.fat must pass and mtools must read back byte
// for byte under the same names; what mtools writes, this library must list and read.
#include "Check.hpp"
#include "Host.hpp"
#include "Ram.hpp"

#include <format>
#include <fs/fat/Format.hpp>
#include <fs/fat/Volume.hpp>
#include <map>
#include <set>
#include <string>
#include <vector>

using namespace fs;
using namespace fs::fat;
using namespace fs::test;

namespace {

using Vol = Volume<RamBlockDevice, VolumeDefaults>;

std::vector<std::byte> content(std::string const& name,
                               std::size_t        size) {
    std::vector<std::byte> v(size);
    std::uint32_t          h = 2166136261U;
    for(char const c : name) { h = (h ^ static_cast<std::uint8_t>(c)) * 16777619U; }
    for(std::size_t i = 0; i < size; ++i) {
        h ^= h << 13U;
        h ^= h >> 17U;
        h ^= h << 5U;
        v[i] = std::byte{static_cast<std::uint8_t>(h)};
    }
    return v;
}

bool writeWhole(Vol&                          v,
                std::string const&            path,
                std::vector<std::byte> const& data,
                std::size_t                   piece = 777) {
    auto f = v.open(path, Open::write);
    if(!check(f.has_value(),
              "open " + path + (f ? "" : std::string{": "} + std::string{name(f.error())})))
    {
        return false;
    }
    // odd-sized pieces: partial blocks, whole blocks straight through, cluster boundaries
    for(std::size_t at = 0; at < data.size(); at += piece) {
        auto const n = std::min(piece, data.size() - at);
        auto const w = v.write(*f, std::span{data}.subspan(at, n));
        if(!check(w && *w == n, "write " + path)) { return false; }
    }
    return check(v.close(*f).has_value(), "close " + path);
}

std::vector<std::byte> readWhole(Vol&               v,
                                 std::string const& path) {
    std::vector<std::byte> out;
    auto                   f = v.open(path, Open::read);
    if(!check(f.has_value(), "open for reading " + path)) { return out; }
    std::array<std::byte, 1000> buf{};
    for(;;) {
        auto const n = v.read(*f, buf);
        if(!check(n.has_value(), "read " + path) || *n == 0) { break; }
        out.insert(out.end(), buf.begin(), buf.begin() + static_cast<std::ptrdiff_t>(*n));
    }
    static_cast<void>(v.close(*f));
    return out;
}

std::set<std::string> listing(Vol&               v,
                              std::string const& dir) {
    std::set<std::string> names;
    auto                  d = v.openDir(dir);
    if(!check(d.has_value(), "openDir " + dir)) { return names; }
    for(;;) {
        auto const e = v.readDir(*d);
        if(!check(e.has_value(), "readDir " + dir)) { break; }
        auto const& entry = *e;
        if(!entry) { break; }
        names.insert(std::string{entry->name()});
    }
    return names;
}

constexpr char const* env = "LC_ALL=C.UTF-8 MTOOLS_SKIP_CHECK=1 ";

}   // namespace

int main() {
    for(auto const* tool : {"fsck.fat", "mcopy", "mdir", "mkfs.fat", "mmd"}) {
        if(!have(tool)) {
            std::printf("SKIP: %s is not installed\n", tool);
            return 77;
        }
    }

    // ---------------------------------------------------------------------------------------------------------
    testCase("written here, read by the host");
    std::map<std::string, std::vector<std::byte>> files;   // path -> content
    RamBlockDevice                                dev{64U * 2048U};
    auto const g = format(dev, FormatOptions{.label = "INTEROP"});
    check(g.has_value(), "format");
    {
        Vol v{dev};
        v.setClock([] { return DateTime{2026, 9, 26, 7, 30, 20}; });
        check(v.mount().has_value(), "mount");
        check(v.mkdir("/dir1").has_value(), "mkdir /dir1");
        check(v.mkdir("/dir1/sub dir").has_value(), "mkdir with a space");
        check(v.mkdir("/many").has_value(), "mkdir /many");
        check(v.mkdir("/dir1").error() == Error::exists, "mkdir twice");
        std::vector<std::pair<std::string, std::size_t>> const plan{
          {                       "/HELLO.TXT",                        13},
          {                       "/readme.md",                       600},
          {"/A long file name with spaces.txt",                      5000},
          {                     "/Grüße €.txt",                      1024},
          {           "/dir1/sub dir/deep.bin",                     70000},
          {                         "/big.bin", 3U * 1024U * 1024U + 123U},
          {                       "/exact.bin",                       512},
          {                           "/empty",                         0},
          {                   "/longname1.txt",                        10},
          {                   "/longname2.txt",                        20},
          {                         "/.hidden",                         7},
          {                       "/UPPER.BIN",                      3000},
        };
        // A name beyond the BMP goes to the disk as a surrogate pair (as Windows writes it) and comes back as
        // itself. mtools 4.0.49 is no judge of that: it writes U+1F600 as the single unit F600 and lists a pair
        // as "smile __.txt", so this one is written and read back here only, not through mcopy/mdir below.
        std::string const smile = "/smile \xF0\x9F\x98\x80.txt";
        {
            auto const data = content(smile, 300);
            writeWhole(v, smile, data);
            check(readWhole(v, smile) == data, "a name beyond the BMP reads back here");
            check(listing(v, "/").contains("smile \xF0\x9F\x98\x80.txt"), "and lists as itself");
            check(v.remove(smile).has_value(), "removed again before the host looks");
        }
        for(auto const& [path, size] : plan) {
            files[path] = content(path, size);
            writeWhole(v, path, files[path]);
        }
        for(int i = 0; i < 100; ++i) {   // 100 long names: the directory grows over many clusters
            auto const path = "/many/entry number " + std::to_string(i) + ".dat";
            files[path]     = content(path, static_cast<std::size_t>(i) * 37U);
            writeWhole(v, path, files[path]);
        }
        // change things after the fact: append, rename, remove, overwrite in the middle
        {
            auto       f    = v.open("/HELLO.TXT", Open::append);
            auto const more = content("more", 1500);
            check(f && v.write(*f, more).has_value(), "append");
            files["/HELLO.TXT"].insert(files["/HELLO.TXT"].end(), more.begin(), more.end());
            static_cast<void>(v.close(*f));
        }
        check(v.rename("/longname2.txt", "/dir1/moved here.txt").has_value(),
              "rename into a directory");
        files["/dir1/moved here.txt"] = files["/longname2.txt"];
        files.erase("/longname2.txt");
        check(v.rename("/dir1/sub dir", "/renamed dir").has_value(),
              "rename a directory up to the root");
        files["/renamed dir/deep.bin"] = files["/dir1/sub dir/deep.bin"];
        files.erase("/dir1/sub dir/deep.bin");
        check(v.remove("/many/entry number 50.dat").has_value(), "remove");
        files.erase("/many/entry number 50.dat");
        {
            auto f = v.open("/big.bin", Open::readWrite);
            check(f && v.seek(*f, 1'000'000).has_value(), "seek");
            auto const patch = content("patch", 4096);
            check(f && v.write(*f, patch).has_value(), "overwrite in the middle");
            std::ranges::copy(patch, files["/big.bin"].begin() + 1'000'000);
            static_cast<void>(v.close(*f));
        }
        check(v.remove("/dir1").error() == Error::notEmpty,
              "a directory with something in it stays");
        // read everything back here first
        for(auto const& [path, data] : files) {
            check(readWhole(v, path) == data, "reads back here: " + path);
        }
        auto const top = listing(v, "/");
        for(auto const* n : {"HELLO.TXT",
                             "readme.md",
                             "A long file name with spaces.txt",
                             "Grüße €.txt",
                             "big.bin",
                             "dir1",
                             "renamed dir",
                             ".hidden"})
        {
            check(top.contains(n), std::string{"listed: "} + n);
        }
        check(listing(v, "/many").size() == 99, "99 names in /many");
        check(v.unmount().has_value(), "unmount");
    }
    auto const vol = workDir() + "/interop_ours.img";
    check(writeFile(vol,
                    std::span<std::byte const>{dev.bytes()}.subspan(std::size_t{g->partitionStart}
                                                                    * blockBytes)),
          "image");
    auto const fsck = run("fsck.fat -n -V " + vol);
    check(fsck.status == 0,
          "fsck.fat -n -V (with a read of every cluster) is clean:\n" + fsck.output);
    auto const dir = run(std::string{env} + "mdir -/ -a -i " + vol + " ::");
    check(dir.status == 0, "mdir -/:\n" + dir.output);
    for(auto const* n : {"readme.md",
                         "A long file name with spaces.txt",
                         "Grüße €.txt",
                         "moved here.txt",
                         "deep.bin",
                         "entry number 99.dat"})
    {
        check(dir.output.contains(n), std::string{"mdir lists "} + n);
    }
    check(!dir.output.contains("entry number 50.dat"), "and not the removed one");
    for(auto const& [path, data] : files) {
        auto const out = workDir() + "/interop_out.bin";
        auto const r   = run(std::format("{}mcopy -n -o -i {} '::{}' {}", env, vol, path, out));
        check(r.status == 0, "mcopy " + path + ": " + r.output);
        check(readFile(out) == data, "mtools reads the same bytes: " + path);
    }

    // ---------------------------------------------------------------------------------------------------------
    testCase("written by the host, read and changed here");
    {
        auto const img = workDir() + "/interop_host.img";
        check(run("rm -f " + img + " && mkfs.fat -C -F 32 -n HOST " + img + " 131072").status == 0,
              "mkfs.fat");
        std::map<std::string, std::vector<std::byte>> host{
          {                     "lower.txt", content("lower.txt",    100)},
          {           "Mixed Case Name.TXT",     content("Mixed",   4000)},
          {                   "Ünïcödé.dat",       content("uni",   2048)},
          {"tree/leaf/file with spaces.bin",      content("leaf", 100000)},
        };
        check(run(std::string{env} + "mmd -i " + img + " ::tree ::tree/leaf").status == 0, "mmd");
        for(auto const& [path, data] : host) {
            auto const src = workDir() + "/interop_src.bin";
            writeFile(src, data);
            auto const r = run(std::format("{}mcopy -i {} {} '::{}'", env, img, src, path));
            check(r.status == 0, "mcopy in " + path + ": " + r.output);
        }
        auto           bytes = readFile(img);
        RamBlockDevice hd{static_cast<std::uint32_t>(bytes.size() / blockBytes)};
        std::ranges::copy(bytes, hd.bytes().begin());
        Vol v{hd};
        check(v.mount().has_value(), "mount");
        auto const top = listing(v, "/");
        for(auto const* n : {"lower.txt", "Mixed Case Name.TXT", "Ünïcödé.dat", "tree"}) {
            check(
              top.contains(n),
              std::string{"listed: "} + n + " (have: " +
                [&] {
                    std::string s;
                    for(auto const& t : top) { s += t + " | "; }
                    return s;
                }()
                + ")");
        }
        for(auto const& [path, data] : host) {
            check(readWhole(v, "/" + path) == data, "reads what mtools wrote: " + path);
        }
        check(readWhole(v, "/LOWER.TXT") == host["lower.txt"], "case-insensitive: LOWER.TXT");
        check(readWhole(v, "/mixed case name.txt") == host["Mixed Case Name.TXT"],
              "case-insensitive long name");
        auto const added = content("added", 12345);
        check(writeWhole(v, "/tree/leaf/added here.bin", added), "write next to them");
        check(v.remove("/lower.txt").has_value(), "remove one of theirs");
        check(v.unmount().has_value(), "unmount");
        writeFile(img, hd.bytes());
        auto const f = run("fsck.fat -n -V " + img);
        check(f.status == 0, "fsck.fat after our changes:\n" + f.output);
        auto const out = workDir() + "/interop_out.bin";
        check(
          run(std::string{env} + "mcopy -n -o -i " + img + " '::tree/leaf/added here.bin' " + out)
              .status
            == 0,
          "mcopy out");
        check(readFile(out) == added, "mtools reads what we added");
        check(run(std::string{env} + "mdir -i " + img + " ::lower.txt").status != 0,
              "mtools no longer finds the removed file");
    }
    return finish();
}

// Random operations against a model: files written, appended, overwritten in the middle, truncated, renamed and
// removed, directories made and removed, the volume unmounted and mounted again now and then. After every step batch
// the whole tree must be what the model says, byte for byte and name for name; at the end fsck.fat must find nothing,
// and FSInfo's free count must equal a count of the FAT.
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

// distinct ignoring case; short, long, mixed-case 8.3, UTF-8
constexpr std::array<char const*, 14> fileNames{"a.txt",
                                                "FILE1.BIN",
                                                "Mixed.Txt",
                                                "a long name with spaces.dat",
                                                "Ölkanne.txt",
                                                "x",
                                                "dots.in.the.name.log",
                                                "readme",
                                                "UPPERCASE LONG NAME.TXT",
                                                "numbers 12345678901234567890.bin",
                                                "_under_score_",
                                                "semi;colon=1.txt",
                                                "[brackets]",
                                                "tilde~1.txt"};
constexpr std::array<char const*, 5>  dirNames{"sub",
                                               "Another Directory",
                                               "d2",
                                               "Ärger",
                                               "deep dir name here"};

struct Model {
    std::map<std::string, std::vector<std::byte>> files;
    std::set<std::string>                         dirs{""};   // "" = the root
};

std::string parentOf(std::string const& p) { return p.substr(0, p.rfind('/')); }

std::string leaf(std::string const& p) { return p.substr(p.rfind('/') + 1); }

std::vector<std::byte> randomBytes(Rng&        rng,
                                   std::size_t n) {
    std::vector<std::byte> v(n);
    for(auto& b : v) { b = std::byte{static_cast<std::uint8_t>(rng.next())}; }
    return v;
}

template<typename C>
auto const& pick(Rng&     rng,
                 C const& c) {
    auto it = c.begin();
    std::advance(it, rng.below(static_cast<std::uint32_t>(c.size())));
    return *it;
}

bool verify(Vol&               v,
            Model const&       m,
            std::string const& when) {
    int const before = failures;
    for(auto const& d : m.dirs) {
        std::set<std::string> want;
        for(auto const& [p, _] : m.files) {
            if(parentOf(p) == d) { want.insert(leaf(p)); }
        }
        for(auto const& e : m.dirs) {
            if(!e.empty() && parentOf(e) == d) { want.insert(leaf(e)); }
        }
        std::set<std::string> have;
        auto                  c = v.openDir(d.empty() ? "/" : d);
        if(!check(c.has_value(), std::format("{}: openDir '{}'", when, d))) { continue; }
        for(;;) {
            auto const e = v.readDir(*c);
            if(!check(e.has_value(), when + ": readDir")) { break; }
            auto const& entry = *e;
            if(!entry) { break; }
            have.insert(std::string{entry->name()});
            if(!entry->directory) {
                auto const it = m.files.find(d + "/" + std::string{entry->name()});
                check(it != m.files.end() && it->second.size() == entry->size,
                      std::format("{}: size of {}/{}", when, d, entry->name()));
            }
        }
        check(have == want, std::format("{}: the names in '{}'", when, d));
    }
    for(auto const& [p, data] : m.files) {
        auto f = v.open(p, Open::read);
        if(!check(f.has_value(), std::format("{}: open {}", when, p))) { continue; }
        std::vector<std::byte> got(data.size() + 10);
        auto const             n = v.read(*f, got);
        check(n && *n == data.size() && std::equal(data.begin(), data.end(), got.begin()),
              std::format("{}: content of {}", when, p));
        static_cast<void>(v.close(*f));
    }
    return failures == before;
}

}   // namespace

int main() {
    bool const haveFsck = have("fsck.fat");
    for(std::uint64_t seed : {1ULL, 2ULL, 3ULL}) {
        auto const name = "random operations, seed " + std::to_string(seed);
        testCase(name.c_str());
        RamBlockDevice dev{40U * 2048U};   // 40 MB: 512-byte clusters, so files span many of them
        check(format(dev, FormatOptions{.partition = seed != 2}).has_value(), "format");
        Vol v{dev};
        check(v.mount().has_value(), "mount");
        Model m;
        Rng   rng{seed * 0x1234'5678'9ABCULL};
        int   step = 0;
        for(; step < 1500 && failures == 0; ++step) {
            auto const op = rng.below(100);
            if(op < 30) {   // write a whole file (new, or replacing one)
                auto const dir  = pick(rng, m.dirs);
                auto const path = dir + "/" + pick(rng, fileNames);
                if(m.dirs.contains(path)) { continue; }
                auto const data
                  = randomBytes(rng, rng.below(4) == 0 ? rng.below(40000) : rng.below(3000));
                auto f = v.open(path, Open::write);
                if(!check(f.has_value(), "open for writing " + path)) { break; }
                check(v.write(*f, data).has_value(), "write " + path);
                check(v.close(*f).has_value(), "close");
                m.files[path] = data;
            } else if(op < 45 && !m.files.empty()) {   // append
                auto const path = pick(rng, m.files).first;
                auto const more = randomBytes(rng, rng.below(2000));
                auto       f    = v.open(path, Open::append);
                check(f && v.write(*f, more).has_value() && v.close(*f).has_value(),
                      "append " + path);
                auto& d = m.files[path];
                d.insert(d.end(), more.begin(), more.end());
            } else if(op < 57
                      && !m.files.empty()) {   // overwrite in the middle, maybe past the end
                auto const path = pick(rng, m.files).first;
                auto&      d    = m.files[path];
                auto const at   = d.empty() ? 0U : rng.below(static_cast<std::uint32_t>(d.size()));
                auto const data = randomBytes(rng, rng.below(3000));
                auto       f    = v.open(path, Open::readWrite);
                check(f && v.seek(*f, at).has_value() && v.write(*f, data).has_value()
                        && v.close(*f).has_value(),
                      "overwrite " + path);
                // The new content is built aside and stored in one step: no use of `d` after it grew.
                std::vector<std::byte> next(std::max(d.size(), at + data.size()));
                std::ranges::copy(d, next.begin());
                std::ranges::copy(data, next.begin() + static_cast<std::ptrdiff_t>(at));
                d = std::move(next);
            } else if(op < 64 && !m.files.empty()) {   // truncate
                auto const path = pick(rng, m.files).first;
                auto&      d    = m.files[path];
                auto const at   = d.empty() ? 0U : rng.below(static_cast<std::uint32_t>(d.size()));
                auto       f    = v.open(path, Open::readWrite);
                check(f && v.seek(*f, at).has_value() && v.truncate(*f).has_value()
                        && v.close(*f).has_value(),
                      "truncate " + path);
                d.resize(at);
            } else if(op < 72 && !m.files.empty()) {   // remove a file
                auto const path = pick(rng, m.files).first;
                check(v.remove(path).has_value(), "remove " + path);
                m.files.erase(path);
            } else if(op < 80) {   // mkdir
                auto const parent = pick(rng, m.dirs);
                if(std::ranges::count(parent, '/') >= 3) { continue; }
                auto const path = parent + "/" + pick(rng, dirNames);
                auto const r    = v.mkdir(path);
                if(m.dirs.contains(path) || m.files.contains(path)) {
                    check(!r && r.error() == Error::exists,
                          "mkdir of a name there already: exists");
                } else {
                    check(r.has_value(), "mkdir " + path);
                    m.dirs.insert(path);
                }
            } else if(op < 85 && m.dirs.size() > 1) {   // rmdir
                auto const path = pick(rng, m.dirs);
                if(path.empty()) { continue; }
                bool empty = true;
                for(auto const& [p, _] : m.files) { empty = empty && parentOf(p) != path; }
                for(auto const& d : m.dirs) { empty = empty && (d.empty() || parentOf(d) != path); }
                auto const r = v.remove(path);
                if(empty) {
                    check(r.has_value(), "rmdir " + path);
                    m.dirs.erase(path);
                } else {
                    check(!r && r.error() == Error::notEmpty,
                          "rmdir of a full directory: notEmpty");
                }
            } else if(op < 95 && !m.files.empty()) {   // rename a file
                auto const from = pick(rng, m.files).first;
                auto const to   = pick(rng, m.dirs) + "/" + pick(rng, fileNames);
                auto const r    = v.rename(from, to);
                if(m.files.contains(to) || m.dirs.contains(to)) {
                    check(!r && r.error() == Error::exists,
                          "rename onto a name there already: exists");
                } else {
                    check(r.has_value(), std::format("rename {} -> {}", from, to));
                    m.files[to] = m.files[from];
                    m.files.erase(from);
                }
            } else {   // unmount and mount again
                check(v.unmount().has_value() && v.mount().has_value(), "remount");
            }
            if(step % 40 == 39) { verify(v, m, name + " step " + std::to_string(step)); }
        }
        verify(v, m, name + " at the end");
        auto const counted = v.countFreeClusters();
        check(v.unmount().has_value(), "unmount");
        Vol again{dev};
        check(again.mount().has_value(), "mount again");
        auto const fsInfo = again.freeBytes();
        check(counted && fsInfo && *fsInfo == std::uint64_t{*counted} * again.clusterBytes(),
              "FSInfo's free count = the FAT's");
        verify(again, m, name + " after the last remount");
        if(haveFsck) {
            std::size_t start = 0;
            if(seed != 2) { start = std::size_t{again.partitionStart()} * blockBytes; }
            auto const img = workDir() + "/model_" + std::to_string(seed) + ".img";
            writeFile(img, std::span<std::byte const>{dev.bytes()}.subspan(start));
            auto const f = run("fsck.fat -n -V " + img);
            check(f.status == 0,
                  "fsck.fat is clean after " + std::to_string(step) + " operations:\n" + f.output);
        }
        std::printf("  %d operations, %zu files, %zu directories\n",
                    step,
                    m.files.size(),
                    m.dirs.size());
    }
    return finish();
}

// The log-structured store (fs/log/Store.hpp) on a simulated NOR flash:
// - what it does in plain use, and after a remount;
// - a long random run against a model, with hundreds of collections: content, names, and how evenly the sectors wear;
// - the power cut at every flash operation of a scenario in turn: the store must mount after it, every file must be
//   exactly what it was before the interrupted operation or exactly what it would have been after it, and the store
//   must go on working (appends after a cut-short append included);
// - the CRC policy (StoreDefaults::Crc): every CRC goes through the one configured, and the flash is the same.
#include "Check.hpp"
#include "Host.hpp"
#include "Ram.hpp"

#include <fs/log/Store.hpp>
#include <map>
#include <optional>
#include <string>
#include <vector>

using namespace fs;
using namespace fs::log;
using namespace fs::test;

namespace {

using Bytes = std::vector<std::byte>;
using Model = std::map<std::string, Bytes>;

Bytes bytes(Rng&        rng,
            std::size_t n) {
    Bytes b(n);
    for(auto& x : b) { x = std::byte{static_cast<std::uint8_t>(rng.next())}; }
    return b;
}

template<typename S>
std::optional<Bytes> content(S&                 s,
                             std::string const& name) {
    auto const sz = s.size(name);
    if(!sz) { return std::nullopt; }
    Bytes      b(*sz);
    auto const n = s.read(name, 0, b);
    if(!n || *n != b.size()) {
        return Bytes{std::byte{0xEE}};
    }   // unreadable: never equal to a model state
    return b;
}

template<typename S>
Model snapshot(S& s) {
    Model                    m;
    std::vector<std::string> names;
    s.forEach([&](std::string_view n, std::uint32_t) { names.emplace_back(n); });
    for(auto const& n : names) { m[n] = content(s, n).value_or(Bytes{}); }
    return m;
}

struct SmallConfig : StoreDefaults {
    static constexpr std::size_t maxFiles = 12;
};

struct FewFiles : StoreDefaults {
    static constexpr std::size_t maxFiles = 4;
};

// A CRC policy of the test's own (what an image passes for its hardware): the textbook bitwise CRC-32/ISO-HDLC, with
// zlib's crc32(previous, piece) chaining, counted.
std::uint32_t policyCalls = 0;

struct BitwiseCrc {
    static std::uint32_t crc32(std::uint32_t              previous,
                               std::span<std::byte const> piece) {
        ++policyCalls;
        std::uint32_t crc = ~previous;
        for(auto const b : piece) {
            crc ^= std::to_integer<std::uint32_t>(b);
            for(int i = 0; i < 8; ++i) {
                crc = (crc >> 1U) ^ ((crc & 1U) != 0 ? 0xEDB8'8320U : 0U);
            }
        }
        return ~crc;
    }
};

struct BitwiseConfig : StoreDefaults {
    using Crc = BitwiseCrc;
};

// and one that is wrong: a store on it takes nothing the right one wrote, so the policy is what checks the records
struct WrongCrc {
    static std::uint32_t crc32(std::uint32_t              previous,
                               std::span<std::byte const> piece) {
        return fs::log::crc32(previous, piece) ^ 1U;
    }
};

struct WrongConfig : StoreDefaults {
    using Crc = WrongCrc;
};

}   // namespace

int main() {
    testCase("plain use, and a remount");
    {
        RamFlash<>        flash{16};
        Store<RamFlash<>> s{flash};
        check(s.mount().has_value(), "a blank flash mounts as an empty store");
        check(s.format().has_value(), "format");
        Rng        rng{};
        auto const a = bytes(rng, 10000);   // spans sectors
        check(s.write("config.bin", a).has_value(), "write");
        check(content(s, "config.bin") == a, "read back");
        auto const more = bytes(rng, 300);
        check(s.append("config.bin", more).has_value(), "append");
        auto all = a;
        all.insert(all.end(), more.begin(), more.end());
        check(content(s, "config.bin") == all, "with the append");
        check(s.write("log.txt", {}).has_value() && s.size("log.txt") == 0U, "an empty file");
        check(s.remove("log.txt").has_value() && !s.exists("log.txt"), "remove");
        check(s.remove("log.txt").error() == Error::notFound, "remove twice");
        std::array<std::byte, 100> part{};
        check(s.read("config.bin", 9990, part) == std::size_t{100}
                && std::equal(part.begin(), part.end(), all.begin() + 9990),
              "a read across a record boundary");
        check(s.write(std::string(32, 'x'), a).error() == Error::nameInvalid, "a name of 32 bytes");
        Store<RamFlash<>> again{flash};
        check(again.mount().has_value(), "remount");
        check(content(again, "config.bin") == all && !again.exists("log.txt"), "the same after it");
        check(flash.overprograms == 0, "never asked the flash for a 0 -> 1");
        check(flash.pageCrossings == 0, "no program crossed a 256-byte page");
        check(flash.maxPagePrograms() <= 4,
              "a page was programmed at most 4 times (one per record touching it): "
                + std::to_string(flash.maxPagePrograms()));
    }

    testCase("more appends cut short than a file remembers: none of them ever counts");
    {
        // 2500-byte appends are three records; a cut after the first record's programs leaves a segment with a
        // complete record and no final one - the case the stale list is for, more often than it holds
        using S = Store<RamFlash<1024>>;
        RamFlash<1024> flash{16};
        Rng            rng{3};
        auto const     base = bytes(rng, 100);
        {
            S s{flash};
            check(s.format().has_value(), "format");
            check(s.write("f", base).has_value(), "write");
        }
        std::size_t cutsWithRecords = 0;
        for(std::size_t i = 0; i < StoreDefaults::maxStaleSegments + 3; ++i) {
            S s{flash};
            if(!check(s.mount().has_value(), "mount before cut " + std::to_string(i))) { break; }
            check(content(s, "f") == base,
                  "the file is as written before cut " + std::to_string(i));
            auto const more = bytes(rng, 2500);
            // programs 4..8 of the append: past the first record (at most 4 programs), inside the rest
            flash.cutAfter(static_cast<std::int64_t>(4 + i % 5));
            auto const r = s.append("f", more);
            check(!r.has_value() && flash.off(), "the append was cut");
            flash.powerOn();
            ++cutsWithRecords;
        }
        check(cutsWithRecords > StoreDefaults::maxStaleSegments,
              "more cuts than the stale list holds");
        {
            S s{flash};
            check(s.mount().has_value(), "mounts after them all");
            check(content(s, "f") == base, "and the file is still exactly what was written");
            auto const st = s.stats();
            check(st.staleSegments <= StoreDefaults::maxStaleSegments, "the list is full at most");
            auto const more = bytes(rng, 300);
            check(s.append("f", more).has_value(), "an append works (it rewrites the file)");
            auto all = base;
            all.insert(all.end(), more.begin(), more.end());
            check(content(s, "f") == all, "with the append");
            S again{flash};
            check(again.mount().has_value() && content(again, "f") == all, "and after a remount");
            check(flash.overprograms == 0, "never a 0 -> 1");
        }
    }

    testCase("more names on the flash than the store keeps track of");
    {
        RamFlash<1024> flash{16};
        Rng            rng{11};
        {
            Store<RamFlash<1024>> s{flash};   // 16 names
            check(s.format().has_value(), "format");
            for(int i = 0; i < 6; ++i) {
                check(s.write("name" + std::to_string(i), bytes(rng, 50)).has_value(), "write");
            }
        }
        Store<RamFlash<1024>, FewFiles> s{flash};   // sees 4 of them
        check(s.mount().has_value(), "mounts");
        check(s.stats().hiddenNames != 0, "and says names are hidden");
        check(s.stats().files == 4, "four visible");
        check(s.append("name5", bytes(rng, 10)).error() == Error::tooManyFiles,
              "an append to a name it does not see is refused, not turned into a write");
        check(s.append("name0", bytes(rng, 10)).has_value(), "an append to a visible one works");
        check(s.write("name5", bytes(rng, 10)).error() == Error::tooManyFiles,
              "a write of a new name: no entry free");
    }

    testCase("the CRC policy: every CRC goes through it, and the flash is the default's");
    {
        RamFlash<>        flash{16};
        Store<RamFlash<>> s{flash};
        check(s.mount().has_value() && s.format().has_value(), "format with the default");
        Rng        rng{};
        auto const a = bytes(rng, 5000);
        check(s.write("a.bin", a).has_value(), "the default writes");
        policyCalls = 0;
        Store<RamFlash<>, BitwiseConfig> b{flash};
        check(b.mount().has_value() && content(b, "a.bin") == a,
              "a store on the policy reads what the default wrote");
        check(policyCalls != 0, "through the policy");
        auto const calls = policyCalls;
        auto const more  = bytes(rng, 700);
        check(b.write("b.bin", more).has_value() && b.append("a.bin", more).has_value(),
              "the policy writes");
        check(policyCalls > calls, "through the policy");
        Store<RamFlash<>> again{flash};
        auto              all = a;
        all.insert(all.end(), more.begin(), more.end());
        check(again.mount().has_value() && content(again, "b.bin") == more
                && content(again, "a.bin") == all,
              "the default reads what the policy wrote");
        Store<RamFlash<>, WrongConfig> wrong{flash};
        static_cast<void>(wrong.mount());
        check(!wrong.exists("a.bin") && !wrong.exists("b.bin"), "a wrong policy takes none of it");
    }

    testCase("a long random run: content, collections, wear");
    {
        RamFlash<1024>                     flash{24};
        Store<RamFlash<1024>, SmallConfig> s{flash};
        check(s.format().has_value(), "format");
        Model m;
        Rng   rng{7};
        std::array<char const*, 8> const
                      names{"a", "bb", "config", "log.txt", "state", "x7", "calibration.bin", "n"};
        std::uint32_t collections = 0;
        for(int step = 0; step < 20000 && failures == 0; ++step) {
            std::string const name = names[rng.below(names.size())];
            auto const        op   = rng.below(10);
            if(op < 4) {
                auto const d = bytes(rng, rng.below(1500));
                auto const r = s.write(name, d);
                if(r) {
                    m[name] = d;
                } else {
                    check(r.error() == Error::noSpace,
                          "write: only noSpace, not " + std::string{fs::name(r.error())});
                }
            } else if(op < 8) {
                auto const d = bytes(rng, rng.below(200));
                auto const r = s.append(name, d);
                if(r) {
                    m[name].insert(m[name].end(), d.begin(), d.end());
                } else {
                    check(r.error() == Error::noSpace || r.error() == Error::tooLarge,
                          "append: " + std::string{fs::name(r.error())});
                }
            } else if(m.contains(name)) {
                check(s.remove(name).has_value(), "remove");
                m.erase(name);
            }
            if(step % 500 == 499) {
                check(snapshot(s) == m, "the store = the model at step " + std::to_string(step));
                Store<RamFlash<1024>, SmallConfig> again{flash};
                check(again.mount().has_value() && snapshot(again) == m, "and after a remount");
            }
            collections = s.stats().collections;
        }
        auto const st       = s.stats();
        auto const [lo, hi] = std::ranges::minmax(flash.eraseCounts());
        std::printf("  %u collections, erases per sector %u..%u, %u files, %llu live bytes\n",
                    collections,
                    lo,
                    hi,
                    st.files,
                    static_cast<unsigned long long>(st.liveBytes));
        check(collections > 100, "the run collected (many times)");
        check(hi - lo <= 3,
              "wear within 3 erases of each other: " + std::to_string(lo) + ".."
                + std::to_string(hi));
        check(st.minErases == lo + 1U || st.minErases == lo,
              "the erase count the store keeps follows the flash's");
        check(flash.overprograms == 0, "never a 0 -> 1");
    }

    // the scenario: files written, appended (up to several records a segment), replaced and removed on 8 small
    // sectors, so collections happen; each seed a different one
    struct Op {
        enum Kind { write, append, remove } kind;

        std::string name;
        Bytes       data;
    };

    auto const scenario = [](std::uint64_t seed, std::uint32_t maxAppend) {
        std::vector<Op>                  ops;
        Rng                              rng{seed};
        std::array<char const*, 4> const names{"alpha", "beta", "gamma", "delta"};
        std::map<std::string, std::size_t>
          size;   // kept well under what 10 sectors of 1 KB hold (7 usable) whatever a cut changes
        for(int i = 0; i < 70; ++i) {
            auto const        k = rng.below(10);
            std::string const n = names[rng.below(names.size())];
            if(k < 4) {
                ops.push_back({Op::write, n, bytes(rng, rng.below(900))});
                size[n] = ops.back().data.size();
            } else if(k < 9) {
                auto        len   = rng.below(maxAppend);
                std::size_t total = len;
                for(auto const& [_, sz] : size) { total += sz; }
                if(total > 2500) {   // too much: replace the file with a small one instead
                    ops.push_back({Op::write, n, bytes(rng, rng.below(200))});
                    size[n] = ops.back().data.size();
                    continue;
                }
                ops.push_back({Op::append, n, bytes(rng, len)});
                size[n] += len;
            } else {
                ops.push_back({Op::remove, n, {}});
                size.erase(n);
            }
        }
        return ops;
    };
    auto apply = [](Model& m, Op const& op) {
        if(op.kind == Op::write) {
            m[op.name] = op.data;
        } else if(op.kind == Op::append) {
            m[op.name].insert(m[op.name].end(), op.data.begin(), op.data.end());
        } else {
            m.erase(op.name);
        }
    };
    using S  = Store<RamFlash<1024>>;
    auto run = [](S& s, Op const& op) -> Result<> {
        if(op.kind == Op::write) { return s.write(op.name, op.data); }
        if(op.kind == Op::append) { return s.append(op.name, op.data); }
        return s.remove(op.name).or_else([](Error e) -> Result<> {
            return e == Error::notFound ? Result<>{} : std::unexpected(e);
        });
    };

    /// Runs ops[from..] on `s` from model `m` until the flash is cut: returns the step it stopped in, and the
    /// model states before and after that step.
    struct Stop {
        std::size_t at{};
        Model       before;
        Model       after;
    };

    auto const runUntilCut = [&](S&                     s,
                                 RamFlash<1024>&        flash,
                                 std::vector<Op> const& ops,
                                 std::size_t            from,
                                 Model const&           m) {
        Stop st{from, m, m};
        for(; st.at < ops.size(); ++st.at) {
            st.after = st.before;
            apply(st.after, ops[st.at]);
            auto const r = run(s, ops[st.at]);
            if(!r) {
                if(!flash.off()) {
                    auto const t = s.stats();
                    check(false,
                          "a step failed without a cut: " + std::string{fs::name(r.error())}
                            + " (step " + std::to_string(st.at) + ", op "
                            + std::to_string(static_cast<int>(ops[st.at].kind)) + " "
                            + ops[st.at].name + " " + std::to_string(ops[st.at].data.size())
                            + " bytes; free sectors " + std::to_string(t.freeSectors) + ", live "
                            + std::to_string(t.liveBytes) + ", stale "
                            + std::to_string(t.staleSegments) + ", files " + std::to_string(t.files)
                            + ")");
                }
                break;
            }
            st.before = st.after;
        }
        return st;
    };

    for(auto const& [seed, maxAppend] :
        {
          std::pair{ 99ULL,  150U},
          std::pair{  5ULL, 1500U},
          std::pair{ 17ULL, 2500U},
          std::pair{123ULL,  700U}
    })
    {
        auto const title = "the power cut at every flash operation, scenario "
                         + std::to_string(seed) + " (appends up to " + std::to_string(maxAppend)
                         + " bytes)";
        testCase(title.c_str());
        auto const    ops   = scenario(seed, maxAppend);
        std::uint64_t total = 0;
        {
            RamFlash<1024> flash{10};
            S              s{flash};
            static_cast<void>(s.format());
            auto const before = flash.programs + flash.erasesDone;
            auto const st     = runUntilCut(s, flash, ops, 0, {});
            check(st.at == ops.size(), "the scenario runs without a cut");
            total = flash.programs + flash.erasesDone - before;
            std::printf("  %zu operations, %llu flash operations, %u collections\n",
                        ops.size(),
                        static_cast<unsigned long long>(total),
                        s.stats().collections);
        }
        std::uint64_t cuts           = 0;
        auto const    failuresBefore = failures;
        for(std::uint64_t cut = 0; cut < total && failures - failuresBefore < 5; ++cut) {
            RamFlash<1024> flash{10};
            flash.seed += cut;
            {
                S s{flash};
                static_cast<void>(s.format());
            }
            S s{flash};
            static_cast<void>(s.mount());
            flash.cutAfter(static_cast<std::int64_t>(cut));
            auto first = runUntilCut(s, flash, ops, 0, {});
            if(!flash.off()) { continue; }
            ++cuts;
            // a second cut somewhere in the recovery run, then a clean finish
            Model       m    = {};
            std::size_t from = 0;
            for(int round = 0; round < 3; ++round) {
                flash.powerOn();
                S          r{flash};
                auto const mounted = r.mount();
                auto const where = "cut " + std::to_string(cut) + " round " + std::to_string(round);
                if(!check(
                     mounted.has_value(),
                     "mounts after " + where
                       + (mounted ? std::string{} : ": " + std::string{fs::name(mounted.error())})))
                {
                    break;
                }
                auto const  now  = snapshot(r);
                auto const& stop = first;   // updated below
                if(!check(now == stop.before || now == stop.after,
                          "after " + where + " (scenario step " + std::to_string(stop.at)
                            + "): every file as before the step or after it"))
                {
                    break;
                }
                m    = now;
                from = stop.at + 1;
                if(round < 2) {
                    flash.cutAfter(static_cast<std::int64_t>(
                      (cut * 7919U + static_cast<std::uint64_t>(round) * 104729U) % (total + 1U)));
                }
                first = runUntilCut(r, flash, ops, from, m);
                if(!flash.off()) {
                    // finished without a second cut: the end state must be the model's
                    check(first.at == ops.size(), "the rest of the scenario runs after " + where);
                    S last{flash};
                    check(last.mount().has_value() && snapshot(last) == first.before,
                          "and a remount shows the model's end state (" + where + ")");
                    break;
                }
            }
            check(flash.overprograms == 0, "never a 0 -> 1 (cut at " + std::to_string(cut) + ")");
        }
        std::printf("  %llu power cuts survived (each with up to two more in the recovery)\n",
                    static_cast<unsigned long long>(cuts));
        check(cuts + 5 >= total, "a cut at (nearly) every flash operation");
    }
    return finish();
}

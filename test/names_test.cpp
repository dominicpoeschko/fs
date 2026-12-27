// The name rules (fs/fat/Names.hpp) against fatgen103's own examples.
#include "Check.hpp"

#include <fs/fat/Names.hpp>
#include <optional>
#include <string>
#include <string_view>

using namespace fs::fat;
using namespace fs::test;

namespace {

std::string str(names::ShortName const& n) {
    std::string s;
    for(auto const b : n) { s.push_back(static_cast<char>(b)); }
    return s;
}

/// A name that should be there: "<none>" when it is not, so the comparison fails.
std::string str(std::optional<names::ShortName> const& n) {
    return n ? str(*n) : std::string{"<none>"};
}

names::LongName ln(std::string_view s) {
    auto const n = names::parseLong(s);
    check(n.has_value(), std::string{"parses: "} + std::string{s});
    return n.value_or(names::LongName{});
}

}   // namespace

int main() {
    testCase("exact short names (fatgen:652)");
    {
        check(str(names::exactShort(ln("FOO.BAR"))) == "FOO     BAR", "FOO.BAR");
        check(str(names::exactShort(ln("PICKLE.A"))) == "PICKLE  A  ", "PICKLE.A");
        check(str(names::exactShort(ln("FOO"))) == "FOO        ", "FOO");
        check(!names::exactShort(ln("foo.bar")), "lower case is not exact");
        check(str(names::exactShortUpper(ln("foo.bar"))) == "FOO     BAR",
              "but matches FOO.BAR upper-cased");
        check(!names::exactShort(ln("PRETTYBGX.BIG")), "9 characters");
        check(!names::exactShort(ln("A.B.C")), "two periods");
        check(!names::exactShort(ln("A+B")), "'+' is long-name only (page 30)");
        check(!names::exactShort(ln("A B")), "a space");
    }

    testCase("long names: what is stripped and what is refused (fatgen:835-841)");
    {
        auto const a = ln("  trailing.  ");
        check(a.size == 8, "leading/trailing spaces and trailing periods go: 'trailing'");
        check(!names::parseLong(""), "empty");
        check(!names::parseLong("..."), "only periods");
        check(!names::parseLong("a:b"), "':'");
        check(!names::parseLong("a|b"), "'|'");
        check(!names::parseLong(std::string(256, 'x')), "256 characters");
        check(names::parseLong(std::string(255, 'x')).has_value(), "255 characters");
        check(names::parseLong("Grüße €.txt").has_value(), "UTF-8, 2- and 3-byte");
        check(!names::parseLong("\xC3"), "a cut UTF-8 sequence");
        check(!names::parseLong("\xED\xA0\x80"), "a surrogate as UTF-8 (ED A0 80)");
        check(!names::parseLong("\xC0\xAF"), "an overlong sequence");
    }

    testCase("beyond the BMP: a surrogate pair on the disk, the character back as UTF-8");
    {
        auto const e = ln("smile \xF0\x9F\x98\x80.txt");   // U+1F600
        check(e.size == 12, "'smile ' + a pair + '.txt' = 12 units");
        check(e.chars[6] == 0xD83D && e.chars[7] == 0xDE00, "the pair for U+1F600");
        std::array<char, 64> out{};
        auto                 len = names::longToUtf8(e.view(), out);
        check(std::string_view(out.data(), len) == "smile \xF0\x9F\x98\x80.txt",
              "round trip: " + std::string(out.data(), len));
        std::array<char16_t, 3> const lone{u'a', 0xD83D, u'b'};
        len = names::longToUtf8(lone, out);
        check(std::string_view(out.data(), len) == "a\xEF\xBF\xBD" "b", "a lone surrogate is U+FFFD");
        std::array<char16_t, 2> const low{0xDE00, u'x'};
        len = names::longToUtf8(low, out);
        check(std::string_view(out.data(), len) == "\xEF\xBF\xBDx", "a lone low surrogate too");
        check(!names::parseLong("\xF4\x90\x80\x80"), "past U+10FFFF");
        check(names::parseLong(std::string(127, 'x') + "\xF0\x9F\x98\x80" + std::string(126, 'y'))
                .has_value(),
              "127 + a pair + 126 = 255 units");
        check(!names::parseLong(std::string(127, 'x') + "\xF0\x9F\x98\x80" + std::string(127, 'y')),
              "one unit more is refused");
    }

    testCase("basis name and numeric tail (fatgen:869-933)");
    {
        auto const b = names::basisName(ln("The quick brown.fox"));
        check(str(b.name) == "THEQUICKFOX", "the basis of 'The quick brown.fox': " + str(b.name));
        check(b.lossy, "spaces were stripped: needs a tail");
        check(str(names::withTail(b.name, 1)) == "THEQUI~1FOX",
              "~1 as in the spec's example (fatgen:811)");
        check(str(names::withTail(b.name, 123456)) == "T~123456FOX", "a six-digit tail");
        auto const c = names::basisName(ln("readme.txt"));
        check(str(c.name) == "README  TXT" && !c.lossy, "8.3 apart from case: not lossy");
        auto const d = names::basisName(ln(".bashrc"));
        check(str(d.name) == "BASHRC     ", "leading period dropped: " + str(d.name));
        auto const e = names::basisName(ln("Grüße.txt"));
        check(str(e.name) == "GR__E   TXT" && e.lossy, "non-ASCII -> '_': " + str(e.name));
    }

    testCase("checksum (fatgen:798) and the NT lower-case flags when showing a short name");
    {
        auto const   n   = names::exactShort(ln("FOO.BAR")).value_or(names::ShortName{});
        std::uint8_t sum = 0;
        for(auto const b : n) {
            sum = static_cast<std::uint8_t>(((sum & 1U) ? 0x80U : 0U) + (sum >> 1U)
                                            + std::to_integer<unsigned>(b));
        }
        check(shortNameChecksum(n) == sum, "the spec's rotate-right sum");
        std::array<char, 16> out{};
        auto                 len = names::shortToUtf8(n, 0, out);
        check(std::string_view(out.data(), len) == "FOO.BAR", "FOO.BAR");
        len = names::shortToUtf8(n, names::ntLowerBase | names::ntLowerExt, out);
        check(std::string_view(out.data(), len) == "foo.bar", "foo.bar with both NT flags");
    }
    return finish();
}

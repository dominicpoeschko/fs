#pragma once
// File names: the 8.3 short name every entry has, the long name (UCS-2, up to 255 characters) that
// comes in front of it when the name does not fit 8.3, and the rules between them.
//
// The character sets are fatgen103's "Name Limits and Character Sets" (fatgen:821-845; the two lists
// of special characters are only in the PDF, page 30): short names take letters, digits, bytes > 127
// and $ % ' - _ @ ~ ` ! ( ) { } ^ # &; long names also take . + , ; = [ ] and spaces.
//
// Names come in and go out as UTF-8. The short name's OEM code page is taken as ASCII: a character
// that is not ASCII, or not legal in a short name, becomes '_' in a generated short name (the basis-name
// algorithm's "lossy conversion", fatgen:875) and the long name keeps it. Matching is case-insensitive
// (fatgen:857) for ASCII letters only; other characters must match exactly. A character beyond U+FFFF
// is stored as a UTF-16 surrogate pair (two of the 255 units), as Windows writes it; a lone surrogate
// read from the disk comes out as U+FFFD, never as a broken UTF-8 sequence.
#include "Layout.hpp"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string_view>

namespace fs::fat::names {

using ShortName = std::array<std::byte, 11>;

/// A long name as UTF-16 units, at most 255 of them (fatgen:835 says UCS-2 characters; a character
/// beyond U+FFFF takes two units, a surrogate pair).
struct LongName {
    std::array<char16_t, Ldir::maxChars> chars{};
    std::size_t                          size{};

    [[nodiscard]] std::span<char16_t const> view() const { return {chars.data(), size}; }

    bool push(char16_t c) {
        if(size >= chars.size()) { return false; }
        chars[size++] = c;
        return true;
    }

    /// A code point: one unit, or a surrogate pair above U+FFFF.
    bool pushCodePoint(char32_t cp) {
        if(cp < 0x1'0000U) { return push(static_cast<char16_t>(cp)); }
        if(size + 2 > chars.size()) { return false; }
        auto const v  = cp - 0x1'0000U;
        chars[size++] = static_cast<char16_t>(0xD800U | (v >> 10U));
        chars[size++] = static_cast<char16_t>(0xDC00U | (v & 0x3FFU));
        return true;
    }
};

constexpr char upper(char c) { return c >= 'a' && c <= 'z' ? static_cast<char>(c - 'a' + 'A') : c; }

constexpr char16_t upper16(char16_t c) {
    return c >= u'a' && c <= u'z' ? static_cast<char16_t>(c - u'a' + u'A') : c;
}

/// Legal in a short name (fatgen:644-648 and the list on page 30), for the ASCII range.
constexpr bool shortChar(char c) {
    if((c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9')) { return true; }
    constexpr std::string_view special = "$%'-_@~`!(){}^#&";
    return special.contains(c);
}

/// Legal in a long name: any character from space up, except the nine that no FAT name may hold
/// (" * / : < > ? \ |, fatgen:648 less the six that long names allow, page 30).
constexpr bool longChar(char32_t c) {
    if(c < 0x20U || c == 0x7FU) { return false; }
    constexpr std::u32string_view illegal = U"\"*/:<>?\\|";
    return !illegal.contains(c);
}

// ---- UTF-8 <-> UTF-16 -------------------------------------------------------------------------

/// Decodes one UTF-8 character at `at`, advancing it; nullopt on a malformed sequence (overlong,
/// a surrogate, past U+10FFFF, cut short).
constexpr std::optional<char32_t> nextUtf8(std::string_view s,
                                           std::size_t&     at) {
    auto const b0   = static_cast<unsigned char>(s[at]);
    auto const cont = [&](std::size_t i) -> std::optional<unsigned> {
        if(at + i >= s.size()) { return std::nullopt; }
        auto const b = static_cast<unsigned char>(s[at + i]);
        if((b & 0xC0U) != 0x80U) { return std::nullopt; }
        return b & 0x3FU;
    };
    if(b0 < 0x80U) {
        ++at;
        return static_cast<char32_t>(b0);
    }
    if((b0 & 0xE0U) == 0xC0U) {
        auto const c1 = cont(1);
        if(!c1) { return std::nullopt; }
        auto const cp = ((b0 & 0x1FU) << 6U) | *c1;
        if(cp < 0x80U) { return std::nullopt; }   // overlong
        at += 2;
        return static_cast<char32_t>(cp);
    }
    if((b0 & 0xF0U) == 0xE0U) {
        auto const c1 = cont(1);
        auto const c2 = cont(2);
        if(!c1 || !c2) { return std::nullopt; }
        auto const cp = ((b0 & 0x0FU) << 12U) | (*c1 << 6U) | *c2;
        if(cp < 0x800U || (cp >= 0xD800U && cp <= 0xDFFFU)) { return std::nullopt; }
        at += 3;
        return static_cast<char32_t>(cp);
    }
    if((b0 & 0xF8U) == 0xF0U) {
        auto const c1 = cont(1);
        auto const c2 = cont(2);
        auto const c3 = cont(3);
        if(!c1 || !c2 || !c3) { return std::nullopt; }
        auto const cp = ((b0 & 0x07U) << 18U) | (*c1 << 12U) | (*c2 << 6U) | *c3;
        if(cp < 0x1'0000U || cp > 0x10'FFFFU) { return std::nullopt; }
        at += 4;
        return static_cast<char32_t>(cp);
    }
    return std::nullopt;
}

/// Appends the code point `cp` as UTF-8; returns the bytes written (0 when `out` is full).
constexpr std::size_t putUtf8(char32_t        cp,
                              std::span<char> out) {
    if(cp < 0x80U) {
        if(out.empty()) { return 0; }
        out[0] = static_cast<char>(cp);
        return 1;
    }
    if(cp < 0x800U) {
        if(out.size() < 2) { return 0; }
        out[0] = static_cast<char>(0xC0U | (cp >> 6U));
        out[1] = static_cast<char>(0x80U | (cp & 0x3FU));
        return 2;
    }
    if(cp < 0x1'0000U) {
        if(out.size() < 3) { return 0; }
        out[0] = static_cast<char>(0xE0U | (cp >> 12U));
        out[1] = static_cast<char>(0x80U | ((cp >> 6U) & 0x3FU));
        out[2] = static_cast<char>(0x80U | (cp & 0x3FU));
        return 3;
    }
    if(out.size() < 4) { return 0; }
    out[0] = static_cast<char>(0xF0U | (cp >> 18U));
    out[1] = static_cast<char>(0x80U | ((cp >> 12U) & 0x3FU));
    out[2] = static_cast<char>(0x80U | ((cp >> 6U) & 0x3FU));
    out[3] = static_cast<char>(0x80U | (cp & 0x3FU));
    return 4;
}

/// A long name's units as UTF-8: a surrogate pair becomes its code point, a lone surrogate U+FFFD.
/// Returns the bytes written (a name that does not fit is cut at a character).
constexpr std::size_t longToUtf8(std::span<char16_t const> units,
                                 std::span<char>           out) {
    std::size_t len = 0;
    for(std::size_t i = 0; i < units.size(); ++i) {
        auto       cp   = static_cast<char32_t>(units[i]);
        auto const high = cp >= 0xD800U && cp <= 0xDBFFU;
        auto const low  = cp >= 0xDC00U && cp <= 0xDFFFU;
        if(high && i + 1 < units.size() && units[i + 1] >= 0xDC00U && units[i + 1] <= 0xDFFFU) {
            cp = 0x1'0000U + ((cp - 0xD800U) << 10U) + (units[i + 1] - 0xDC00U);
            ++i;
        } else if(high || low) {
            cp = 0xFFFDU;
        }
        auto const n = putUtf8(cp, out.subspan(len));
        if(n == 0) { break; }
        len += n;
    }
    return len;
}

// ---- a name as the caller gives it ------------------------------------------------------------

/// The long name a caller's UTF-8 name stands for: leading and trailing spaces and trailing periods
/// dropped (fatgen:839-841), every character legal, 1..255 characters, not "." or "..".
constexpr std::optional<LongName> parseLong(std::string_view s) {
    while(!s.empty() && s.front() == ' ') { s.remove_prefix(1); }
    while(!s.empty() && (s.back() == ' ' || s.back() == '.')) { s.remove_suffix(1); }
    if(s.empty()) { return std::nullopt; }
    LongName n{};
    for(std::size_t at = 0; at < s.size();) {
        auto const c = nextUtf8(s, at);
        if(!c || !longChar(*c) || !n.pushCodePoint(*c)) { return std::nullopt; }
    }
    return n;
}

/// The name as an exact short name, if it is one: 1-8 characters, optionally a period and 1-3
/// more, every character legal in a short name and already upper case. Such a name needs no long
/// entries (fatgen:919: "the long name fits within the 8.3 naming conventions").
constexpr std::optional<ShortName> exactShort(LongName const& n) {
    ShortName out{};
    out.fill(std::byte{' '});
    std::size_t i   = 0;
    std::size_t pos = 0;
    auto const  v   = n.view();
    for(; i < v.size() && v[i] != u'.'; ++i) {
        if(pos == 8 || v[i] > 0x7FU || !shortChar(static_cast<char>(v[i]))) { return std::nullopt; }
        out[pos++] = std::byte{static_cast<std::uint8_t>(v[i])};
    }
    if(pos == 0) { return std::nullopt; }
    if(i < v.size()) {
        ++i;   // the period
        std::size_t ext = 0;
        for(; i < v.size(); ++i) {
            if(ext == 3 || v[i] > 0x7FU || !shortChar(static_cast<char>(v[i]))) {
                return std::nullopt;
            }
            out[8 + ext++] = std::byte{static_cast<std::uint8_t>(v[i])};
        }
        if(ext == 0) { return std::nullopt; }
    }
    if(out[0] == std::byte{0xE5}) { out[0] = std::byte{Dir::kanjiE5}; }
    return out;
}

/// `exactShort` of the name upper-cased: what a short entry holding this name would contain. A
/// name that is 8.3 apart from its case ("readme.txt") matches the short entry "README  TXT".
constexpr std::optional<ShortName> exactShortUpper(LongName const& n) {
    LongName u = n;
    for(std::size_t i = 0; i < u.size; ++i) { u.chars[i] = upper16(u.chars[i]); }
    return exactShort(u);
}

/// The basis name of fatgen's sample algorithm (fatgen:873-915), with ASCII as the OEM code page:
/// upper case; characters that are not ASCII or not legal in a short name become '_' ("lossy");
/// spaces and leading periods dropped; up to 8 characters before the last period, up to 3 after it.
struct Basis {
    ShortName name{};
    bool      lossy{};
};

constexpr Basis basisName(LongName const& n) {
    Basis b{};
    b.name.fill(std::byte{' '});
    auto const v = n.view();
    // the last embedded period (fatgen:903); a leading one does not count
    std::size_t lastDot = v.size();
    for(std::size_t i = v.size(); i-- > 0;) {
        if(v[i] == u'.') {
            lastDot = i;
            break;
        }
    }
    auto const put = [&](char16_t c, std::size_t& pos, std::size_t limit, std::size_t base) {
        if(c == u' ') {
            b.lossy = true;   // stripped (fatgen:889), so the name was not 8.3 as given
            return;
        }
        auto const u = upper16(c);
        char       o = '_';
        if(u < 0x80U && shortChar(static_cast<char>(u))) {
            o = static_cast<char>(u);
        } else {
            b.lossy = true;
        }
        if(pos < limit) {
            b.name[base + pos++] = std::byte{static_cast<std::uint8_t>(o)};
        } else {
            b.lossy = true;   // truncated
        }
    };
    std::size_t start = 0;
    while(start < v.size() && v[start] == u'.') {
        ++start;   // leading periods (fatgen:891)
        b.lossy = true;
    }
    std::size_t pos     = 0;
    auto const  primEnd = lastDot > start ? lastDot : v.size();
    for(std::size_t i = start; i < primEnd; ++i) {
        if(v[i] == u'.') {
            b.lossy = true;   // an embedded period that is not the last
            continue;
        }
        put(v[i], pos, 8, 0);
    }
    if(lastDot > start && lastDot < v.size()) {
        std::size_t ext = 0;
        for(std::size_t i = lastDot + 1; i < v.size(); ++i) { put(v[i], ext, 3, 8); }
    }
    if(pos == 0) {
        b.name[0] = std::byte{'_'};   // nothing usable before the extension
        b.lossy   = true;
    }
    if(b.name[0] == std::byte{0xE5}) { b.name[0] = std::byte{Dir::kanjiE5}; }
    return b;
}

/// The basis name with "~n" at the end of its primary part, the primary part cut so it stays within
/// eight characters (fatgen:927-933).
constexpr ShortName withTail(ShortName const& basis,
                             std::uint32_t    n) {
    std::array<char, 8> tail{};
    std::size_t         t = 0;
    for(auto v = n; v != 0; v /= 10U) { tail[t++] = static_cast<char>('0' + v % 10U); }
    std::size_t len = 0;
    while(len < 8 && basis[len] != std::byte{' '}) { ++len; }
    auto const keep = std::min(len, std::size_t{8} - (t + 1));
    ShortName  out  = basis;
    for(std::size_t i = keep; i < 8; ++i) { out[i] = std::byte{' '}; }
    out[keep] = std::byte{'~'};
    for(std::size_t i = 0; i < t; ++i) {
        out[keep + 1 + i] = std::byte{static_cast<std::uint8_t>(tail[t - 1 - i])};
    }
    return out;
}

static_assert([] {
    ShortName  b{};
    auto const s = std::string_view{"LETTER  DOC"};
    for(std::size_t i = 0; i < 11; ++i) { b[i] = std::byte{static_cast<std::uint8_t>(s[i])}; }
    auto const t = withTail(b, 3);
    auto const w = std::string_view{"LETTER~3DOC"};
    for(std::size_t i = 0; i < 11; ++i) {
        if(t[i] != std::byte{static_cast<std::uint8_t>(w[i])}) { return false; }
    }
    return true;
}());

// ---- names read from the disk -----------------------------------------------------------------

/// NT (and Linux vfat) keep "base in lower case" / "extension in lower case" in DIR_NTRes bits 3 and 4
/// for names that are 8.3 but not upper case, instead of long entries. fatgen103 calls the byte
/// reserved (fatgen:605); honoured when showing a name, never written.
inline constexpr std::uint8_t ntLowerBase = 0x08;
inline constexpr std::uint8_t ntLowerExt  = 0x10;

/// The short name as the user sees it ("README.TXT", or "readme.txt" with the NT flags); a byte
/// above 127 shows as '_' (fatgen:861). Returns the length written into `out`.
constexpr std::size_t shortToUtf8(std::span<std::byte const,
                                            11>   n,
                                  std::uint8_t    ntRes,
                                  std::span<char> out) {
    std::size_t len  = 0;
    auto const  emit = [&](std::byte b, bool lower) {
        auto c = std::to_integer<unsigned char>(b);
        if(len == 0 && c == Dir::kanjiE5) { c = 0xE5; }
        char o = c > 0x7FU ? '_' : static_cast<char>(c);
        if(lower && o >= 'A' && o <= 'Z') { o = static_cast<char>(o - 'A' + 'a'); }
        if(len < out.size()) { out[len++] = o; }
    };
    std::size_t base = 8;
    while(base > 0 && n[base - 1] == std::byte{' '}) { --base; }
    for(std::size_t i = 0; i < base; ++i) { emit(n[i], (ntRes & ntLowerBase) != 0); }
    std::size_t ext = 3;
    while(ext > 0 && n[8 + ext - 1] == std::byte{' '}) { --ext; }
    if(ext > 0 && len < out.size()) {
        out[len++] = '.';
        for(std::size_t i = 0; i < ext; ++i) { emit(n[8 + i], (ntRes & ntLowerExt) != 0); }
    }
    return len;
}

/// Case-insensitive equality of a long name and UCS-2 characters from the disk (fatgen:857).
constexpr bool sameName(std::span<char16_t const> a,
                        std::span<char16_t const> b) {
    if(a.size() != b.size()) { return false; }
    for(std::size_t i = 0; i < a.size(); ++i) {
        if(upper16(a[i]) != upper16(b[i])) { return false; }
    }
    return true;
}

/// Does `n` (as the caller named it) match a short name on the disk? The short name is upper case
/// by definition, so the caller's name is compared upper-cased.
constexpr bool matchesShort(LongName const& n,
                            std::span<std::byte const,
                                      11>   disk) {
    auto const s = exactShortUpper(n);
    if(!s) { return false; }
    for(std::size_t i = 0; i < 11; ++i) {
        if((*s)[i] != disk[i]) { return false; }
    }
    return true;
}

}   // namespace fs::fat::names

#pragma once
#include <cstdint>
#include <expected>
#include <string_view>

namespace fs {

enum class Error : std::uint8_t {
    io,             ///< the device refused a read or a write
    notFormatted,   ///< no FAT32 volume (no boot sector, no MBR partition with one)
    unsupported,   ///< a FAT12/16 volume, a GPT-partitioned card, a sector size other than 512, a newer FAT32 version
    corrupt,   ///< a structure that cannot be right: a cluster out of range, a loop in a chain
    notFound,
    exists,
    notDirectory,
    isDirectory,
    notEmpty,
    noSpace,       ///< no free cluster, or a directory at its 2 MB limit
    nameInvalid,   ///< empty, too long, or a character FAT does not allow
    tooManyOpen,
    tooManyFiles,   ///< the log store: more names than Config::MaxFiles keeps track of
    badHandle,      ///< closed, or never opened
    busy,           ///< open already (a file is open once at a time), or the volume is not mounted
    readOnly,       ///< ATTR_READ_ONLY, or a handle opened for reading
    tooLarge,       ///< past FAT's 4 GB - 1 file size, or a seek past the end
    invalid,        ///< an argument out of range
};

template<typename T = void>
using Result = std::expected<T, Error>;

constexpr std::string_view name(Error e) {
    switch(e) {
    case Error::io:           return "io";
    case Error::notFormatted: return "notFormatted";
    case Error::unsupported:  return "unsupported";
    case Error::corrupt:      return "corrupt";
    case Error::notFound:     return "notFound";
    case Error::exists:       return "exists";
    case Error::notDirectory: return "notDirectory";
    case Error::isDirectory:  return "isDirectory";
    case Error::notEmpty:     return "notEmpty";
    case Error::noSpace:      return "noSpace";
    case Error::nameInvalid:  return "nameInvalid";
    case Error::tooManyOpen:  return "tooManyOpen";
    case Error::tooManyFiles: return "tooManyFiles";
    case Error::badHandle:    return "badHandle";
    case Error::busy:         return "busy";
    case Error::readOnly:     return "readOnly";
    case Error::tooLarge:     return "tooLarge";
    case Error::invalid:      return "invalid";
    }
    return "?";
}

}   // namespace fs

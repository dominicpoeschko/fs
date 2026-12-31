# fs

File systems for microcontrollers: header-only, no allocation, no exceptions, C++26, like `net` and `gfx`.

| | what | storage | who reads it |
|---|---|---|---|
| `fs::fat` | FAT32: format, mount, files, directories, long names | a block device (an SD card) | any PC |
| `fs::log` | a log-structured file store | NOR flash (the MCU's own QSPI flash) | only this code |

```cmake
add_subdirectory(path/to/fs)              # or FS_ROOT as a sibling checkout
target_link_libraries(app PRIVATE fs::fs)
```

## FAT32 (`fs/fat/Format.hpp`, `fs/fat/Volume.hpp`)

```cpp
#include <fs/fat/Format.hpp>
#include <fs/fat/Volume.hpp>

fs::fat::format(dev, {.label = "DATA"});          // MBR + one FAT32 partition, aligned for SD cards
fs::fat::Volume<Dev> vol{dev};
vol.mount();
vol.mkdir("/logs");
auto f = vol.open("/logs/Messwerte 2026.csv", fs::fat::Open::Append);
vol.write(*f, std::as_bytes(std::span{line}));
vol.close(*f);
for(auto d = vol.openDir("/logs"); auto e = vol.readDir(*d); ) { ... (*e)->name() ... }
vol.unmount();
```

- **Storage**: anything with `blockCount()`, `readBlock(lba, span<byte, 512>)`, `writeBlock(lba, span<byte const, 512>)`
  (`fs/BlockDevice.hpp`). kvasir_devices' `SPI/SdBlockDevice.hpp` makes one of an SD card on the queued SPI master.
- **Format** follows Microsoft's FAT32 specification 1.03 (fatgen103, cited by line in the code): cluster size from its
  table, its FAT-size arithmetic, 32 reserved sectors, two mirrored FATs, FSInfo and the backup boot record. The
  partition and cluster 2 start on an SD allocation-unit boundary (4 MB up to 32 GB, 64 MB above; SD Physical Layer
  9.10, Table 4-48).
- **Names**: long names in UTF-8 (UCS-2 on the disk, up to 255 characters), 8.3 aliases by the spec's basis-name and
  numeric-tail algorithms, case-insensitive lookup, NT's lower-case flags honoured when listing.
- **Memory**: two 512-byte block caches and `Config::MaxOpenFiles` (4) open files of ~40 bytes; whole blocks of file
  data go straight between the caller's buffer and the device. Measured on a 32-bit build: `sizeof(Volume)` 1236 bytes;
  a `DirEntry` (`readDir`'s result, by value) 788 bytes; `open()` and `rename()` use about 1.5 KB of stack (a path of up
  to 32 components, two long names). Right for an RP2350, tight for a 16 KB SAM D21.
- **Paths**: '/'-separated, up to 32 components; "." and ".." as components are refused (`Error::nameInvalid`). A
  character beyond U+FFFF is stored as a surrogate pair, as Windows does.
- **Not done**: FAT12/16 and GPT-partitioned cards (refused as `Error::unsupported`), exFAT, sectors other than 512
  bytes, more than one handle on a file, the "dirty volume" bits.

## The log-structured store (`fs/log/Store.hpp`)

```cpp
fs::log::Store<Flash> store{flash};
if(!store.mount()) { store.format(); }
store.write("config", bytes);        // all of it, or - after a power cut - none of it
store.append("events", entry);       // the same for an append
store.read("config", 0, buffer);
store.remove("events");
```

- **Storage**: anything with `sectorBytes`, `sectorCount()`, `read`, `program` (1 -> 0 only) and `erase(sector)`
  (`fs/log/Flash.hpp`). chip_rp_common's `FlashRegion.hpp` makes one of a region of the RP2040/RP2350's QSPI flash.
- **Atomic**: every write() and append() is a segment of CRC-checked records whose last one is flagged final; a segment
  counts only once that record is on the flash. A power cut at any flash operation leaves every file as it was before
  the operation or as it would have been after it - the host test cuts the power at every single flash operation of
  four scenarios, and again during the recovery (2445 cut points).
- **Wear**: sectors are used round robin and the oldest one is collected (its live records copied, then erased), so
  the erase counts stay within one or two of each other.
- **Memory**: `Config::MaxSectors` x 16 bytes and `Config::MaxFiles` x ~70 bytes (5148 bytes at the defaults of 256 and
  16 on a 32-bit build). Every `read()` walks the record headers of every used sector (there is no index on the flash):
  fine on the MCU's own memory-mapped flash, which suits a few files of up to tens of KB; not for an external SPI flash.
- **Limits**: more names on the flash than `Config::MaxFiles` are invisible after a mount and `stats().hiddenNames` says
  so (`append()` of an unknown name is then refused, so an invisible file is never replaced). A file remembers
  `Config::MaxStaleSegments` (4) appends cut short by segment; past that every record of the file is checked against the
  flash on each read and collection (correct, slow) until its next append rewrites it whole.
- **Flash pages**: a record goes out in one program per 256-byte page it touches, so a page is programmed once for every
  record that starts or ends in it (eight for a page of 32-byte entries). The flash data sheets on hand do not say how
  many programs a page tolerates between erases (see `fs/log/Flash.hpp`).

## Tests (`test/`)

```sh
cmake -S test -B build/clang -G Ninja -DCMAKE_CXX_COMPILER=clang++ && cmake --build build/clang && ctest --test-dir build/clang
```

clang with `-Weverything` + ASan/UBSan, gcc with `-Wconversion`, also `-m32`. The FAT tests need `mkfs.fat`,
`fsck.fat` (dosfstools), mtools and `sfdisk`: every image this library writes must pass `fsck.fat -n -V`, and mtools
must read back every byte under the same names; what mtools writes, this library must read.

On hardware (an RP2350 board): a format test formats a 32 GB SD card and writes/reads a tree of files (2765 checks,
0 failures); a log-store test runs the store on 256 KB of the board's flash and is reset at random moments.

## License

MIT, see [LICENSE](LICENSE).

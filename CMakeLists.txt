cmake_minimum_required(VERSION 3.28)

# fs: header-only, allocation-free file systems for microcontrollers.
#
# fs::fat   FAT32 on a block device (an SD card, a RAM disk): format, mount, files, directories and long names, readable
# and writable by any PC. fs::log   a log-structured file store for NOR flash that only this code reads: every write is
# appended, a power loss at any point leaves each file either as it was or as it was written, and the wear is spread
# over the whole region.
#
# The library depends on the standard library and nothing else; the storage it runs on comes in through a concept
# (fs/BlockDevice.hpp, fs/log/Flash.hpp), so the Kvasir drivers that provide one (kvasir_devices' SPI/SdBlockDevice.hpp,
# chip_rp_common's flash) stay where they are.
#
# add_subdirectory(path/to/fs)           # or as a sibling checkout (FS_ROOT) target_link_libraries(app PRIVATE fs::fs)
#
# The host tests (test/) are a separate CMake project: `cmake -S test -B build/clang && cmake --build build/clang &&
# ctest --test-dir build/clang`.
project(
    fs
    VERSION 0.1.0
    DESCRIPTION "header-only file systems for microcontrollers: FAT32 and a log-structured flash store"
    LANGUAGES CXX)

if(TARGET fs)
    return()
endif()

add_library(fs INTERFACE)
target_include_directories(fs INTERFACE ${CMAKE_CURRENT_LIST_DIR}/src)
target_compile_features(fs INTERFACE cxx_std_26)
add_library(fs::fs ALIAS fs)

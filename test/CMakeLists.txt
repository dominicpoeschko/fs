# The host tests of fs: FAT32 against the host's own FAT tools (mkfs.fat, fsck.fat and mtools from dosfstools and mtools
# must be installed - the tests say which is missing), and the log-structured flash store against a simulated NOR flash
# that loses power at every step. How to run them (the justfile has the same):
#
# * clang: cmake -S test -B build/clang -G Ninja -DCMAKE_CXX_COMPILER=clang++
# * gcc: CXX=g++ cmake -S test -B build/gcc -G Ninja
# * then: cmake --build build/<config> && ctest --test-dir build/<config> --output-on-failure
cmake_minimum_required(VERSION 3.28)

project(fs_test LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 26)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)
# No build type is CI's build (.github/workflows/ci.yml): Release with its asserts, -O3 without NDEBUG - the firmware
# that uses fs keeps its assert()s too.
if(NOT CMAKE_BUILD_TYPE)
    set(CMAKE_BUILD_TYPE
        Release
        CACHE STRING "" FORCE)
    set(CMAKE_CXX_FLAGS_RELEASE
        -O3
        CACHE STRING "" FORCE)
endif()

add_subdirectory(${CMAKE_CURRENT_SOURCE_DIR}/.. fs_build)
enable_testing()

# The warning set the firmware builds hold every header to (Kvasir_SDK/cmake, kvasir_devices' tests): clang -Weverything
# with ASan/UBSan (-g: the reports name file and line), gcc -Wall -Wextra -Wconversion. The firmware's language flags
# too (no exceptions, no RTTI), so a construct the target rejects fails here first.
function(fs_test name)
    add_executable(${name} ${name}.cpp)
    target_link_libraries(${name} PRIVATE fs::fs)
    target_include_directories(${name} PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
    target_compile_options(${name} PRIVATE -fno-exceptions -fno-rtti)
    if(CMAKE_CXX_COMPILER_ID MATCHES "Clang")
        target_compile_options(
            ${name}
            PRIVATE -Weverything
                    -Wno-c++98-compat
                    -Wno-c++98-compat-pedantic
                    -Wno-c++20-compat
                    -Wno-pre-c2x-compat
                    -Wno-padded
                    -Wno-switch-default
                    -Wno-covered-switch-default
                    -Wno-unsafe-buffer-usage
                    -Wno-exit-time-destructors
                    -Wno-global-constructors
                    -Wno-unknown-warning-option
                    -Wno-nrvo
                    -pedantic-errors
                    -fsanitize=address,undefined
                    -fno-sanitize-recover=all
                    -fno-omit-frame-pointer
                    -g)
        target_link_options(${name} PRIVATE -fsanitize=address,undefined)
        # -Wlifetime-safety-* is part of -Weverything. The two suggestion groups only propose [[clang::lifetimebound]]
        # marks - the library has them (FS_LIFETIMEBOUND), the test helpers do not need them - as the firmware warning
        # list (Kvasir_SDK/cmake/kvasir_warnings.cmake) does; the dangling/invalidation checks stay on.
        target_compile_options(${name} PRIVATE -Wno-lifetime-safety-intra-tu-suggestions
                                               -Wno-lifetime-safety-intra-tu-constructor-suggestions)
    else()
        target_compile_options(${name} PRIVATE -Wall -Wextra -pedantic -Wconversion -Wsign-conversion)
    endif()
    # Where the tests write their images: the build directory, compiled in (no environment read at run time).
    target_compile_definitions(${name} PRIVATE "FS_TEST_DIR=\"${CMAKE_CURRENT_BINARY_DIR}\"")
    add_test(NAME ${name} COMMAND ${name})
    # UBSan: -fno-sanitize-recover=all above already ends a test at its first report; halt_on_error says the same to a
    # build that lost the flag, and the stack trace says where.
    set_tests_properties(
        ${name} PROPERTIES ENVIRONMENT "MTOOLS_SKIP_CHECK=1;UBSAN_OPTIONS=halt_on_error=1:print_stacktrace=1"
                           SKIP_RETURN_CODE 77)
endfunction()

foreach(
    t
    names_test
    fat_format_test
    fat_interop_test
    fat_model_test
    fat_fault_test
    logfs_test
    crc_test)
    fs_test(${t})
endforeach()

# fs: the host tests. `just test` runs clang and gcc, `just test32` the 32-bit build.
set shell := ["bash", "-euo", "pipefail", "-c"]

# The Kvasir_SDK checkout whose tools/tidy.py and .clang-tidy `tidy` uses (the sibling, or KVASIR_ROOT)
kvasir_root := env('KVASIR_ROOT', parent_directory(source_directory()) / 'Kvasir_SDK')
# The SDK's tools (tidy.py, layer_check.py): kvasir_root if it has them, else a shallow clone of master (no submodules)
# in .kvasir_sdk/, made by the first recipe that needs it (sdk-tools); `just clean-all` removes it.
sdk_tools := if path_exists(kvasir_root / "tools" / "tidy.py") == "true" { kvasir_root } else { source_directory() / ".kvasir_sdk" }

# Release with its asserts (-O3, no NDEBUG), as CI builds the tests (test/CMakeLists.txt's default; spelled out for a
# tree configured before)
release_with_asserts := "-DCMAKE_BUILD_TYPE=Release -DCMAKE_CXX_FLAGS_RELEASE=-O3"

default:
    @just --list

test:
    cmake -S test -B build/clang -G Ninja -DCMAKE_CXX_COMPILER=clang++ {{ release_with_asserts }} > /dev/null
    cmake --build build/clang
    ctest --test-dir build/clang --output-on-failure -j{{ num_cpus() }}
    CXX=g++ cmake -S test -B build/gcc -G Ninja {{ release_with_asserts }} > /dev/null
    cmake --build build/gcc
    ctest --test-dir build/gcc --output-on-failure -j{{ num_cpus() }}

test32:
    CXX=g++ CXXFLAGS=-m32 LDFLAGS=-m32 cmake -S test -B build/gcc32 -G Ninja {{ release_with_asserts }} > /dev/null
    cmake --build build/gcc32
    ctest --test-dir build/gcc32 --output-on-failure -j{{ num_cpus() }}

# Every build tree (clang, gcc, gcc32) and the cloned SDK tools (.kvasir_sdk/)
clean-all:
    rm -rf "{{ source_directory() }}/build" "{{ source_directory() }}/.kvasir_sdk"

# Clone the SDK's tools into .kvasir_sdk/ when there is no Kvasir_SDK to take them from
[private]
sdk-tools:
    @[ -f "{{ sdk_tools }}/tools/tidy.py" ] || git clone --quiet --depth 1 https://github.com/kvasir-io/Kvasir_SDK.git "{{ sdk_tools }}"

# --- clang-tidy ----------------------------------------------------------------

# Kvasir_SDK/tools/tidy.py with the SDK's .clang-tidy over build/clang (`just test` configures it): findings in this repository fail, the
# other libraries' count as foreign. `just tidy --changed`, `just tidy --fix`, `--audit <check>`, `--only '<glob>'`.
# clang-tidy over the clang host tree (exit 0 clean, 1 findings)
[positional-arguments]
tidy *args: sdk-tools
    python3 -B "{{ sdk_tools }}/tools/tidy.py" --tree "{{ source_directory() }}/build/clang" --repo "{{ source_directory() }}" "$@"

# The configured clang tree `tidy` reads, if there is one (the workspace's `just tidy` collects them)
tidy-trees:
    @[ ! -f "{{ source_directory() }}/build/clang/compile_commands.json" ] || echo "{{ source_directory() }}/build/clang"

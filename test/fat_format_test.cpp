// format() against the host's FAT tools: every image it makes must pass `fsck.fat -n` and read in mtools with the
// geometry format() reported, the partition table must be what sfdisk expects, and the volume must mount. The other
// way round too: a volume mkfs.fat made mounts here.
#include "Check.hpp"
#include "Host.hpp"
#include "Ram.hpp"

#include <fs/fat/Format.hpp>
#include <fs/fat/Volume.hpp>
#include <string>

using namespace fs;
using namespace fs::fat;
using namespace fs::test;

namespace {

std::string image(std::string const& name) { return workDir() + "/" + name + ".img"; }

/// The volume alone (what fsck.fat and mtools take without an offset).
std::string volumeFile(RamBlockDevice&    dev,
                       Geometry const&    g,
                       std::string const& name) {
    auto const path = image(name);
    auto const all  = std::span<std::byte const>{dev.bytes()};
    check(writeFile(path,
                    all.subspan(std::size_t{g.partitionStart} * blockBytes,
                                std::size_t{g.totalSectors} * blockBytes)),
          "wrote " + path);
    return path;
}

void formatAndCheck(std::uint32_t    blocks,
                    bool             partition,
                    std::string_view label) {
    auto const name = "fmt_" + std::to_string(blocks) + (partition ? "_mbr" : "_flat");
    testCase(name.c_str());
    RamBlockDevice dev{blocks};
    auto const     g = format(dev, FormatOptions{.label = label, .partition = partition});
    if(!check(g.has_value(), "format")) { return; }
    auto const align = Detail::sdMaxAu(blocks);
    if(partition) {
        check(g->partitionStart == align, "the partition starts on the AU boundary");
        check((g->partitionStart + g->firstDataSector()) % align == 0,
              "cluster 2 starts on an AU boundary");
        auto const whole = image(name + "_whole");
        check(writeFile(whole, dev.bytes()), "whole image");
        auto const s     = run("sfdisk -d " + whole);
        auto const start = s.output.find("start=");
        auto const value = start == std::string::npos
                           ? std::string{}
                           : s.output.substr(start + 6, s.output.find(',', start) - start - 6);
        check(s.status == 0 && value.find_first_not_of(' ') != std::string::npos
                && std::stoul(value.substr(value.find_first_not_of(' '))) == align
                && s.output.contains("type=c"),
              "sfdisk sees one type 0x0C partition at " + std::to_string(align) + ":\n" + s.output);
    }
    auto const vol = volumeFile(dev, *g, name);
    auto const f   = run("fsck.fat -n -v " + vol);
    check(f.status == 0, "fsck.fat -n is clean:\n" + f.output);
    check(f.output.contains("32 bit entries"), "fsck.fat sees FAT32 (32 bit entries)");
    auto const m = run("minfo -i " + vol + " ::");
    check(m.status == 0, "minfo reads it:\n" + m.output);
    check(m.output.contains("cluster size: " + std::to_string(g->sectorsPerCluster) + " sectors"),
          "minfo: sectors per cluster " + std::to_string(g->sectorsPerCluster));
    if(label != "NO NAME") {
        auto const l = run("mlabel -s -i " + vol + " ::");
        check(l.output.contains(label), "mlabel shows the label: " + l.output);
    }

    Volume<RamBlockDevice> v{dev};
    auto const             r = v.mount();
    if(!check(r.has_value(), "mounts")) { return; }
    check(v.clusterCount() == g->clusters, "the cluster count format() reported");
    check(v.partitionStart() == g->partitionStart, "found the partition");
    auto const free = v.freeBytes();
    check(free && *free == std::uint64_t{g->clusters - 1U} * v.clusterBytes(),
          "free = every cluster but the root's");
    auto const counted = v.countFreeClusters();
    check(counted && *counted == g->clusters - 1U, "and the FAT agrees");
    check(v.unmount().has_value(), "unmounts");
}

}   // namespace

int main() {
    for(auto const* tool : {"fsck.fat", "minfo", "mlabel", "mkfs.fat", "sfdisk"}) {
        if(!have(tool)) {
            std::printf("SKIP: %s is not installed (dosfstools, mtools, util-linux)\n", tool);
            return 77;
        }
    }

    formatAndCheck(64U * 2048U, true, "KVASIR");     // 64 MB: 512 KB AU, 1 sector a cluster
    formatAndCheck(64U * 2048U, false, "NO NAME");   // the same without a partition table
    formatAndCheck(260U * 2048U,
                   true,
                   "EDGE");   // 532 480 sectors: the last one-sector-cluster size (fatgen:526)
    formatAndCheck(300U * 2048U, true, "BIGGER");   // 8 sectors a cluster, 2 MB AU

    testCase("the plan for SD cards too big to format in a test");
    {
        // a 32 GB SD card's size as read from the card: 62 333 952 blocks
        auto const g = Detail::plan(62'333'952U, FormatOptions{});
        check(g.has_value(), "32 GB plan");
        check(g->partitionStart == 8192, "4 MB AU (Table 4-48, up to 32 GB)");
        check(g->sectorsPerCluster == 32, "16 KB clusters (fatgen:526, up to 32 GB)");
        check((g->partitionStart + g->firstDataSector()) % 8192 == 0, "data on an AU boundary");
        check(std::uint64_t{g->fatSectors} * 128U >= g->clusters + 2U,
              "the FAT covers every cluster");
        auto const big = Detail::plan(128'000'000U, FormatOptions{});
        check(big && big->partitionStart == 64U * 2048U && big->sectorsPerCluster == 64,
              "64 GB: 64 MB AU, 32 KB clusters");
        check(!Detail::plan(40'000U, FormatOptions{}).has_value(), "20 MB is too small for FAT32");
    }

    testCase("a volume mkfs.fat made mounts");
    {
        auto const path = image("mkfs_made");
        check(run("rm -f " + path + " && mkfs.fat -C -F 32 -n HOSTMADE " + path + " 131072").status
                == 0,
              "mkfs.fat");
        auto const     bytes = readFile(path);
        RamBlockDevice dev{static_cast<std::uint32_t>(bytes.size() / blockBytes)};
        std::ranges::copy(bytes, dev.bytes().begin());
        Volume<RamBlockDevice> v{dev};
        check(v.mount().has_value(), "mounts");
        check(v.label().starts_with("HOSTMADE"), "BS_VolLab");
        auto const st = v.stat("/");
        check(st && st->directory, "the root");
    }

    testCase("what is not FAT32 is refused");
    {
        RamBlockDevice         blank{4096};
        Volume<RamBlockDevice> v{blank};
        check(v.mount().error() == Error::notFormatted, "all zeros: notFormatted");
        auto const path = image("fat16");
        check(run("rm -f " + path + " && mkfs.fat -C -F 16 " + path + " 32768").status == 0,
              "mkfs.fat -F 16");
        auto const     bytes = readFile(path);
        RamBlockDevice dev{static_cast<std::uint32_t>(bytes.size() / blockBytes)};
        std::ranges::copy(bytes, dev.bytes().begin());
        Volume<RamBlockDevice> w{dev};
        check(w.mount().error() == Error::unsupported, "FAT16: unsupported");
    }
    return finish();
}

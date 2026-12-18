#pragma once

#include <cstdint>
#include <string>
#include <vector>

enum class SizeFormat { Raw, Human, SI };
enum class SortKey { Size, Name, Time };

struct Options {
    SizeFormat format = SizeFormat::Raw;
    uint64_t block_size = 1;
    bool apparent = false;
    bool show_files = false;
    bool follow_links = false;
    bool one_fs = false;
    bool fetch_cloud = false;
    std::vector<std::string> excludes;
    int64_t threshold = 0;
    SortKey sort = SortKey::Size;
    bool reverse = false;
};

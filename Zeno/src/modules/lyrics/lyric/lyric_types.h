#pragma once
#include <cstdint>
#include <string>
#include <vector>

struct LyricChar {
    int64_t startMs = 0;
    int64_t endMs = 0;
    std::wstring text;
};

struct LyricLine {
    int64_t ms = 0;
    std::wstring text;
    std::vector<LyricChar> chars; // 非空表示有逐字时间轴；text 为 chars 拼接
};

#include "logging/runtime_logger.h"

#include <spdlog/spdlog.h>
#include <cstdio>

namespace runtime_log {

void write(const std::wstring& message) {
#ifndef NDEBUG
    if (!message.empty()) {
        spdlog::debug(L"[Lyrics] {}", message);
    }
#else
    (void)message;
#endif
}

void writef(const wchar_t* fmt, ...) {
#ifndef NDEBUG
    if (!fmt)
        return;
    wchar_t buf[1024]{};
    va_list args;
    va_start(args, fmt);
    std::vswprintf(buf, sizeof(buf) / sizeof(buf[0]), fmt, args);
    va_end(args);
    spdlog::debug(L"[Lyrics] {}", buf);
#else
    (void)fmt;
#endif
}

} // namespace runtime_log

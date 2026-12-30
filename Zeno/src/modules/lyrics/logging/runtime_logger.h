#pragma once
#include <cstdarg>
#include <string>

namespace runtime_log {

void write(const std::wstring& message);
void writef(const wchar_t* fmt, ...);

} // namespace runtime_log

#pragma once

#include <cstdio>
#include <string>

namespace tm_lite
{
    // Formats network speed in bytes/sec using TrafficMonitor's short auto mode
    // with byte units and space separator: e.g. "0.3 K/s", "12 K/s", "1.4 M/s", "1.25 G/s".
    inline std::wstring FormatNetSpeedShort(unsigned long long bytesPerSec)
    {
        wchar_t buf[64]{};
        if (bytesPerSec < 1024ULL * 10)
        {
            swprintf_s(buf, L"%.1f K/s", static_cast<double>(bytesPerSec) / 1024.0);
        }
        else if (bytesPerSec < 1024ULL * 1000)
        {
            swprintf_s(buf, L"%.0f K/s", static_cast<double>(bytesPerSec) / 1024.0);
        }
        else if (bytesPerSec < 1024ULL * 1024 * 1000)
        {
            swprintf_s(buf, L"%.1f M/s", static_cast<double>(bytesPerSec) / (1024.0 * 1024.0));
        }
        else
        {
            swprintf_s(buf, L"%.2f G/s", static_cast<double>(bytesPerSec) / (1024.0 * 1024.0 * 1024.0));
        }
        return buf;
    }

    // Formats percentage with space separator: e.g. "8 %", "78 %", "-- %".
    inline std::wstring FormatPercent(int value)
    {
        if (value < 0)
            return L"-- %";
        wchar_t buf[32]{};
        swprintf_s(buf, L"%d %%", value);
        return buf;
    }

    // Formats KB size matching TrafficMonitor::CCommon::KBytesToString:
    // e.g. "512 KB", "276.82 MB", "6.91 GB", "1.02 TB".
    inline std::wstring FormatKBytes(unsigned long long kb)
    {
        wchar_t buf[64]{};
        if (kb < 1024ULL)
        {
            swprintf_s(buf, L"%llu KB", kb);
        }
        else if (kb < 1024ULL * 1024)
        {
            swprintf_s(buf, L"%.2f MB", static_cast<double>(kb) / 1024.0);
        }
        else if (kb < 1024ULL * 1024 * 1024)
        {
            swprintf_s(buf, L"%.2f GB", static_cast<double>(kb) / (1024.0 * 1024.0));
        }
        else
        {
            swprintf_s(buf, L"%.2f TB", static_cast<double>(kb) / (1024.0 * 1024.0 * 1024.0));
        }
        return buf;
    }

    // Formats CPU frequency in GHz: e.g. "3.72 GHz".
    inline std::wstring FormatCpuFreq(float ghz)
    {
        if (ghz < 0.0f)
            return L"-- GHz";
        wchar_t buf[32]{};
        swprintf_s(buf, L"%.2f GHz", static_cast<double>(ghz));
        return buf;
    }
}

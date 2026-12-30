#pragma once

#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif

#include <Windows.h>
#include <Pdh.h>
#include <string>
#include <vector>

namespace tm_lite
{
    struct PdhCounterValueItem
    {
        std::wstring name;
        double value{};
    };

    class PdhQuery
    {
    public:
        explicit PdhQuery(std::wstring counterPath);
        ~PdhQuery();

        PdhQuery(const PdhQuery&) = delete;
        PdhQuery& operator=(const PdhQuery&) = delete;

        bool EnsureInitialized();
        bool IsInitialized() const noexcept { return m_initialized; }

        // Collects a raw sample without reading formatted values (useful to prime rate counters).
        bool CollectOnly();

        bool QueryValue(double& outValue);
        bool QueryValues(std::vector<PdhCounterValueItem>& outValues);

        void Close();

    private:
        std::wstring m_counterPath;
        HQUERY m_query{ nullptr };
        HCOUNTER m_counter{ nullptr };
        bool m_initialized{ false };
        bool m_initFailed{ false };
    };
}

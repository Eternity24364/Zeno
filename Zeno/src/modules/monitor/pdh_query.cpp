#include "pdh_query.hpp"
#include <PdhMsg.h>
#include <cstdlib>

namespace tm_lite
{
    PdhQuery::PdhQuery(std::wstring counterPath)
        : m_counterPath(std::move(counterPath))
    {
    }

    PdhQuery::~PdhQuery()
    {
        Close();
    }

    void PdhQuery::Close()
    {
        if (m_query)
        {
            PdhCloseQuery(m_query);
            m_query = nullptr;
            m_counter = nullptr;
        }
        m_initialized = false;
        m_initFailed = false;
    }

    bool PdhQuery::EnsureInitialized()
    {
        if (m_initialized)
            return true;
        if (m_initFailed)
            return false;

        PDH_STATUS status = PdhOpenQueryW(nullptr, 0, &m_query);
        if (status != ERROR_SUCCESS)
        {
            m_initFailed = true;
            return false;
        }

        // Prefer English counter path (works consistently across all Windows locales on Vista+)
        status = PdhAddEnglishCounterW(m_query, m_counterPath.c_str(), 0, &m_counter);
        if (status != ERROR_SUCCESS)
        {
            status = PdhAddCounterW(m_query, m_counterPath.c_str(), 0, &m_counter);
            if (status != ERROR_SUCCESS)
            {
                Close();
                m_initFailed = true;
                return false;
            }
        }

        PdhCollectQueryData(m_query);
        m_initialized = true;
        return true;
    }

    bool PdhQuery::CollectOnly()
    {
        if (!EnsureInitialized())
            return false;
        return PdhCollectQueryData(m_query) == ERROR_SUCCESS;
    }

    bool PdhQuery::QueryValue(double& outValue)
    {
        if (!EnsureInitialized())
            return false;

        if (PdhCollectQueryData(m_query) != ERROR_SUCCESS)
            return false;

        PDH_FMT_COUNTERVALUE pdhValue{};
        DWORD counterType = 0;
        PDH_STATUS status = PdhGetFormattedCounterValue(m_counter, PDH_FMT_DOUBLE, &counterType, &pdhValue);
        if (status != ERROR_SUCCESS)
            return false;

        outValue = pdhValue.doubleValue;
        return true;
    }

    bool PdhQuery::QueryValues(std::vector<PdhCounterValueItem>& outValues)
    {
        outValues.clear();
        if (!EnsureInitialized())
            return false;

        if (PdhCollectQueryData(m_query) != ERROR_SUCCESS)
            return false;

        DWORD bufferSize = 0;
        DWORD itemCount = 0;
        PDH_STATUS status = PdhGetFormattedCounterArrayW(m_counter, PDH_FMT_DOUBLE, &bufferSize, &itemCount, nullptr);
        if (status != PDH_MORE_DATA || bufferSize == 0)
            return false;

        std::vector<BYTE> buffer(bufferSize);
        auto* items = reinterpret_cast<PDH_FMT_COUNTERVALUE_ITEM_W*>(buffer.data());
        status = PdhGetFormattedCounterArrayW(m_counter, PDH_FMT_DOUBLE, &bufferSize, &itemCount, items);
        if (status != ERROR_SUCCESS)
            return false;

        outValues.reserve(itemCount);
        for (DWORD i = 0; i < itemCount; ++i)
        {
            if (items[i].FmtValue.CStatus == ERROR_SUCCESS || items[i].FmtValue.CStatus == PDH_CSTATUS_NEW_DATA)
            {
                PdhCounterValueItem item;
                item.name = items[i].szName ? items[i].szName : L"";
                item.value = items[i].FmtValue.doubleValue;
                outValues.push_back(std::move(item));
            }
        }
        return !outValues.empty();
    }
}

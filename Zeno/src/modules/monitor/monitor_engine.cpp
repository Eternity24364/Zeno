#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif

#include <winsock2.h>
#include <ws2tcpip.h>
#include <Windows.h>
#include <iphlpapi.h>
#include <netioapi.h>

#include "monitor_engine.hpp"

#include <powerbase.h>
#include <algorithm>
#include <cmath>
#include <cwchar>
#include <map>
#include <unordered_set>

#pragma comment(lib, "iphlpapi.lib")
#pragma comment(lib, "pdh.lib")
#pragma comment(lib, "powrprof.lib")

namespace tm_lite
{
    namespace
    {
        struct LocalProcessorPowerInfo
        {
            ULONG Number;
            ULONG MaxMhz;
            ULONG CurrentMhz;
            ULONG MhzLimit;
            ULONG MaxIdleState;
            ULONG CurrentIdleState;
        };

        struct MibIfTable2Guard
        {
            PMIB_IF_TABLE2 ptr{ nullptr };
            ~MibIfTable2Guard()
            {
                if (ptr)
                    FreeMibTable(ptr);
            }
            MibIfTable2Guard() = default;
            MibIfTable2Guard(const MibIfTable2Guard&) = delete;
            MibIfTable2Guard& operator=(const MibIfTable2Guard&) = delete;
        };

        const MIB_IF_ROW2* FindRowByLuid(const MIB_IF_TABLE2* table, uint64_t luid) noexcept
        {
            if (!table || luid == 0)
                return nullptr;
            for (ULONG i = 0; i < table->NumEntries; ++i)
            {
                if (table->Table[i].InterfaceLuid.Value == luid)
                    return &table->Table[i];
            }
            return nullptr;
        }

        std::wstring SafeWideDescription(const WCHAR (&buf)[IF_MAX_STRING_SIZE + 1])
        {
            return std::wstring(buf, wcsnlen(buf, IF_MAX_STRING_SIZE + 1));
        }

        int PickBestAdapterIndex(const std::vector<NetworkAdapterItem>& adapters, const MIB_IF_TABLE2* table) noexcept
        {
            int bestIdx = 0;
            bool foundUp = false;
            uint64_t maxBytes = 0;
            for (size_t i = 0; i < adapters.size(); ++i)
            {
                const MIB_IF_ROW2* row = FindRowByLuid(table, adapters[i].luid);
                if (row && row->OperStatus == IfOperStatusUp)
                {
                    const uint64_t total = row->InOctets + row->OutOctets;
                    if (!foundUp || total > maxBytes)
                    {
                        foundUp = true;
                        maxBytes = total;
                        bestIdx = static_cast<int>(i);
                    }
                }
            }
            return bestIdx;
        }

        int64_t DiffFileTime(const FILETIME& prev, const FILETIME& curr) noexcept
        {
            const int64_t a = (static_cast<int64_t>(prev.dwHighDateTime) << 32) | prev.dwLowDateTime;
            const int64_t b = (static_cast<int64_t>(curr.dwHighDateTime) << 32) | curr.dwLowDateTime;
            return b - a;
        }
    }

    MonitorEngine::MonitorEngine(RuntimeConfig& config)
        : m_config(config)
        , m_history(RuntimeConfig::GetHistoryFilePath())
        , m_preferredAdapterName(config.selected_adapter_name)
        , m_cpuFreqPdh(L"\\Processor Information(_Total)\\% Processor Performance")
        , m_gpuUsagePdh(L"\\GPU Engine(*)\\Utilization Percentage")
        , m_diskIdlePdh(L"\\PhysicalDisk(_Total)\\% Idle Time")
    {
        // Query max CPU frequency once (used by % Processor Performance -> GHz)
        SYSTEM_INFO si{};
        GetSystemInfo(&si);
        if (si.dwNumberOfProcessors > 0)
        {
            std::vector<LocalProcessorPowerInfo> ppInfo(si.dwNumberOfProcessors);
            if (CallNtPowerInformation(
                    ProcessorInformation,
                    nullptr,
                    0,
                    ppInfo.data(),
                    static_cast<ULONG>(sizeof(LocalProcessorPowerInfo) * ppInfo.size())) == 0)
            {
                for (const auto& info : ppInfo)
                {
                    m_maxCpuFreqGhz = std::max(m_maxCpuFreqGhz, static_cast<float>(info.MaxMhz) / 1000.0f);
                }
            }
        }
    }

    MonitorEngine::~MonitorEngine()
    {
        Stop();
    }

    void MonitorEngine::Start(UpdateCallback onUpdate)
    {
        m_onUpdate = std::move(onUpdate);
        m_stopRequested.store(false, std::memory_order_release);

        m_history.LoadWithBackupRecovery();
        {
            std::lock_guard<std::mutex> lock(m_dataMutex);
            m_snapshot.today_up_bytes = m_history.GetTodayUpBytes();
            m_snapshot.today_down_bytes = m_history.GetTodayDownBytes();
            InitConnectionsLocked();
        }

        // Prime GetSystemTimes baseline (zero pdh.dll load until user actually hovers tooltip)
        GetSystemTimes(&m_prevIdleTime, &m_prevKernelTime, &m_prevUserTime);

        m_wakeEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        m_worker = std::thread(&MonitorEngine::WorkerLoop, this);
    }

    void MonitorEngine::Stop()
    {
        m_stopRequested.store(true, std::memory_order_release);
        if (m_wakeEvent)
            SetEvent(m_wakeEvent);
        if (m_worker.joinable())
            m_worker.join();
        if (m_wakeEvent)
        {
            CloseHandle(m_wakeEvent);
            m_wakeEvent = nullptr;
        }
        FlushHistoryAndBackup();
    }

    void MonitorEngine::FlushHistoryAndBackup()
    {
        std::lock_guard<std::mutex> lock(m_dataMutex);
        if (m_history.SaveFull())
        {
            m_history.BackupFile();
        }
    }

    MonitorSnapshot MonitorEngine::GetSnapshot() const
    {
        std::lock_guard<std::mutex> lock(m_dataMutex);
        return m_snapshot;
    }

    RuntimeConfig MonitorEngine::GetConfigSnapshot() const
    {
        std::lock_guard<std::mutex> lock(m_dataMutex);
        return m_config;
    }

    void MonitorEngine::ReloadConfig()
    {
        std::lock_guard<std::mutex> lock(m_dataMutex);
        const std::wstring prevSelected = m_config.selected_adapter_name;
        const bool prevAuto = m_config.auto_select_adapter;
        m_config.Load();
        if (m_config.auto_select_adapter && prevAuto && !prevSelected.empty())
        {
            // Keep active auto-selected adapter in memory if INI only changed double_click_exe
            m_config.selected_adapter_name = prevSelected;
        }
        else
        {
            m_preferredAdapterName = m_config.selected_adapter_name;
        }
    }

    void MonitorEngine::SetDoubleClickExe(const std::wstring& exePath)
    {
        std::lock_guard<std::mutex> lock(m_dataMutex);
        m_config.double_click_exe = exePath;
        RuntimeConfig::SaveDoubleClickExe(m_config.double_click_exe);
    }

    void MonitorEngine::SaveConfig() const
    {
        std::lock_guard<std::mutex> lock(m_dataMutex);
        m_config.Save();
    }

    std::vector<NetworkAdapterItem> MonitorEngine::GetAdapters() const
    {
        std::lock_guard<std::mutex> lock(m_dataMutex);
        return m_adapters;
    }

    int MonitorEngine::GetSelectedAdapterIndex() const
    {
        std::lock_guard<std::mutex> lock(m_dataMutex);
        return m_selectedAdapter;
    }

    std::vector<HistoryTrafficRecord> MonitorEngine::GetHistoryRecords() const
    {
        std::lock_guard<std::mutex> lock(m_dataMutex);
        return m_history.GetAllRecords();
    }

    void MonitorEngine::SelectAutoAdapter()
    {
        {
            std::lock_guard<std::mutex> lock(m_dataMutex);
            m_config.auto_select_adapter = true;
            m_config.select_all_adapters = false;
            AutoSelectLocked();
            m_connectionChanged = true;
            m_config.Save();
        }
        if (m_wakeEvent) SetEvent(m_wakeEvent);
    }

    void MonitorEngine::SelectAllAdapters()
    {
        {
            std::lock_guard<std::mutex> lock(m_dataMutex);
            m_config.select_all_adapters = true;
            m_config.auto_select_adapter = false;
            m_connectionChanged = true;
            m_config.Save();
        }
        if (m_wakeEvent) SetEvent(m_wakeEvent);
    }

    void MonitorEngine::SelectAdapterByIndex(int index)
    {
        {
            std::lock_guard<std::mutex> lock(m_dataMutex);
            if (index >= 0 && index < static_cast<int>(m_adapters.size()))
            {
                m_selectedAdapter = index;
                m_selectedLuid = m_adapters[index].luid;
                m_preferredAdapterName = m_adapters[index].description;
                m_config.selected_adapter_name = m_preferredAdapterName;
                m_config.auto_select_adapter = false;
                m_config.select_all_adapters = false;
                m_connectionChanged = true;
                m_config.Save();
            }
        }
        if (m_wakeEvent) SetEvent(m_wakeEvent);
    }

    void MonitorEngine::RequestRefreshAdapters()
    {
        m_refreshAdaptersRequested.store(true, std::memory_order_release);
        if (m_wakeEvent) SetEvent(m_wakeEvent);
    }

    void MonitorEngine::SetTooltipHovered(bool hovered)
    {
        bool prev = m_tooltipHovered.exchange(hovered, std::memory_order_acq_rel);
        if (hovered && !prev)
        {
            m_hoverJustLeft.store(false, std::memory_order_release);
            m_hoverJustEntered.store(true, std::memory_order_release);
            if (m_wakeEvent) SetEvent(m_wakeEvent);
        }
        else if (!hovered && prev)
        {
            m_hoverJustEntered.store(false, std::memory_order_release);
            m_hoverJustLeft.store(true, std::memory_order_release);
            if (m_wakeEvent) SetEvent(m_wakeEvent);
        }
    }

    void MonitorEngine::WorkerLoop()
    {
        ULONGLONG nextMainTick = GetTickCount64();
        ULONGLONG hoverFollowupTick = 0;
        ULONGLONG hoverReleaseTick = 0;

        while (!m_stopRequested.load(std::memory_order_acquire))
        {
            if (m_refreshAdaptersRequested.exchange(false, std::memory_order_acq_rel))
            {
                std::lock_guard<std::mutex> lock(m_dataMutex);
                InitConnectionsLocked();
            }

            const ULONGLONG now = GetTickCount64();

            // Cancel or schedule auto-release of heavy hover-only PDH queries (GPU / Disk / CPU Freq)
            if (m_hoverJustLeft.exchange(false, std::memory_order_acq_rel))
            {
                if (!m_tooltipHovered.load(std::memory_order_acquire))
                {
                    hoverFollowupTick = 0;
                    if (m_hoverCountersPrimed)
                        hoverReleaseTick = now + FixedConfig::kHoverReleaseDelayMs;
                }
            }

            if (hoverReleaseTick != 0 && now >= hoverReleaseTick)
            {
                hoverReleaseTick = 0;
                if (!m_tooltipHovered.load(std::memory_order_acquire))
                {
                    m_cpuFreqPdh.Close();
                    m_gpuUsagePdh.Close();
                    m_diskIdlePdh.Close();
                    m_hoverCountersPrimed = false;
                }
            }

            // Handle immediate hover entry: prime lazy PDH counters once, then schedule a fast 250ms readout
            if (m_hoverJustEntered.exchange(false, std::memory_order_acq_rel))
            {
                if (m_tooltipHovered.load(std::memory_order_acquire))
                {
                    hoverReleaseTick = 0;
                    if (!m_hoverCountersPrimed)
                    {
                        SampleOnce(true, true);
                        m_hoverCountersPrimed = true;
                        hoverFollowupTick = now + FixedConfig::kHoverPrimeDelayMs;
                    }
                    else
                    {
                        // Counters still open within grace period; collect once to reset baseline, then read in 250ms
                        m_cpuFreqPdh.CollectOnly();
                        m_gpuUsagePdh.CollectOnly();
                        m_diskIdlePdh.CollectOnly();
                        hoverFollowupTick = now + FixedConfig::kHoverPrimeDelayMs;
                    }
                }
            }
            else if (hoverFollowupTick != 0 && now >= hoverFollowupTick)
            {
                hoverFollowupTick = 0;
                if (m_tooltipHovered.load(std::memory_order_acquire))
                {
                    // Update only hover metrics right away so Tooltip shows fresh values immediately
                    float freq = SampleCpuFreq();
                    int gpu = SampleGpuUsage();
                    int disk = SampleDiskUsage();

                    MonitorSnapshot snap;
                    {
                        std::lock_guard<std::mutex> lock(m_dataMutex);
                        m_snapshot.cpu_freq_ghz = freq;
                        m_snapshot.gpu_usage = gpu;
                        m_snapshot.disk_usage = disk;
                        snap = m_snapshot;
                    }
                    if (m_onUpdate)
                        m_onUpdate(snap);
                }
            }

            if (now >= nextMainTick)
            {
                const bool hovered = m_tooltipHovered.load(std::memory_order_acquire);
                SampleOnce(hovered, false);
                nextMainTick = GetTickCount64() + FixedConfig::kMonitorIntervalMs;
            }

            // Compute exact sleep duration until next scheduled event
            const ULONGLONG afterWork = GetTickCount64();
            DWORD waitMs = (nextMainTick > afterWork) ? static_cast<DWORD>(nextMainTick - afterWork) : 0;
            if (hoverFollowupTick != 0)
            {
                DWORD hoverWait = (hoverFollowupTick > afterWork) ? static_cast<DWORD>(hoverFollowupTick - afterWork) : 0;
                waitMs = std::min(waitMs, hoverWait);
            }
            if (waitMs > FixedConfig::kMonitorIntervalMs)
                waitMs = FixedConfig::kMonitorIntervalMs;

            WaitForSingleObject(m_wakeEvent, waitMs);
        }
    }

    void MonitorEngine::SampleOnce(bool includeHoverMetrics, bool primeOnlyHover)
    {
        if (primeOnlyHover)
        {
            m_cpuFreqPdh.EnsureInitialized();
            m_gpuUsagePdh.EnsureInitialized();
            m_diskIdlePdh.EnsureInitialized();
            return;
        }

        uint64_t upSpeed = 0, downSpeed = 0, upDelta = 0, downDelta = 0;
        {
            std::lock_guard<std::mutex> lock(m_dataMutex);
            SampleNetworkLocked(upSpeed, downSpeed, upDelta, downDelta);
        }

        const int cpuUsage = SampleCpuUsage();

        MEMORYSTATUSEX mem{};
        mem.dwLength = sizeof(mem);
        GlobalMemoryStatusEx(&mem);
        const int memUsage = static_cast<int>(mem.dwMemoryLoad);
        const uint64_t totalMemKB = mem.ullTotalPhys / 1024ULL;
        const uint64_t usedMemKB = (mem.ullTotalPhys - mem.ullAvailPhys) / 1024ULL;

        float cpuFreq = -1.0f;
        int gpuUsage = -1;
        int diskUsage = -1;
        if (includeHoverMetrics)
        {
            cpuFreq = SampleCpuFreq();
            gpuUsage = SampleGpuUsage();
            diskUsage = SampleDiskUsage();
        }

        MonitorSnapshot snap;
        {
            std::lock_guard<std::mutex> lock(m_dataMutex);

            const bool rolledOver = m_history.AddBytes(upDelta, downDelta);
            if (rolledOver)
            {
                m_lastSavedInit = false;
                if (m_history.SaveFull())
                {
                    m_history.BackupFile();
                }
            }

            // Periodic atomic full save every 30 seconds if >= 10 MB changed
            if (m_tickCount % FixedConfig::kHistorySaveIntervalSec == FixedConfig::kHistorySaveIntervalSec - 1)
            {
                const uint64_t currentKB = m_history.GetTodayTotalKBytes();
                if (!m_lastSavedInit)
                {
                    m_lastSavedTodayKB = currentKB;
                    m_lastSavedInit = true;
                }
                else if (currentKB >= m_lastSavedTodayKB && (currentKB - m_lastSavedTodayKB) >= FixedConfig::kHistorySaveThresholdKB)
                {
                    if (m_history.SaveFull())
                    {
                        m_lastSavedTodayKB = currentKB;
                    }
                }
            }

            m_snapshot.up_speed = upSpeed;
            m_snapshot.down_speed = downSpeed;
            m_snapshot.cpu_usage = cpuUsage;
            m_snapshot.memory_usage = memUsage;
            m_snapshot.used_memory_kb = usedMemKB;
            m_snapshot.total_memory_kb = totalMemKB;
            m_snapshot.today_up_bytes = m_history.GetTodayUpBytes();
            m_snapshot.today_down_bytes = m_history.GetTodayDownBytes();
            if (includeHoverMetrics)
            {
                m_snapshot.cpu_freq_ghz = cpuFreq;
                m_snapshot.gpu_usage = gpuUsage;
                m_snapshot.disk_usage = diskUsage;
            }
            snap = m_snapshot;
        }

        ++m_tickCount;
        if (m_onUpdate)
            m_onUpdate(snap);
    }

    void MonitorEngine::InitConnectionsLocked()
    {
        MibIfTable2Guard tableGuard;
        if (GetIfTable2(&tableGuard.ptr) != NO_ERROR || !tableGuard.ptr)
            return;
        const MIB_IF_TABLE2* table = tableGuard.ptr;
        m_lastInterfaceCount = table->NumEntries;

        // Collect active IP adapter LUIDs via GetAdaptersAddresses so only real network adapters
        // (Ethernet, Wi-Fi, VPN/TUN, etc.) are listed, excluding NDIS filter shims & loopback.
        std::unordered_set<uint64_t> activeAdapterLuids;
        ULONG bufLen = 16 * 1024;
        std::vector<BYTE> adapterBuf;
        DWORD adapterRtn = ERROR_BUFFER_OVERFLOW;
        for (int attempt = 0; attempt < 3 && adapterRtn == ERROR_BUFFER_OVERFLOW; ++attempt)
        {
            adapterBuf.resize(bufLen);
            adapterRtn = GetAdaptersAddresses(
                AF_UNSPEC,
                GAA_FLAG_SKIP_UNICAST | GAA_FLAG_SKIP_ANYCAST | GAA_FLAG_SKIP_MULTICAST | GAA_FLAG_SKIP_DNS_SERVER,
                nullptr,
                reinterpret_cast<PIP_ADAPTER_ADDRESSES>(adapterBuf.data()),
                &bufLen);
        }
        if (adapterRtn == ERROR_SUCCESS && !adapterBuf.empty())
        {
            for (PIP_ADAPTER_ADDRESSES cur = reinterpret_cast<PIP_ADAPTER_ADDRESSES>(adapterBuf.data());
                 cur != nullptr;
                 cur = cur->Next)
            {
                if (cur->IfType != IF_TYPE_SOFTWARE_LOOPBACK && cur->Luid.Value != 0)
                {
                    activeAdapterLuids.insert(cur->Luid.Value);
                }
            }
        }

        const uint64_t prevSelectedLuid = m_selectedLuid;
        m_adapters.clear();
        std::unordered_set<uint64_t> seenLuids;
        const bool hasAdapterFilter = !activeAdapterLuids.empty();
        for (ULONG i = 0; i < table->NumEntries; ++i)
        {
            const MIB_IF_ROW2& row = table->Table[i];
            if (row.InterfaceLuid.Value == 0)
                continue;
            if (row.InterfaceAndOperStatusFlags.FilterInterface != 0)
                continue;
            if (row.Type == IF_TYPE_SOFTWARE_LOOPBACK)
                continue;
            if (hasAdapterFilter)
            {
                if (!activeAdapterLuids.contains(row.InterfaceLuid.Value))
                    continue;
            }
            else if (row.OperStatus != IfOperStatusUp)
            {
                continue;
            }
            if (!seenLuids.insert(row.InterfaceLuid.Value).second)
                continue;

            NetworkAdapterItem item;
            item.luid = row.InterfaceLuid.Value;
            item.description = SafeWideDescription(row.Description);
            if (!item.description.empty())
            {
                m_adapters.push_back(std::move(item));
            }
        }

        if (m_adapters.empty())
        {
            m_selectedAdapter = 0;
            m_selectedLuid = 0;
            m_connectionChanged = true;
            return;
        }

        if (m_config.auto_select_adapter)
        {
            m_selectedAdapter = PickBestAdapterIndex(m_adapters, table);
            m_selectedLuid = m_adapters[m_selectedAdapter].luid;
            m_config.selected_adapter_name = m_adapters[m_selectedAdapter].description;
        }
        else
        {
            m_selectedAdapter = -1;
            if (prevSelectedLuid != 0)
            {
                for (size_t i = 0; i < m_adapters.size(); ++i)
                {
                    if (m_adapters[i].luid == prevSelectedLuid &&
                        (m_preferredAdapterName.empty() || m_adapters[i].description == m_preferredAdapterName))
                    {
                        m_selectedAdapter = static_cast<int>(i);
                        break;
                    }
                }
            }
            if (m_selectedAdapter < 0 && !m_preferredAdapterName.empty())
            {
                for (size_t i = 0; i < m_adapters.size(); ++i)
                {
                    if (m_adapters[i].description == m_preferredAdapterName)
                    {
                        m_selectedAdapter = static_cast<int>(i);
                        break;
                    }
                }
            }
            if (m_selectedAdapter < 0)
                m_selectedAdapter = 0;

            m_selectedLuid = m_adapters[m_selectedAdapter].luid;
            m_config.selected_adapter_name = m_adapters[m_selectedAdapter].description;
        }

        if (m_config.select_all_adapters || m_selectedLuid != prevSelectedLuid)
            m_connectionChanged = true;
    }

    void MonitorEngine::AutoSelectLocked()
    {
        m_selectedAdapter = 0;
        if (m_adapters.empty())
        {
            m_selectedLuid = 0;
            return;
        }

        MibIfTable2Guard tableGuard;
        if (GetIfTable2(&tableGuard.ptr) != NO_ERROR || !tableGuard.ptr)
            return;

        const uint64_t prevLuid = m_selectedLuid;
        m_selectedAdapter = PickBestAdapterIndex(m_adapters, tableGuard.ptr);
        m_selectedLuid = m_adapters[m_selectedAdapter].luid;
        m_config.selected_adapter_name = m_adapters[m_selectedAdapter].description;
        if (m_selectedLuid != prevLuid)
            m_connectionChanged = true;
    }

    void MonitorEngine::SampleNetworkLocked(uint64_t& outUpSpeed, uint64_t& outDownSpeed, uint64_t& outUpDelta, uint64_t& outDownDelta)
    {
        outUpSpeed = outDownSpeed = outUpDelta = outDownDelta = 0;
        if (m_adapters.empty())
            InitConnectionsLocked();
        if (m_adapters.empty())
            return;

        MibIfTable2Guard tableGuard;
        if (GetIfTable2(&tableGuard.ptr) != NO_ERROR || !tableGuard.ptr)
            return;
        const MIB_IF_TABLE2* table = tableGuard.ptr;

        uint64_t inBytes = 0;
        uint64_t outBytes = 0;
        bool selectedMissing = false;
        if (!m_config.select_all_adapters)
        {
            if (const MIB_IF_ROW2* row = FindRowByLuid(table, m_selectedLuid))
            {
                inBytes = row->InOctets;
                outBytes = row->OutOctets;
            }
            else
            {
                selectedMissing = true;
            }
        }
        else
        {
            for (const auto& adapter : m_adapters)
            {
                if (const MIB_IF_ROW2* row = FindRowByLuid(table, adapter.luid))
                {
                    inBytes += row->InOctets;
                    outBytes += row->OutOctets;
                }
            }
        }

        if (selectedMissing)
        {
            InitConnectionsLocked();
            return;
        }

        if ((inBytes == 0 && outBytes == 0) || (m_lastInBytes == 0 && m_lastOutBytes == 0) ||
            m_connectionChanged || m_lastInBytes > inBytes || m_lastOutBytes > outBytes)
        {
            outDownDelta = 0;
            outUpDelta = 0;
        }
        else
        {
            outDownDelta = inBytes - m_lastInBytes;
            outUpDelta = outBytes - m_lastOutBytes;
        }

        const ULONGLONG nowTick = GetTickCount64();
        ULONGLONG elapsedMs = FixedConfig::kMonitorIntervalMs;
        if (m_lastNetTickMs != 0 && nowTick > m_lastNetTickMs)
            elapsedMs = nowTick - m_lastNetTickMs;
        m_lastNetTickMs = nowTick;

        outDownSpeed = (elapsedMs > 0) ? (outDownDelta * 1000ULL / elapsedMs) : 0;
        outUpSpeed = (elapsedMs > 0) ? (outUpDelta * 1000ULL / elapsedMs) : 0;

        m_connectionChanged = false;
        m_lastInBytes = inBytes;
        m_lastOutBytes = outBytes;

        // Auto re-select if 30 consecutive seconds of zero traffic
        if (m_config.auto_select_adapter && !m_config.select_all_adapters)
        {
            if (outDownDelta == 0 && outUpDelta == 0)
                ++m_zeroSpeedCount;
            else
                m_zeroSpeedCount = 0;

            if (m_zeroSpeedCount >= 30)
            {
                const uint64_t prevLuid = m_selectedLuid;
                m_selectedAdapter = PickBestAdapterIndex(m_adapters, table);
                m_selectedLuid = m_adapters[m_selectedAdapter].luid;
                m_config.selected_adapter_name = m_adapters[m_selectedAdapter].description;
                if (m_selectedLuid != prevLuid)
                    m_connectionChanged = true;
                m_zeroSpeedCount = 0;
            }
        }

        // Periodically detect adapter topology changes (every 3s)
        if (m_tickCount % 3 == 2)
        {
            if (m_lastInterfaceCount != static_cast<ULONG>(-1) && table->NumEntries != m_lastInterfaceCount)
            {
                InitConnectionsLocked();
                return;
            }
            m_lastInterfaceCount = table->NumEntries;
        }
    }

    int MonitorEngine::SampleCpuUsage()
    {
        return SampleCpuUsageBySystemTimes();
    }

    int MonitorEngine::SampleCpuUsageBySystemTimes()
    {
        FILETIME idle{}, kernel{}, user{};
        if (!GetSystemTimes(&idle, &kernel, &user))
            return 0;

        const int64_t dIdle = DiffFileTime(m_prevIdleTime, idle);
        const int64_t dKernel = DiffFileTime(m_prevKernelTime, kernel);
        const int64_t dUser = DiffFileTime(m_prevUserTime, user);
        m_prevIdleTime = idle;
        m_prevKernelTime = kernel;
        m_prevUserTime = user;

        const int64_t total = dKernel + dUser;
        if (total <= 0)
            return 0;
        int pct = static_cast<int>(std::abs((total - dIdle) * 100 / total));
        return std::clamp(pct, 0, 100);
    }

    float MonitorEngine::SampleCpuFreq()
    {
        double perfPct = 0.0;
        if (m_maxCpuFreqGhz > 0.0f && m_cpuFreqPdh.QueryValue(perfPct))
        {
            return static_cast<float>(perfPct / 100.0) * m_maxCpuFreqGhz;
        }
        return -1.0f;
    }

    int MonitorEngine::SampleGpuUsage()
    {
        std::vector<PdhCounterValueItem> items;
        if (!m_gpuUsagePdh.QueryValues(items))
            return -1;

        std::map<std::wstring, double> engineTotals;
        for (const auto& item : items)
        {
            std::wstring key = item.name;
            size_t pos = key.rfind(L'_');
            if (pos != std::wstring::npos)
                key = key.substr(pos + 1);
            engineTotals[key] += item.value;
        }

        double maxVal = 0.0;
        for (const auto& kv : engineTotals)
            maxVal = std::max(maxVal, kv.second);

        return std::clamp(static_cast<int>(maxVal + 0.5), 0, 100);
    }

    int MonitorEngine::SampleDiskUsage()
    {
        double idleTime = 0.0;
        if (!m_diskIdlePdh.QueryValue(idleTime))
            return -1;

        // Multi-queue NVMe/RAID disks can report idle > 100%
        idleTime = std::clamp(idleTime, 0.0, 100.0);
        return std::clamp(static_cast<int>((100.0 - idleTime) + 0.5), 0, 100);
    }
}

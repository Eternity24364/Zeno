#pragma once

#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif

#include <Windows.h>
#include <iphlpapi.h>
#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "config.hpp"
#include "history_traffic_store.hpp"
#include "pdh_query.hpp"

namespace tm_lite
{
    struct NetworkAdapterItem
    {
        int if_index{ -1 };
        std::string description;
        std::string if_table_descr;
    };

    struct MonitorSnapshot
    {
        uint64_t up_speed{};          // bytes/sec
        uint64_t down_speed{};        // bytes/sec
        int cpu_usage{ -1 };          // 0..100
        int memory_usage{ -1 };       // 0..100
        uint64_t used_memory_kb{};    // KB
        uint64_t total_memory_kb{};   // KB
        uint64_t today_up_bytes{};
        uint64_t today_down_bytes{};

        // Lazy hover-only Tooltip metrics (-1 = unavailable/not yet sampled)
        float cpu_freq_ghz{ -1.0f };
        int gpu_usage{ -1 };
        int disk_usage{ -1 };
    };

    // Background performance & network sampler.
    // - Uses WaitForSingleObject on a wake event (zero 10ms busy-sleep waste).
    // - Always samples Net + CPU + Memory every 1s.
    // - Lazily samples heavy Tooltip-only PDH counters (GPU, Disk _Total, CPU Freq)
    //   ONLY while the user is hovering the taskbar widget!
    class MonitorEngine
    {
    public:
        using UpdateCallback = std::function<void(const MonitorSnapshot&)>;

        explicit MonitorEngine(RuntimeConfig& config);
        ~MonitorEngine();

        MonitorEngine(const MonitorEngine&) = delete;
        MonitorEngine& operator=(const MonitorEngine&) = delete;

        void Start(UpdateCallback onUpdate);
        void Stop();

        // Thread-safe accessors
        MonitorSnapshot GetSnapshot() const;
        RuntimeConfig GetConfigSnapshot() const;
        std::vector<NetworkAdapterItem> GetAdapters() const;
        int GetSelectedAdapterIndex() const;
        std::vector<HistoryTrafficRecord> GetHistoryRecords() const;

        // Thread-safe config actions
        void ReloadConfig();
        void SetDoubleClickExe(const std::wstring& exePath);
        void SaveConfig() const;

        // Adapter selection actions (thread-safe, triggers immediate update)
        void SelectAutoAdapter();
        void SelectAllAdapters();
        void SelectAdapterByIndex(int index);
        void RequestRefreshAdapters();

        // Hover state controls lazy GPU / Disk / CPU-Freq PDH sampling
        void SetTooltipHovered(bool hovered);

        // Saves history immediately (e.g. on WM_QUERYENDSESSION or clean exit)
        void FlushHistoryAndBackup();

    private:
        void WorkerLoop();
        void SampleOnce(bool includeHoverMetrics, bool primeOnlyHover);
        void InitConnectionsLocked();
        void AutoSelectLocked();
        void SampleNetworkLocked(uint64_t& outUpSpeed, uint64_t& outDownSpeed, uint64_t& outUpDelta, uint64_t& outDownDelta);
        int SampleCpuUsage();
        int SampleCpuUsageBySystemTimes();
        float SampleCpuFreq();
        int SampleGpuUsage();
        int SampleDiskUsage();

        static int FindInIfTable(const std::string& descr, const MIB_IFTABLE* table);
        static int FindInIfTableFuzzy(const std::string& descr, const MIB_IFTABLE* table);
        static double StringSimilarity(const std::string& a, const std::string& b);

        RuntimeConfig& m_config;
        HistoryTrafficStore m_history;
        UpdateCallback m_onUpdate;

        mutable std::mutex m_dataMutex;
        MonitorSnapshot m_snapshot{};
        std::vector<NetworkAdapterItem> m_adapters;
        int m_selectedAdapter{ 0 };
        std::string m_preferredAdapterName;

        // Network state (worker thread only under m_dataMutex when modifying adapter list)
        std::vector<BYTE> m_ifTableBuf;
        uint64_t m_lastInBytes{};
        uint64_t m_lastOutBytes{};
        ULONGLONG m_lastNetTickMs{};
        bool m_connectionChanged{ true };
        int m_zeroSpeedCount{};
        DWORD m_lastInterfaceCount{ static_cast<DWORD>(-1) };
        int m_tickCount{};
        uint64_t m_lastSavedTodayKB{};
        bool m_lastSavedInit{ false };

        // CPU fallback timing
        FILETIME m_prevIdleTime{};
        FILETIME m_prevKernelTime{};
        FILETIME m_prevUserTime{};

        // PDH queries
        PdhQuery m_cpuFreqPdh;
        PdhQuery m_gpuUsagePdh;
        PdhQuery m_diskIdlePdh;
        float m_maxCpuFreqGhz{ 0.0f };
        bool m_hoverCountersPrimed{ false };

        // Worker thread & synchronization
        HANDLE m_wakeEvent{ nullptr };
        std::atomic<bool> m_stopRequested{ false };
        std::atomic<bool> m_refreshAdaptersRequested{ false };
        std::atomic<bool> m_tooltipHovered{ false };
        std::atomic<bool> m_hoverJustEntered{ false };
        std::atomic<bool> m_hoverJustLeft{ false };
        std::thread m_worker;
    };
}

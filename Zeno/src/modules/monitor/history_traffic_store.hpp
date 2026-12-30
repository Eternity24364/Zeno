#pragma once

#include <cstdint>
#include <list>
#include <string>
#include <vector>

namespace tm_lite
{
    struct HistoryDate
    {
        int year{};
        int month{};
        int day{};

        int DayOfWeek() const; // 0 = Sunday .. 6 = Saturday
        int WeekOfYear() const;

        static bool Greater(const HistoryDate& a, const HistoryDate& b) noexcept;
        static bool Equal(const HistoryDate& a, const HistoryDate& b) noexcept;
    };

    struct HistoryTrafficRecord : public HistoryDate
    {
        uint64_t up_kBytes{};
        uint64_t down_kBytes{};
        bool mixed{ false }; // legacy format: total stored in down_kBytes only

        uint64_t TotalKBytes() const noexcept { return up_kBytes + down_kBytes; }
    };

    // Pure C++ STL persistence 100% compatible with TrafficMonitor's history_traffic.dat & .bak
    class HistoryTrafficStore
    {
    public:
        explicit HistoryTrafficStore(std::wstring filePath);

        // Loads history_traffic.dat and automatically recovers from .bak if needed.
        void LoadWithBackupRecovery();

        // Incremental save: updates line 1 (lines count) and line 2 (today) only.
        void SaveTodayOnly() const;

        // Full rewrite of all records.
        void SaveFull() const;

        // Copies history_traffic.dat -> history_traffic.dat.bak.
        void BackupFile() const;

        // Updates today's traffic with newly transferred bytes; handles midnight rollover automatically.
        // Returns true if the calendar day rolled over.
        bool AddBytes(uint64_t upBytesDelta, uint64_t downBytesDelta);

        uint64_t GetTodayUpBytes() const noexcept { return m_todayUpBytes; }
        uint64_t GetTodayDownBytes() const noexcept { return m_todayDownBytes; }
        uint64_t GetTodayTotalKBytes() const noexcept { return m_today.TotalKBytes(); }
        size_t Size() const noexcept { return m_size; }

        // Returns a snapshot vector of all records (today first, then descending by date).
        std::vector<HistoryTrafficRecord> GetAllRecords() const;

    private:
        void LoadFromFile(const std::wstring& path);
        static size_t ReadDeclaredLineCount(const std::wstring& path);
        void MergeFrom(const HistoryTrafficStore& other, bool preferLargerForToday);
        void Normalize();
        bool IsTodayCurrent() const;
        static HistoryTrafficRecord MakeTodayEmpty();
        static void WriteRecord(std::ofstream& file, const HistoryTrafficRecord& rec);

        std::wstring m_filePath;
        HistoryTrafficRecord m_today{};
        std::list<HistoryTrafficRecord> m_history;
        uint64_t m_todayUpBytes{};
        uint64_t m_todayDownBytes{};
        size_t m_size{ 1 };
    };
}

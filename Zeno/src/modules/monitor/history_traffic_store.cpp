#include "history_traffic_store.hpp"

#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif

#include <Windows.h>
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <fstream>

namespace tm_lite
{
    namespace
    {
        bool IsLeapYear(int y) noexcept
        {
            return (y % 4 == 0 && y % 100 != 0) || (y % 400 == 0);
        }

        int DaysInMonth(int y, int m) noexcept
        {
            static constexpr int kDays[] = { 0, 31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31 };
            if (m < 1 || m > 12)
                return 30;
            if (m == 2 && IsLeapYear(y))
                return 29;
            return kDays[m];
        }

        bool FileExists(const std::wstring& path) noexcept
        {
            DWORD attr = GetFileAttributesW(path.c_str());
            return attr != INVALID_FILE_ATTRIBUTES && (attr & FILE_ATTRIBUTE_DIRECTORY) == 0;
        }

        bool WriteFileAtomic(const std::wstring& targetPath, const std::string& content)
        {
            if (targetPath.empty())
                return false;

            const std::wstring tempPath = targetPath + L".tmp";
            HANDLE hFile = CreateFileW(
                tempPath.c_str(),
                GENERIC_WRITE,
                0,
                nullptr,
                CREATE_ALWAYS,
                FILE_ATTRIBUTE_NORMAL,
                nullptr);
            if (hFile == INVALID_HANDLE_VALUE)
                return false;

            bool writeOk = true;
            const char* ptr = content.data();
            size_t remaining = content.size();
            while (remaining > 0)
            {
                const DWORD chunk = static_cast<DWORD>(std::min<size_t>(remaining, 1u << 20));
                DWORD written = 0;
                if (!WriteFile(hFile, ptr, chunk, &written, nullptr) || written == 0)
                {
                    writeOk = false;
                    break;
                }
                ptr += written;
                remaining -= written;
            }

            if (writeOk && !FlushFileBuffers(hFile))
                writeOk = false;

            CloseHandle(hFile);

            if (!writeOk)
            {
                DeleteFileW(tempPath.c_str());
                return false;
            }

            if (!MoveFileExW(
                    tempPath.c_str(),
                    targetPath.c_str(),
                    MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH))
            {
                DeleteFileW(tempPath.c_str());
                return false;
            }
            return true;
        }
    }

    int HistoryDate::DayOfWeek() const
    {
        // Sakamoto's algorithm: 0 = Sunday .. 6 = Saturday
        static constexpr int t[] = { 0, 3, 2, 5, 0, 3, 5, 1, 4, 6, 2, 4 };
        int y = year;
        if (month < 3)
            y -= 1;
        return (y + y / 4 - y / 100 + y / 400 + t[month - 1] + day) % 7;
    }

    int HistoryDate::WeekOfYear() const
    {
        int dayOfYear = day;
        for (int m = 1; m < month; ++m)
            dayOfYear += DaysInMonth(year, m);

        HistoryDate jan1{ year, 1, 1 };
        int jan1Dow = jan1.DayOfWeek(); // 0 = Sunday
        return (dayOfYear + jan1Dow - 1) / 7 + 1;
    }

    bool HistoryDate::Greater(const HistoryDate& a, const HistoryDate& b) noexcept
    {
        if (a.year != b.year) return a.year > b.year;
        if (a.month != b.month) return a.month > b.month;
        return a.day > b.day;
    }

    bool HistoryDate::Equal(const HistoryDate& a, const HistoryDate& b) noexcept
    {
        return a.year == b.year && a.month == b.month && a.day == b.day;
    }

    HistoryTrafficStore::HistoryTrafficStore(std::wstring filePath)
        : m_filePath(std::move(filePath))
    {
        m_today = MakeTodayEmpty();
    }

    HistoryTrafficRecord HistoryTrafficStore::MakeTodayEmpty()
    {
        SYSTEMTIME st{};
        GetLocalTime(&st);
        HistoryTrafficRecord rec{};
        rec.year = st.wYear;
        rec.month = st.wMonth;
        rec.day = st.wDay;
        rec.up_kBytes = 0;
        rec.down_kBytes = 0;
        rec.mixed = false;
        return rec;
    }

    bool HistoryTrafficStore::IsTodayCurrent() const
    {
        SYSTEMTIME st{};
        GetLocalTime(&st);
        return m_today.year == st.wYear && m_today.month == st.wMonth && m_today.day == st.wDay;
    }

    void HistoryTrafficStore::AppendRecord(std::string& out, const HistoryTrafficRecord& rec)
    {
        char buf[64]{};
        int len = 0;
        if (rec.mixed)
        {
            len = sprintf_s(buf, "%.4d/%.2d/%.2d %llu\r\n", rec.year, rec.month, rec.day,
                static_cast<unsigned long long>(rec.down_kBytes));
        }
        else
        {
            len = sprintf_s(buf, "%.4d/%.2d/%.2d %llu/%llu\r\n", rec.year, rec.month, rec.day,
                static_cast<unsigned long long>(rec.up_kBytes),
                static_cast<unsigned long long>(rec.down_kBytes));
        }
        if (len > 0)
            out.append(buf, static_cast<size_t>(len));
    }

    size_t HistoryTrafficStore::ReadDeclaredLineCount(const std::wstring& path)
    {
        if (!FileExists(path))
            return 0;

        std::ifstream file(path);
        std::string firstLine;
        if (!std::getline(file, firstLine))
            return 0;

        size_t pos = firstLine.find("lines:");
        if (pos == std::string::npos)
            return 0;

        size_t q1 = firstLine.find('"', pos + 6);
        if (q1 == std::string::npos)
            return 0;
        size_t q2 = firstLine.find('"', q1 + 1);
        if (q2 == std::string::npos || q2 <= q1 + 1)
            return 0;

        return static_cast<size_t>(std::strtoull(firstLine.substr(q1 + 1, q2 - q1 - 1).c_str(), nullptr, 10));
    }

    void HistoryTrafficStore::LoadFromFile(const std::wstring& path)
    {
        m_today = HistoryTrafficRecord{};
        m_history.clear();

        if (FileExists(path))
        {
            std::ifstream file(path);
            std::string line;
            bool isFirstDataLine = true;

            // Line 1: header "lines: ..."
            if (std::getline(file, line))
            {
                while (std::getline(file, line))
                {
                    if (!line.empty() && line.back() == '\r')
                        line.pop_back();
                    if (line.size() < 12)
                        continue;

                    HistoryTrafficRecord rec{};
                    rec.year = std::atoi(line.substr(0, 4).c_str());
                    if (rec.year < 1900 || rec.year > 3000)
                        continue;
                    rec.month = std::atoi(line.substr(5, 2).c_str());
                    if (rec.month < 1 || rec.month > 12)
                        continue;
                    rec.day = std::atoi(line.substr(8, 2).c_str());
                    if (rec.day < 1 || rec.day > 31)
                        continue;

                    size_t sep = line.find('/', 11);
                    rec.mixed = (sep == std::string::npos);
                    if (rec.mixed)
                    {
                        rec.down_kBytes = std::strtoull(line.substr(11).c_str(), nullptr, 10);
                        rec.up_kBytes = 0;
                    }
                    else
                    {
                        rec.up_kBytes = std::strtoull(line.substr(11, sep - 11).c_str(), nullptr, 10);
                        rec.down_kBytes = std::strtoull(line.substr(sep + 1).c_str(), nullptr, 10);
                    }

                    if (rec.TotalKBytes() > 0)
                    {
                        if (isFirstDataLine)
                        {
                            m_today = rec;
                            isFirstDataLine = false;
                        }
                        else
                        {
                            m_history.push_back(rec);
                        }
                    }
                }
            }
        }

        Normalize();
    }

    void HistoryTrafficStore::LoadWithBackupRecovery()
    {
        LoadFromFile(m_filePath);

        const std::wstring backupPath = m_filePath + L".bak";
        const size_t backupDeclared = ReadDeclaredLineCount(backupPath);
        if (backupDeclared > m_size)
        {
            HistoryTrafficStore backup(backupPath);
            backup.LoadFromFile(backupPath);
            if (backup.Size() > m_size)
            {
                MergeFrom(backup, true);
            }
        }
    }

    void HistoryTrafficStore::MergeFrom(const HistoryTrafficStore& other, bool preferLargerForToday)
    {
        const HistoryTrafficRecord todayRef = MakeTodayEmpty();

        if (HistoryDate::Equal(m_today, other.m_today))
        {
            if (preferLargerForToday)
            {
                m_today.up_kBytes = std::max(m_today.up_kBytes, other.m_today.up_kBytes);
                m_today.down_kBytes = std::max(m_today.down_kBytes, other.m_today.down_kBytes);
            }
            else
            {
                m_today.up_kBytes += other.m_today.up_kBytes;
                m_today.down_kBytes += other.m_today.down_kBytes;
            }
        }

        for (const auto& rec : other.m_history)
        {
            if (HistoryDate::Greater(rec, todayRef))
                continue;

            if (preferLargerForToday)
            {
                auto it = std::find_if(m_history.begin(), m_history.end(),
                    [&rec](const HistoryTrafficRecord& existing) {
                        return HistoryDate::Equal(existing, rec);
                    });
                if (it != m_history.end())
                    continue;
            }
            m_history.push_back(rec);
        }

        Normalize();
    }

    void HistoryTrafficStore::Normalize()
    {
        const HistoryTrafficRecord todayRef = MakeTodayEmpty();

        if (m_history.size() >= 2)
        {
            m_history.sort(HistoryDate::Greater);
            for (auto it = m_history.begin(); it != m_history.end(); )
            {
                auto next = std::next(it);
                if (next != m_history.end() && HistoryDate::Equal(*it, *next))
                {
                    it->up_kBytes += next->up_kBytes;
                    it->down_kBytes += next->down_kBytes;
                    it->mixed = it->mixed && next->mixed;
                    m_history.erase(next);
                }
                else
                {
                    ++it;
                }
            }
        }

        // Remove future-dated entries (system clock adjustment)
        for (auto it = m_history.begin(); it != m_history.end(); )
        {
            if (HistoryDate::Greater(*it, todayRef))
                it = m_history.erase(it);
            else
                ++it;
        }

        if (HistoryDate::Greater(m_today, todayRef))
        {
            m_today = todayRef;
        }

        auto todayInHistory = std::find_if(m_history.begin(), m_history.end(),
            [&todayRef](const HistoryTrafficRecord& rec) {
                return HistoryDate::Equal(rec, todayRef);
            });

        if (todayInHistory != m_history.end())
        {
            if (HistoryDate::Equal(m_today, todayRef))
            {
                m_today.up_kBytes += todayInHistory->up_kBytes;
                m_today.down_kBytes += todayInHistory->down_kBytes;
            }
            else
            {
                m_today = *todayInHistory;
            }
            m_history.erase(todayInHistory);
        }
        else if (!HistoryDate::Equal(m_today, todayRef))
        {
            if (m_today.TotalKBytes() > 0 && m_today.year > 0)
            {
                m_history.push_front(m_today);
                if (m_history.size() >= 2)
                    m_history.sort(HistoryDate::Greater);
            }
            m_today = todayRef;
        }

        m_today.mixed = false;
        m_todayUpBytes = m_today.up_kBytes * 1024ULL;
        m_todayDownBytes = m_today.down_kBytes * 1024ULL;
        m_size = 1 + m_history.size();
    }

    bool HistoryTrafficStore::AddBytes(uint64_t upBytesDelta, uint64_t downBytesDelta)
    {
        bool dateRolledOver = false;
        if (!IsTodayCurrent())
        {
            if (m_today.TotalKBytes() > 0 && m_today.year > 0)
            {
                m_history.push_front(m_today);
                if (m_history.size() >= 2)
                    m_history.sort(HistoryDate::Greater);
            }
            m_today = MakeTodayEmpty();
            m_todayUpBytes = 0;
            m_todayDownBytes = 0;
            m_size = 1 + m_history.size();
            dateRolledOver = true;
        }

        m_todayUpBytes += upBytesDelta;
        m_todayDownBytes += downBytesDelta;
        m_today.up_kBytes = m_todayUpBytes / 1024ULL;
        m_today.down_kBytes = m_todayDownBytes / 1024ULL;
        return dateRolledOver;
    }

    bool HistoryTrafficStore::SaveFull() const
    {
        const size_t totalSize = 1 + m_history.size();
        std::string content;
        content.reserve(32 + totalSize * 32);
        content += "lines: \"";
        content += std::to_string(totalSize);
        content += "\"\r\n";
        AppendRecord(content, m_today);
        for (const auto& rec : m_history)
        {
            AppendRecord(content, rec);
        }
        return WriteFileAtomic(m_filePath, content);
    }

    void HistoryTrafficStore::BackupFile() const
    {
        if (!FileExists(m_filePath))
            return;
        const std::wstring backupPath = m_filePath + L".bak";
        const std::wstring tempBackupPath = backupPath + L".tmp";
        if (CopyFileW(m_filePath.c_str(), tempBackupPath.c_str(), FALSE))
        {
            if (!MoveFileExW(
                    tempBackupPath.c_str(),
                    backupPath.c_str(),
                    MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH))
            {
                DeleteFileW(tempBackupPath.c_str());
            }
        }
    }

    std::vector<HistoryTrafficRecord> HistoryTrafficStore::GetAllRecords() const
    {
        std::vector<HistoryTrafficRecord> out;
        out.reserve(1 + m_history.size());
        out.push_back(m_today);
        out.insert(out.end(), m_history.begin(), m_history.end());
        return out;
    }
}

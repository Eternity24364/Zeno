#pragma once

#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif

#include <Windows.h>
#include <string>
#include "shared/app_paths.hpp"
#include "shared/theme_dpi.hpp"

namespace tm_lite
{
    // =========================================================================
    // Compile-time fixed appearance & behavior constants
    // Matches the user's exact taskbar layout and preferences.
    // =========================================================================
    namespace FixedConfig
    {
        inline constexpr wchar_t kAppName[] = L"Zeno";
        inline constexpr wchar_t kFontFamily[] = L"Consolas";
        inline constexpr float kFontSizePt = 9.0f;

        // Taskbar widget layout (96-DPI base pixels)
        inline constexpr int kWidgetHeight = 32;
        inline constexpr int kItemSpace = 10;       // horizontal gap & padding
        inline constexpr int kVerticalMargin = 1;   // gap between top and bottom rows
        inline constexpr int kNetSpeedDigits = 4;   // fixed 4-digit sample width ("8888.M/s ")

        // Labels (exact match to screenshot)
        inline constexpr wchar_t kLabelUp[] = L"\u2191: ";
        inline constexpr wchar_t kLabelDown[] = L"\u2193: ";
        inline constexpr wchar_t kLabelCpu[] = L"CPU: ";
        inline constexpr wchar_t kLabelRam[] = L"RAM: ";

        // Timing
        inline constexpr DWORD kMonitorIntervalMs = 1000;
        inline constexpr DWORD kHoverPrimeDelayMs = 250;
        inline constexpr DWORD kHoverReleaseDelayMs = 5000; // release GPU/Disk/Freq PDH 5s after mouse leaves
        inline constexpr DWORD kPosCheckIntervalMs = 250;
        inline constexpr int kHistorySaveIntervalSec = 30;
        inline constexpr unsigned long long kHistorySaveThresholdKB = 10240; // 10 MB

        // Win11 fallback right margin when TrayNotifyWnd rect is unavailable
        inline constexpr int kWin11FallbackRightSpace = 280;
    }

    // =========================================================================
    // Minimal persisted config (portable: stored next to executable)
    // Only user-editable setting is double_click_exe (plus optional NIC choice).
    // =========================================================================
    struct RuntimeConfig
    {
        std::wstring double_click_exe;
        bool auto_select_adapter{ true };
        bool select_all_adapters{ false };
        std::string selected_adapter_name;

        static std::wstring GetExecutableDir();
        static std::wstring GetDefaultDoubleClickExe();
        static std::wstring GetConfigFilePath();
        static std::wstring GetHistoryFilePath();

        void Load();
        void Save() const;
    };

    inline int ScaleDpi(int px, UINT dpi) noexcept
    {
        return zeno::shared::ScaleDpi(px, dpi);
    }

    inline bool IsSystemLightTaskbarTheme() noexcept
    {
        return zeno::shared::IsSystemTaskbarLight();
    }

    inline bool IsWin11TaskbarCenterAligned() noexcept
    {
        HKEY hKey = nullptr;
        if (RegOpenKeyExW(
                HKEY_CURRENT_USER,
                L"Software\\Microsoft\\Windows\\CurrentVersion\\Explorer\\Advanced",
                0,
                KEY_READ,
                &hKey) != ERROR_SUCCESS)
        {
            return true;
        }
        DWORD value = 1;
        DWORD size = sizeof(value);
        RegQueryValueExW(hKey, L"TaskbarAl", nullptr, nullptr, reinterpret_cast<LPBYTE>(&value), &size);
        RegCloseKey(hKey);
        return value != 0;
    }

    inline std::wstring Utf8OrAnsiToWide(const std::string& str, UINT codePage = CP_ACP)
    {
        if (str.empty())
            return {};
        int len = MultiByteToWideChar(codePage, 0, str.data(), static_cast<int>(str.size()), nullptr, 0);
        if (len <= 0)
            return {};
        std::wstring out(static_cast<size_t>(len), L'\0');
        MultiByteToWideChar(codePage, 0, str.data(), static_cast<int>(str.size()), out.data(), len);
        return out;
    }

    inline std::string WideToAnsi(const std::wstring& str, UINT codePage = CP_ACP)
    {
        if (str.empty())
            return {};
        int len = WideCharToMultiByte(codePage, 0, str.data(), static_cast<int>(str.size()), nullptr, 0, nullptr, nullptr);
        if (len <= 0)
            return {};
        std::string out(static_cast<size_t>(len), '\0');
        WideCharToMultiByte(codePage, 0, str.data(), static_cast<int>(str.size()), out.data(), len, nullptr, nullptr);
        return out;
    }

    inline std::wstring RuntimeConfig::GetExecutableDir()
    {
        std::wstring dir = zeno::shared::AppPaths::GetMonitorDataDir().wstring();
        if (!dir.empty() && dir.back() != L'\\' && dir.back() != L'/')
            dir.push_back(L'\\');
        return dir;
    }

    inline std::wstring RuntimeConfig::GetDefaultDoubleClickExe()
    {
        wchar_t sysDir[MAX_PATH]{};
        UINT len = GetSystemDirectoryW(sysDir, MAX_PATH);
        if (len > 0 && len < MAX_PATH)
            return std::wstring(sysDir, len) + L"\\Taskmgr.exe";
        return L"Taskmgr.exe";
    }

    inline std::wstring RuntimeConfig::GetConfigFilePath()
    {
        return GetExecutableDir() + L"TrafficMonitorLite.ini";
    }

    inline std::wstring RuntimeConfig::GetHistoryFilePath()
    {
        return GetExecutableDir() + L"history_traffic.dat";
    }

    inline void RuntimeConfig::Load()
    {
        const std::wstring iniPath = GetConfigFilePath();
        const std::wstring defaultExe = GetDefaultDoubleClickExe();

        wchar_t buf[1024]{};
        GetPrivateProfileStringW(L"app", L"double_click_exe", defaultExe.c_str(), buf, static_cast<DWORD>(std::size(buf)), iniPath.c_str());
        double_click_exe = buf;
        if (double_click_exe.empty())
            double_click_exe = defaultExe;

        auto_select_adapter = GetPrivateProfileIntW(L"connection", L"auto_select", 1, iniPath.c_str()) != 0;
        select_all_adapters = GetPrivateProfileIntW(L"connection", L"select_all", 0, iniPath.c_str()) != 0;

        wchar_t nicBuf[512]{};
        GetPrivateProfileStringW(L"connection", L"connection_name", L"", nicBuf, static_cast<DWORD>(std::size(nicBuf)), iniPath.c_str());
        selected_adapter_name = WideToAnsi(nicBuf);
    }

    inline void RuntimeConfig::Save() const
    {
        const std::wstring iniPath = GetConfigFilePath();
        WritePrivateProfileStringW(L"app", L"double_click_exe", double_click_exe.c_str(), iniPath.c_str());
        WritePrivateProfileStringW(L"connection", L"auto_select", auto_select_adapter ? L"1" : L"0", iniPath.c_str());
        WritePrivateProfileStringW(L"connection", L"select_all", select_all_adapters ? L"1" : L"0", iniPath.c_str());
        WritePrivateProfileStringW(L"connection", L"connection_name", Utf8OrAnsiToWide(selected_adapter_name).c_str(), iniPath.c_str());
    }
}

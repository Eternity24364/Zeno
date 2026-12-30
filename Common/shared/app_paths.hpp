#pragma once

#include "../arch.h"
#include <ShlObj.h>
#include <filesystem>
#include <mutex>
#include <optional>
#include <string>

namespace zeno::shared
{
	class AppPaths
	{
	public:
		static void SetPackagedStorageFolder(const std::optional<std::filesystem::path>& folder)
		{
			std::scoped_lock lock(Mutex());
			PackagedStorageRef() = folder;
		}

		static bool IsPackaged()
		{
			std::scoped_lock lock(Mutex());
			return PackagedStorageRef().has_value();
		}

		static std::optional<std::filesystem::path> GetPackagedStorageFolder()
		{
			std::scoped_lock lock(Mutex());
			return PackagedStorageRef();
		}

		static std::wstring GetExecutablePath()
		{
			std::wstring path(32768, L'\0');
			const DWORD len = GetModuleFileNameW(nullptr, path.data(), static_cast<DWORD>(path.size()));
			if (len == 0 || len >= path.size())
				return {};
			path.resize(len);
			return path;
		}

		static std::filesystem::path GetExecutableDir()
		{
			const std::wstring exe = GetExecutablePath();
			if (exe.empty())
				return std::filesystem::current_path();
			return std::filesystem::path(exe).parent_path();
		}

		// TrafficMonitor data (history_traffic.dat, .bak, TrafficMonitorLite.ini):
		// Portable -> next to Zeno.exe (100% compatible with existing TrafficMonitorLite data).
		// MSIX -> LocalState inside package folder (because WindowsApps is read-only).
		static std::filesystem::path GetMonitorDataDir()
		{
			if (auto pkg = GetPackagedStorageFolder())
			{
				auto dir = *pkg / L"LocalState";
				std::error_code ec;
				std::filesystem::create_directories(dir, ec);
				return dir;
			}
			return GetExecutableDir();
		}

		// TaskbarLyrics data (settings.json, manual_lyrics/, covers/):
		// Preserves %APPDATA%\TaskbarLyricsLite for zero-friction continuity.
		static std::filesystem::path GetLyricsDataDir()
		{
			wchar_t* appData = nullptr;
			std::filesystem::path dir;
			if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_RoamingAppData, 0, nullptr, &appData)) && appData)
			{
				dir = std::filesystem::path(appData) / L"TaskbarLyricsLite";
				CoTaskMemFree(appData);
			}
			else
			{
				dir = GetExecutableDir() / L"TaskbarLyricsLiteData";
			}
			std::error_code ec;
			std::filesystem::create_directories(dir, ec);
			return dir;
		}

		// Lightweight unified log file:
		// Portable -> <exe_dir>\logs\zeno.log
		// MSIX     -> <storageFolder>\TempState\zeno.log
		static std::filesystem::path GetLogFilePath()
		{
			if (auto pkg = GetPackagedStorageFolder())
			{
				return *pkg / L"TempState" / L"zeno.log";
			}
			return GetExecutableDir() / L"logs" / L"zeno.log";
		}

	private:
		static std::mutex& Mutex() noexcept
		{
			static std::mutex m;
			return m;
		}

		static std::optional<std::filesystem::path>& PackagedStorageRef() noexcept
		{
			static std::optional<std::filesystem::path> folder;
			return folder;
		}
	};
}

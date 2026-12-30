#pragma once

#include "arch.h"
#include "shared/app_paths.hpp"
#include <winreg.h>
#include <string>

namespace zeno::host
{
	class AutoStart
	{
	public:
		static constexpr wchar_t kRunKeyPath[] = L"Software\\Microsoft\\Windows\\CurrentVersion\\Run";
		static constexpr wchar_t kValueName[] = L"Zeno";

		static bool IsSupported() noexcept
		{
			// In MSIX mode, startup is managed by Package.appxmanifest StartupTask.
			return !zeno::shared::AppPaths::IsPackaged();
		}

		static bool IsEnabled() noexcept
		{
			if (!IsSupported())
				return false;
			HKEY key = nullptr;
			if (RegOpenKeyExW(HKEY_CURRENT_USER, kRunKeyPath, 0, KEY_READ, &key) != ERROR_SUCCESS)
				return false;
			DWORD type = 0;
			DWORD size = 0;
			const LONG err = RegQueryValueExW(key, kValueName, nullptr, &type, nullptr, &size);
			RegCloseKey(key);
			return err == ERROR_SUCCESS && type == REG_SZ && size > sizeof(wchar_t);
		}

		static void SetEnabled(bool enable) noexcept
		{
			if (!IsSupported())
				return;
			HKEY key = nullptr;
			if (RegCreateKeyExW(HKEY_CURRENT_USER, kRunKeyPath, 0, nullptr, 0, KEY_SET_VALUE, nullptr, &key, nullptr) != ERROR_SUCCESS)
				return;
			if (enable)
			{
				const std::wstring exe = zeno::shared::AppPaths::GetExecutablePath();
				if (!exe.empty())
				{
					const std::wstring cmd = L"\"" + exe + L"\"";
					RegSetValueExW(
						key,
						kValueName,
						0,
						REG_SZ,
						reinterpret_cast<const BYTE*>(cmd.c_str()),
						static_cast<DWORD>((cmd.size() + 1) * sizeof(wchar_t)));
				}
			}
			else
			{
				RegDeleteValueW(key, kValueName);
			}
			RegCloseKey(key);
		}
	};
}

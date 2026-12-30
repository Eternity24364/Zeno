#pragma once

#include "../arch.h"
#include <ShellScalingApi.h>
#include <winreg.h>

namespace zeno::shared
{
	inline int ScaleDpi(int px, UINT dpi) noexcept
	{
		return MulDiv(px, static_cast<int>(dpi > 0 ? dpi : 96u), 96);
	}

	inline UINT GetDpiForRect(const RECT& rc) noexcept
	{
		HMONITOR mon = MonitorFromRect(&rc, MONITOR_DEFAULTTONEAREST);
		UINT dpiX = 96;
		UINT dpiY = 96;
		if (mon && SUCCEEDED(GetDpiForMonitor(mon, MDT_EFFECTIVE_DPI, &dpiX, &dpiY)) && dpiX > 0)
		{
			return dpiX;
		}
		return 96;
	}

	inline bool IsSystemTaskbarLight() noexcept
	{
		HKEY hKey = nullptr;
		if (RegOpenKeyExW(
				HKEY_CURRENT_USER,
				L"Software\\Microsoft\\Windows\\CurrentVersion\\Themes\\Personalize",
				0,
				KEY_READ,
				&hKey) != ERROR_SUCCESS)
		{
			return false;
		}
		DWORD value = 0;
		DWORD size = sizeof(value);
		bool light = false;
		if (RegQueryValueExW(hKey, L"SystemUsesLightTheme", nullptr, nullptr, reinterpret_cast<LPBYTE>(&value), &size) == ERROR_SUCCESS)
		{
			light = (value != 0);
		}
		RegCloseKey(hKey);
		return light;
	}

	inline bool IsSystemAppDark() noexcept
	{
		HKEY hKey = nullptr;
		if (RegOpenKeyExW(
				HKEY_CURRENT_USER,
				L"Software\\Microsoft\\Windows\\CurrentVersion\\Themes\\Personalize",
				0,
				KEY_READ,
				&hKey) != ERROR_SUCCESS)
		{
			return true;
		}
		DWORD value = 1;
		DWORD size = sizeof(value);
		bool dark = false;
		if (RegQueryValueExW(hKey, L"AppsUseLightTheme", nullptr, nullptr, reinterpret_cast<LPBYTE>(&value), &size) == ERROR_SUCCESS)
		{
			dark = (value == 0);
		}
		RegCloseKey(hKey);
		return dark;
	}
}

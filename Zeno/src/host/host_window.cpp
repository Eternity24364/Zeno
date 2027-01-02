#include "host_window.hpp"

#include <shellapi.h>
#include <wtsapi32.h>
#include <spdlog/spdlog.h>
#include <wil/resource.h>

#include "autostart.hpp"
#include "constants.hpp"
#include "host_application.hpp"
#include "ids.h"
#include "ProgramLog/error/win32.hpp"
#include "ProgramLog/log.hpp"

namespace zeno::host
{
	HostWindow::HostWindow(HostApplication& app, HINSTANCE hInstance, DynamicLoader& loader)
		: MessageWindow(TRAY_WINDOW, APP_NAME, hInstance, WS_POPUP, WS_EX_TOPMOST | WS_EX_NOREDIRECTIONBITMAP)
		, TrayIcon(TRAY_GUID, MAKEINTRESOURCE(IDI_TRAYWHITEICON), MAKEINTRESOURCE(IDI_TRAYBLACKICON), loader.ShouldSystemUseDarkMode())
		, m_app(app)
		, m_newInstanceMessage(Window::RegisterMessage(WM_TTBNEWINSTANCESTARTED))
		, m_reloadMonitorConfigMessage(Window::RegisterMessage(WM_ZENO_RELOAD_MONITOR_CONFIG))
	{
		if (const auto admfw = loader.AllowDarkModeForWindow())
		{
			admfw(m_WindowHandle, true);
		}

		m_wtsRegistered = (WTSRegisterSessionNotification(handle(), NOTIFY_FOR_THIS_SESSION) != FALSE);

		const BOOL hotkeyRegistered = RegisterHotKey(
			handle(),
			RESET_STATE_GLOBAL_HOTKEY_ID,
			MOD_CONTROL | MOD_ALT | MOD_SHIFT | MOD_NOREPEAT,
			VK_F1);
		if (!hotkeyRegistered)
		{
			LastErrorHandle(spdlog::level::warn, L"Unable to register global hotkey Ctrl+Alt+Shift+F1");
		}

		Show();
		if (!IsShowing())
		{
			// Early logon boot: notification area may still be initializing
			SetTimer(handle(), kTimerTrayRetry, 1000, nullptr);
		}
	}

	HostWindow::~HostWindow() noexcept
	{
		KillTimer(handle(), kTimerMonitorReattach);
		KillTimer(handle(), kTimerTrayRetry);
		UnregisterHotKey(handle(), RESET_STATE_GLOBAL_HOTKEY_ID);
		if (m_wtsRegistered)
		{
			WTSUnRegisterSessionNotification(handle());
			m_wtsRegistered = false;
		}
	}

	void HostWindow::ScheduleMonitorReattach()
	{
		if (auto* monitor = m_app.GetMonitor())
		{
			monitor->HandleTaskbarCreated();
		}
	}

	void HostWindow::TryReattachMonitor()
	{
		ScheduleMonitorReattach();
	}

	LRESULT HostWindow::MessageHandler(UINT uMsg, WPARAM wParam, LPARAM lParam)
	{
		// 1. Forward MonitorModule and LyricsModule async host messages
		if (auto* monitor = m_app.GetMonitor())
		{
			LRESULT monitorResult = 0;
			if (monitor->HandleHostMessage(uMsg, wParam, lParam, monitorResult))
			{
				return monitorResult;
			}
		}
		if (auto* lyrics = m_app.GetLyrics())
		{
			LRESULT lyricsResult = 0;
			if (lyrics->HandleHostMessage(uMsg, wParam, lParam, lyricsResult))
			{
				return lyricsResult;
			}
		}

		// 2. Unified TaskbarCreated (explorer.exe restart) handling
		if (m_TaskbarCreatedMessage && uMsg == *m_TaskbarCreatedMessage)
		{
			if (m_app.IsShuttingDown())
				return 0;
			spdlog::info(L"[Host] TaskbarCreated received; recovering tray, monitor, and lyrics");
			const LRESULT trayRes = TrayIcon::MessageHandler(uMsg, wParam, lParam);
			ScheduleMonitorReattach();
			if (auto* lyrics = m_app.GetLyrics())
			{
				lyrics->OnTaskbarCreated();
			}
			return trayRes;
		}

		// 3. New instance notification
		if (m_newInstanceMessage && uMsg == *m_newInstanceMessage)
		{
			spdlog::info(L"[Host] Second instance attempted launch; resetting taskbar state");
			SendNotification(IDS_ALREADY_RUNNING, NIF_REALTIME, NIIF_INFO);
			m_app.ResetAllTaskbarState();
			return 0;
		}

		// 4. Out-of-process --pick-exe helper saved updated double_click_exe
		if (m_reloadMonitorConfigMessage && uMsg == *m_reloadMonitorConfigMessage)
		{
			if (auto* monitor = m_app.GetMonitor())
			{
				monitor->ReloadConfig();
			}
			return 0;
		}

		switch (uMsg)
		{
		case WM_TIMER:
			if (wParam == kTimerMonitorReattach)
			{
				TryReattachMonitor();
				return 0;
			}
			if (wParam == kTimerTrayRetry)
			{
				if (IsShowing() || m_app.IsShuttingDown() || ++m_trayRetries > kMaxTrayRetries)
				{
					KillTimer(handle(), kTimerTrayRetry);
				}
				else
				{
					Show();
					if (IsShowing())
						KillTimer(handle(), kTimerTrayRetry);
				}
				return 0;
			}
			break;

		case WM_HOTKEY:
			if (wParam == RESET_STATE_GLOBAL_HOTKEY_ID)
			{
				spdlog::info(L"[Host] Hotkey Ctrl+Alt+Shift+F1 triggered; resetting taskbar state");
				m_app.ResetAllTaskbarState();
			}
			return 0;

		case TRAY_CALLBACK:
			if (m_app.IsShuttingDown())
				return 0;
			// Under NOTIFYICON_VERSION_4, right-clicking posts WM_RBUTTONUP followed by
			// WM_CONTEXTMENU. Handle only WM_CONTEXTMENU / NIN_KEYSELECT so the popup menu
			// is never opened twice (which would swallow WM_QUIT when clicking Exit).
			switch (LOWORD(lParam))
			{
			case WM_CONTEXTMENU:
			case NIN_KEYSELECT:
				ShowUnifiedContextMenu();
				break;
			case WM_LBUTTONDBLCLK:
				// Explicitly no action on tray left double-click per user requirement.
				break;
			default:
				break;
			}
			return 0;

		case WM_SETTINGCHANGE:
		{
			const LRESULT res = TrayIcon::MessageHandler(uMsg, wParam, lParam);
			if (auto* monitor = m_app.GetMonitor())
			{
				monitor->HandleThemeChanged();
				if (wParam == SPI_SETWORKAREA)
				{
					monitor->ForceReposition();
				}
			}
			if (auto* lyrics = m_app.GetLyrics())
			{
				if (!lParam || _wcsicmp(reinterpret_cast<const wchar_t*>(lParam), L"ImmersiveColorSet") == 0)
				{
					lyrics->OnThemeChanged();
				}
			}
			return res;
		}

		case WM_DISPLAYCHANGE:
		case WM_DPICHANGED:
		{
			const LRESULT res = TrayIcon::MessageHandler(uMsg, wParam, lParam);
			if (auto* monitor = m_app.GetMonitor())
			{
				monitor->HandleDisplayOrDpiChanged();
			}
			if (auto* lyrics = m_app.GetLyrics())
			{
				lyrics->ForceReposition();
			}
			return res;
		}

		case WM_POWERBROADCAST:
			if (wParam == PBT_APMSUSPEND)
			{
				spdlog::info(L"[Host] System suspending (PBT_APMSUSPEND)");
				if (auto* lyrics = m_app.GetLyrics())
				{
					lyrics->OnDisplaySuspendedChanged(true);
				}
			}
			else if (wParam == PBT_APMRESUMEAUTOMATIC || wParam == PBT_APMRESUMESUSPEND)
			{
				spdlog::info(L"[Host] System resuming (wParam={})", static_cast<unsigned long long>(wParam));
				if (auto* lyrics = m_app.GetLyrics())
				{
					lyrics->OnDisplaySuspendedChanged(false);
				}
				if (wParam == PBT_APMRESUMESUSPEND)
				{
					if (auto* monitor = m_app.GetMonitor())
					{
						monitor->HandlePowerResume();
					}
				}
			}
			return TRUE;

		case WM_WTSSESSION_CHANGE:
			if (wParam == WTS_SESSION_LOCK)
			{
				if (auto* lyrics = m_app.GetLyrics())
				{
					lyrics->OnDisplaySuspendedChanged(true);
				}
			}
			else if (wParam == WTS_SESSION_UNLOCK)
			{
				if (auto* lyrics = m_app.GetLyrics())
				{
					lyrics->OnDisplaySuspendedChanged(false);
				}
			}
			return 0;

		case WM_CLOSE:
			m_app.Shutdown();
			return 1;

		case WM_QUERYENDSESSION:
			if (auto* monitor = m_app.GetMonitor())
			{
				monitor->HandleSessionEnding();
			}
			if (lParam & ENDSESSION_CLOSEAPP)
			{
				RegisterApplicationRestart(nullptr, 0);
			}
			Log::Flush();
			return 1;

		case WM_ENDSESSION:
			if (wParam)
			{
				if (auto* monitor = m_app.GetMonitor())
				{
					monitor->HandleSessionEnding();
				}
				Log::Flush();
				m_app.Shutdown();
			}
			return 0;

		default:
			break;
		}

		return TrayIcon::MessageHandler(uMsg, wParam, lParam);
	}

	void HostWindow::ShowUnifiedContextMenu()
	{
		if (m_menuOpen || m_app.IsShuttingDown())
			return;
		m_menuOpen = true;
		auto resetMenuGuard = wil::scope_exit([this]() noexcept { m_menuOpen = false; });

		SetForegroundWindow(handle());

		HMENU menu = CreatePopupMenu();
		if (!menu) [[unlikely]]
		{
			LastErrorHandle(spdlog::level::warn, L"Failed to create unified tray context menu.");
			return;
		}

		// Section 1: Performance Monitor (TrafficMonitorLite)
		if (auto* monitor = m_app.GetMonitor())
		{
			monitor->AppendContextMenuItems(menu);
			AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
		}

		// Section 2: Taskbar Lyrics (TaskbarLyricsLite)
		if (auto* lyrics = m_app.GetLyrics())
		{
			lyrics->AppendContextMenuItems(menu);
			AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
		}

		// Section 3: Taskbar Appearance & System
		AppendMenuW(menu, MF_STRING, kCmdResetTaskbar, L"重置任务栏状态 (Ctrl+Alt+Shift+F1)");
		if (AutoStart::IsSupported())
		{
			AppendMenuW(menu, MF_STRING | (AutoStart::IsEnabled() ? MF_CHECKED : 0), kCmdAutoStart, L"开机自启动");
		}

		AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
		AppendMenuW(menu, MF_STRING, kCmdExit, L"退出");

		POINT pt{};
		GetCursorPos(&pt);

		const UINT cmd = TrackPopupMenuEx(menu, TPM_RETURNCMD | TPM_RIGHTBUTTON | TPM_NONOTIFY, pt.x, pt.y, handle(), nullptr);
		DestroyMenu(menu);

		post_message(WM_NULL);

		if (cmd == kCmdExit)
		{
			m_app.Shutdown();
			return;
		}

		ReturnFocus();

		if (cmd == 0)
			return;

		if (cmd == kCmdResetTaskbar)
		{
			m_app.ResetAllTaskbarState();
			return;
		}
		if (cmd == kCmdAutoStart)
		{
			AutoStart::SetEnabled(!AutoStart::IsEnabled());
			if (auto* lyrics = m_app.GetLyrics())
			{
				lyrics->SyncAutoStartUi();
			}
			return;
		}

		if (auto* monitor = m_app.GetMonitor(); monitor && monitor->HandleExternalMenuCommand(cmd))
		{
			return;
		}
		if (auto* lyrics = m_app.GetLyrics(); lyrics && lyrics->HandleExternalMenuCommand(cmd))
		{
			return;
		}
	}

	void HostWindow::PostNewInstanceNotification()
	{
		if (const auto msg = Window::RegisterMessage(WM_TTBNEWINSTANCESTARTED))
		{
			if (const auto runningInstance = Window::Find(TRAY_WINDOW, APP_NAME))
			{
				AllowSetForegroundWindow(runningInstance.process_id());
				runningInstance.post_message(*msg);
			}
		}
	}
}

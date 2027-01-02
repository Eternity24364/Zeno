#include "host_application.hpp"

#include <spdlog/spdlog.h>

#include "autostart.hpp"
#include "ProgramLog/error/win32.hpp"
#include "ProgramLog/log.hpp"

namespace zeno::host
{
	HostApplication::HostApplication(HINSTANCE hInst, std::optional<std::filesystem::path> storageFolder)
		: m_loader()
		, m_translucentWorker(hInst, m_loader, storageFolder)
		, m_hostWindow(*this, hInst, m_loader)
	{
		// Start Performance Monitor module (runs WS_CHILD widget on its own dedicated UI thread)
		m_monitor = std::make_unique<tm_lite::TaskbarMonitor>(hInst);
		m_monitor->Start(m_hostWindow.handle(), [this]() { Shutdown(); });

		// Start Taskbar Lyrics module
		m_lyrics = std::make_unique<zeno::modules::LyricsModule>();
		zeno::modules::LyricsModule::AutoStartCallbacks autoStartCbs;
		autoStartCbs.isSupported = []() { return AutoStart::IsSupported(); };
		autoStartCbs.isEnabled = []() { return AutoStart::IsEnabled(); };
		autoStartCbs.setEnabled = [](bool on) { AutoStart::SetEnabled(on); };

		m_lyrics->Initialize(hInst, m_hostWindow.handle(), [this]() { Shutdown(); }, std::move(autoStartCbs));

		// One-time silent migration from slow Run/StartupTask to instant Task Scheduler logon task
		AutoStart::UpgradeLegacyIfNeeded();
	}

	HostApplication::~HostApplication()
	{
		spdlog::info(L"[Host] Shutting down modules...");
		m_hostWindow.Hide();

		// IMPORTANT: Stop MonitorModule FIRST on the main thread so its WS_CHILD
		// window is detached and destroyed before LyricsModule blocks on its
		// dedicated STA thread to destroy the lyrics WS_CHILD window. Otherwise
		// Explorer and Zeno's main thread can deadlock (AppHangXProcB1).
		if (m_monitor)
		{
			m_monitor->Stop();
			m_monitor.reset();
		}
		if (m_lyrics)
		{
			m_lyrics->Shutdown();
			m_lyrics.reset();
		}
		Log::Flush();
	}

	int HostApplication::Run()
	{
		while (!m_shuttingDown.load(std::memory_order_acquire))
		{
			switch (MsgWaitForMultipleObjectsEx(0, nullptr, INFINITE, QS_ALLINPUT, MWMO_ALERTABLE | MWMO_INPUTAVAILABLE))
			{
			case WAIT_OBJECT_0:
				for (MSG msg{}; PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE);)
				{
					if (msg.message == WM_QUIT)
					{
						return static_cast<int>(msg.wParam);
					}
					if (m_lyrics && m_lyrics->HandleDialogMessage(&msg))
					{
						if (m_shuttingDown.load(std::memory_order_acquire))
							return 0;
						continue;
					}
					TranslateMessage(&msg);
					DispatchMessageW(&msg);
					if (m_shuttingDown.load(std::memory_order_acquire))
					{
						return 0;
					}
				}
				[[fallthrough]];
			case WAIT_IO_COMPLETION:
				continue;

			case WAIT_FAILED:
				LastErrorHandle(spdlog::level::critical, L"Failed to enter alertable wait state!");
				return 1;

			default:
				MessagePrint(spdlog::level::critical, L"MsgWaitForMultipleObjectsEx returned an unexpected value!");
				return 1;
			}
		}
		return 0;
	}

	void HostApplication::Shutdown()
	{
		if (!m_shuttingDown.exchange(true, std::memory_order_acq_rel))
		{
			spdlog::info(L"[Host] Shutdown requested");
			m_hostWindow.Hide();
			PostQuitMessage(0);
		}
	}

	void HostApplication::ResetAllTaskbarState()
	{
		m_translucentWorker.ResetState(true);
		if (m_monitor)
		{
			m_monitor->ForceReposition();
		}
		if (m_lyrics)
		{
			m_lyrics->ForceReposition();
		}
	}
}

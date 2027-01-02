#pragma once

#include "arch.h"
#include <optional>

#include "modules/translucent/dynamicloader.hpp"
#include "modules/translucent/tray/trayicon.hpp"

namespace zeno::host
{
	class HostApplication;

	class HostWindow final : public TrayIcon
	{
	public:
		static constexpr UINT_PTR kTimerMonitorReattach = 10;
		static constexpr UINT_PTR kTimerTrayRetry       = 11;
		static constexpr int kMaxMonitorReattachRetries = 10;
		static constexpr int kMaxTrayRetries            = 15;

		enum HostMenuCmd : UINT
		{
			kCmdResetTaskbar = 42001,
			kCmdAutoStart    = 42002,
			kCmdExit         = 42003,
		};

		HostWindow(HostApplication& app, HINSTANCE hInstance, DynamicLoader& loader);
		~HostWindow() noexcept;

		void ScheduleMonitorReattach();
		static void PostNewInstanceNotification();

	private:
		LRESULT MessageHandler(UINT uMsg, WPARAM wParam, LPARAM lParam) override;
		void ShowUnifiedContextMenu();
		void TryReattachMonitor();

		HostApplication& m_app;
		const std::optional<UINT> m_newInstanceMessage;
		const std::optional<UINT> m_reloadMonitorConfigMessage;
		int m_monitorReattachRetries{ 0 };
		int m_trayRetries{ 0 };
		bool m_wtsRegistered{ false };
		bool m_menuOpen{ false };
	};
}

#pragma once

#include "arch.h"
#include <atomic>
#include <filesystem>
#include <memory>
#include <optional>

#include "host_window.hpp"
#include "modules/lyrics/lyrics_module.hpp"
#include "modules/monitor/taskbar_monitor.hpp"
#include "modules/translucent/dynamicloader.hpp"
#include "modules/translucent/taskbar/taskbarattributeworker.hpp"

namespace zeno::host
{
	class HostApplication final
	{
	public:
		HostApplication(HINSTANCE hInst, std::optional<std::filesystem::path> storageFolder);
		~HostApplication();

		HostApplication(const HostApplication&) = delete;
		HostApplication& operator=(const HostApplication&) = delete;

		int Run();
		void Shutdown();
		void ResetAllTaskbarState();
		bool IsShuttingDown() const noexcept { return m_shuttingDown.load(std::memory_order_acquire); }

		TaskbarAttributeWorker& GetTranslucentWorker() noexcept { return m_translucentWorker; }
		tm_lite::TaskbarMonitor* GetMonitor() noexcept { return m_monitor.get(); }
		zeno::modules::LyricsModule* GetLyrics() noexcept { return m_lyrics.get(); }

	private:
		DynamicLoader m_loader;
		TaskbarAttributeWorker m_translucentWorker;
		HostWindow m_hostWindow;
		std::unique_ptr<tm_lite::TaskbarMonitor> m_monitor;
		std::unique_ptr<zeno::modules::LyricsModule> m_lyrics;
		std::atomic_bool m_shuttingDown{ false };
	};
}

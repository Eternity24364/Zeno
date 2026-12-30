#pragma once

#include "../arch.h"
#include <functional>
#include <mutex>

namespace zeno::shared
{
	// In-process taskbar layout coordination between MonitorModule and LyricsModule.
	// Eliminates window-title polling hacks and same-PID self-exclusion bugs when
	// both taskbar child widgets live inside Zeno.exe.
	class TaskbarLayoutCoordinator
	{
	public:
		static TaskbarLayoutCoordinator& Instance() noexcept
		{
			static TaskbarLayoutCoordinator instance;
			return instance;
		}

		void SetMonitorRect(const RECT& screenRect, bool visible)
		{
			std::function<void()> cb;
			bool changed = false;
			{
				std::scoped_lock lock(m_mutex);
				const bool valid = visible && (screenRect.right > screenRect.left) && (screenRect.bottom > screenRect.top);
				const RECT normalized = valid ? screenRect : RECT{};
				if (m_monitorVisible != valid || !EqualRect(&m_monitorRect, &normalized))
				{
					m_monitorVisible = valid;
					m_monitorRect = normalized;
					changed = true;
					cb = m_onChanged;
				}
			}
			if (changed && cb)
			{
				cb();
			}
		}

		void ClearMonitorRect()
		{
			SetMonitorRect(RECT{}, false);
		}

		bool GetMonitorRect(RECT& outRect) const
		{
			std::scoped_lock lock(m_mutex);
			if (!m_monitorVisible)
			{
				outRect = {};
				return false;
			}
			outRect = m_monitorRect;
			return true;
		}

		void SetOnMonitorRectChanged(std::function<void()> callback)
		{
			std::scoped_lock lock(m_mutex);
			m_onChanged = std::move(callback);
		}

	private:
		TaskbarLayoutCoordinator() = default;

		mutable std::mutex m_mutex;
		bool m_monitorVisible{ false };
		RECT m_monitorRect{};
		std::function<void()> m_onChanged;
	};
}

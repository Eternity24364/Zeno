#pragma once

#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif

#include <Windows.h>
#include <atomic>
#include <functional>
#include <memory>
#include <string>
#include <thread>

#include "config.hpp"
#include "d2d_renderer.hpp"
#include "monitor_engine.hpp"

namespace tm_lite
{
    // Self-contained taskbar performance monitor controller.
    // The taskbar WS_CHILD widget window runs on a dedicated lightweight UI thread so the
    // host main thread is never AttachThreadInput-coupled to explorer.exe (Shell_TrayWnd),
    // preventing taskbar freezes when opening menus, dialogs, or exiting.
    class TaskbarMonitor
    {
    public:
        using ExitCallback = std::function<void()>;

        // Posted from the dedicated widget UI thread back to HostWindow (main thread)
        static constexpr UINT kMsgHostShowMenu = WM_APP + 210;
        static constexpr UINT kMsgHostDblClick = WM_APP + 211;

        explicit TaskbarMonitor(HINSTANCE hInst);
        ~TaskbarMonitor();

        TaskbarMonitor(const TaskbarMonitor&) = delete;
        TaskbarMonitor& operator=(const TaskbarMonitor&) = delete;

        bool Start(HWND hostHwnd, ExitCallback onExitRequested = nullptr);
        void Stop();

        // Main-thread UI & host integration methods
        bool HandleHostMessage(UINT msg, WPARAM wParam, LPARAM lParam, LRESULT& outResult);
        void ShowContextMenu(POINT screenPt, HWND menuOwner = nullptr);
        void AppendContextMenuItems(HMENU menu);
        bool HandleExternalMenuCommand(UINT cmdId);
        void OpenHistoryWindow();
        void PickDoubleClickExe();
        void ReloadConfig();
        void LaunchDoubleClickApp();
        void HandleSessionEnding();

        // Asynchronous notifications dispatched to the dedicated widget UI thread
        void HandleTaskbarCreated();
        void HandleThemeChanged();
        void HandlePowerResume();
        void HandleDisplayOrDpiChanged();
        void ForceReposition();

        HWND GetHwnd() const noexcept { return m_hwnd.load(std::memory_order_acquire); }
        bool IsAttached() const noexcept { return m_attached.load(std::memory_order_acquire); }
        bool IsLightTheme() const noexcept { return m_lightTheme; }

    private:
        // Dedicated widget UI thread lifecycle & dispatcher
        void UiThreadProc(HWND* outDispatchHwnd, HANDLE readyEvent);
        void PostUiCommand(UINT msg, WPARAM wp = 0, LPARAM lp = 0) const noexcept;
        LRESULT HandleUiDispatchMessage(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam);
        static LRESULT CALLBACK UiDispatchWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam);

        // Widget methods (executed strictly on m_uiThread)
        void TryReattachOnUiThread();
        bool CreateWidgetWindow();
        void DestroyWidgetWindow();
        bool IsTaskbarReadyForAttach() const noexcept;
        bool AttachToTaskbar();
        void RestoreClassicTaskbar();
        void AdjustPosition(bool force);
        void UpdateDpiIfChanged(bool force);
        void RenderNow();
        void UpdateTooltipText();
        void PublishLayoutRect() noexcept;
        std::wstring BuildTooltipText(const MonitorSnapshot& snap) const;

        LRESULT HandleMessage(UINT msg, WPARAM wParam, LPARAM lParam);
        bool HandleMenuCommand(UINT cmdId);
        RuntimeConfig GetConfigSnapshot() const;

        static LRESULT CALLBACK WndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam);
        static UINT GetDpiForRect(const RECT& rc) noexcept;

        HINSTANCE m_hInst{ nullptr };
        HWND m_hostHwnd{ nullptr };
        ExitCallback m_onExitRequested;
        RuntimeConfig m_config;
        std::unique_ptr<MonitorEngine> m_engine;
        D2DTaskbarRenderer m_renderer;

        // Dedicated lightweight UI thread owning the WS_CHILD taskbar widget
        std::thread m_uiThread;
        std::atomic<HWND> m_uiDispatchHwnd{ nullptr };
        std::atomic<HWND> m_hwnd{ nullptr };
        HWND m_tooltip{ nullptr };
        int m_reattachRetries{ 0 };

        // Taskbar handles & geometry (accessed only on m_uiThread)
        bool m_isWin11Taskbar{ false };
        std::atomic_bool m_attached{ false };
        HWND m_hTaskbar{ nullptr };
        HWND m_hNotify{ nullptr };      // Win11: TrayNotifyWnd
        HWND m_hStart{ nullptr };       // Win11: Start
        HWND m_hBar{ nullptr };         // Win10: ReBarWindow32 / WorkerW
        HWND m_hMin{ nullptr };         // Win10: MSTaskSwWClass / MSTaskListWClass
        RECT m_rcTaskbar{};
        RECT m_rcMinOriginal{};
        int m_classicLeftSpace{ 0 };
        int m_lastClassicMinWidth{ -1 };
        RECT m_lastNotifyRect{};
        RECT m_lastStartRect{};
        RECT m_lastWindowRect{};

        UINT m_dpi{ 96 };
        bool m_lightTheme{ false };
        bool m_mouseTracking{ false };
        MonitorSnapshot m_latestSnapshot{};

        UINT m_wmTaskbarCreated{ 0 };
    };
}

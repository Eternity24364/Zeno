#include "taskbar_monitor.hpp"

#include <CommCtrl.h>
#include <commdlg.h>
#include <shellapi.h>
#include <shellscalingapi.h>

#include <algorithm>
#include <cstdio>

#include <spdlog/spdlog.h>

#include "format.hpp"
#include "history_traffic_window.hpp"
#include "shared/taskbar_layout_coordinator.hpp"
#include "shared/theme_dpi.hpp"

#pragma comment(lib, "comctl32.lib")
#pragma comment(lib, "comdlg32.lib")
#pragma comment(lib, "shcore.lib")
#pragma comment(lib, "shell32.lib")

namespace tm_lite
{
    namespace
    {
        constexpr wchar_t kTaskbarWidgetClass[] = L"Zeno_MonitorTaskbarWidget";
        constexpr wchar_t kUiDispatchClass[] = L"Zeno_MonitorUiDispatch";
        constexpr UINT WM_APP_MONITOR_UPDATED = WM_APP + 101;
        constexpr UINT kUiCmdReattach         = WM_APP + 110;
        constexpr UINT kUiCmdThemeChanged     = WM_APP + 111;
        constexpr UINT kUiCmdDpiOrDisplay     = WM_APP + 112;
        constexpr UINT kUiCmdPowerResume      = WM_APP + 113;
        constexpr UINT kUiCmdForceReposition  = WM_APP + 114;
        constexpr UINT kUiCmdShutdown         = WM_APP + 115;

        constexpr UINT_PTR kTimerPosCheck      = 1;
        constexpr UINT_PTR kTimerResumeRefresh = 2;
        constexpr UINT_PTR kTimerUiReattach    = 10;
        constexpr int kMaxUiReattachRetries    = 40;

        // Context menu command IDs
        constexpr UINT kCmdHistory          = 40001;
        constexpr UINT kCmdPickDblClickExe  = 40002;
        constexpr UINT kCmdResetDblClickExe = 40003;
        constexpr UINT kCmdExit             = 40005;
        constexpr UINT kCmdAdapterAuto      = 40100;
        constexpr UINT kCmdAdapterAll       = 40101;
        constexpr UINT kCmdAdapterRefresh   = 40102;
        constexpr UINT kCmdAdapterBase      = 40200;

        bool RectEquals(const RECT& a, const RECT& b) noexcept
        {
            return a.left == b.left && a.top == b.top && a.right == b.right && a.bottom == b.bottom;
        }

        int RectWidth(const RECT& r) noexcept { return r.right - r.left; }
        int RectHeight(const RECT& r) noexcept { return r.bottom - r.top; }

        bool FileExistsW(const std::wstring& path) noexcept
        {
            if (path.empty()) return false;
            DWORD attr = GetFileAttributesW(path.c_str());
            return attr != INVALID_FILE_ATTRIBUTES && (attr & FILE_ATTRIBUTE_DIRECTORY) == 0;
        }

        std::wstring FileNameOnly(const std::wstring& path)
        {
            size_t pos = path.find_last_of(L"\\/");
            return (pos == std::wstring::npos) ? path : path.substr(pos + 1);
        }
    }

    TaskbarMonitor::TaskbarMonitor(HINSTANCE hInst)
        : m_hInst(hInst)
    {
        m_wmTaskbarCreated = RegisterWindowMessageW(L"TaskbarCreated");
    }

    TaskbarMonitor::~TaskbarMonitor()
    {
        Stop();
    }

    bool TaskbarMonitor::Start(HWND hostHwnd, ExitCallback onExitRequested)
    {
        m_hostHwnd = hostHwnd;
        m_onExitRequested = std::move(onExitRequested);
        m_config.Load();
        m_lightTheme = IsSystemLightTaskbarTheme();

        m_engine = std::make_unique<MonitorEngine>(m_config);
        m_engine->Start([this](const MonitorSnapshot& snap) {
            (void)snap;
            HWND hwnd = m_hwnd.load(std::memory_order_acquire);
            if (hwnd && IsWindow(hwnd))
                PostMessageW(hwnd, WM_APP_MONITOR_UPDATED, 0, 0);
        });

        HANDLE readyEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        HWND dispatchHwnd = nullptr;
        m_uiThread = std::thread([this, &dispatchHwnd, readyEvent]() {
            UiThreadProc(&dispatchHwnd, readyEvent);
        });
        if (readyEvent)
        {
            WaitForSingleObject(readyEvent, 5000);
            CloseHandle(readyEvent);
        }
        m_uiDispatchHwnd.store(dispatchHwnd, std::memory_order_release);

        PostUiCommand(kUiCmdReattach);
        return true;
    }

    void TaskbarMonitor::Stop()
    {
        HistoryTrafficWindow::CloseIfOpen();

        HWND dispatch = m_uiDispatchHwnd.exchange(nullptr, std::memory_order_acq_rel);
        if (dispatch && IsWindow(dispatch))
        {
            PostMessageW(dispatch, kUiCmdShutdown, 0, 0);
        }
        if (m_uiThread.joinable())
        {
            m_uiThread.join();
        }

        if (m_engine)
        {
            m_engine->Stop();
            m_engine.reset();
        }

        zeno::shared::TaskbarLayoutCoordinator::Instance().ClearMonitorRect();
    }

    bool TaskbarMonitor::HandleHostMessage(UINT msg, WPARAM wParam, LPARAM lParam, LRESULT& outResult)
    {
        if (msg == kMsgHostShowMenu)
        {
            POINT pt{ static_cast<LONG>(static_cast<intptr_t>(wParam)), static_cast<LONG>(static_cast<intptr_t>(lParam)) };
            ShowContextMenu(pt, m_hostHwnd);
            outResult = 0;
            return true;
        }
        if (msg == kMsgHostDblClick)
        {
            LaunchDoubleClickApp();
            outResult = 0;
            return true;
        }
        return false;
    }

    void TaskbarMonitor::PostUiCommand(UINT msg, WPARAM wp, LPARAM lp) const noexcept
    {
        HWND dispatch = m_uiDispatchHwnd.load(std::memory_order_acquire);
        if (dispatch && IsWindow(dispatch))
        {
            PostMessageW(dispatch, msg, wp, lp);
        }
    }

    void TaskbarMonitor::UiThreadProc(HWND* outDispatchHwnd, HANDLE readyEvent)
    {
        WNDCLASSEXW wc{};
        wc.cbSize = sizeof(wc);
        wc.lpfnWndProc = UiDispatchWndProc;
        wc.hInstance = m_hInst;
        wc.lpszClassName = kUiDispatchClass;
        RegisterClassExW(&wc);

        HWND dispatch = CreateWindowExW(
            0, kUiDispatchClass, L"", 0,
            0, 0, 0, 0, HWND_MESSAGE, nullptr, m_hInst, this);

        if (outDispatchHwnd)
            *outDispatchHwnd = dispatch;
        if (readyEvent)
            SetEvent(readyEvent);

        if (!dispatch)
            return;

        MSG msg{};
        while (GetMessageW(&msg, nullptr, 0, 0) > 0)
        {
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }

        DestroyWidgetWindow();
    }

    LRESULT TaskbarMonitor::HandleUiDispatchMessage(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam)
    {
        switch (msg)
        {
        case kUiCmdReattach:
            m_reattachRetries = 0;
            TryReattachOnUiThread();
            return 0;

        case WM_TIMER:
            if (wParam == kTimerUiReattach)
            {
                TryReattachOnUiThread();
                return 0;
            }
            break;

        case kUiCmdThemeChanged:
        {
            const bool light = IsSystemLightTaskbarTheme();
            if (light != m_lightTheme)
            {
                m_lightTheme = light;
                RenderNow();
            }
            return 0;
        }

        case kUiCmdDpiOrDisplay:
        case kUiCmdForceReposition:
            UpdateDpiIfChanged(true);
            AdjustPosition(true);
            return 0;

        case kUiCmdPowerResume:
        {
            spdlog::info(L"[Monitor] Power resume; scheduling 5s delayed adapter refresh");
            HWND widget = m_hwnd.load(std::memory_order_acquire);
            if (widget && IsWindow(widget))
            {
                SetTimer(widget, kTimerResumeRefresh, 5000, nullptr);
            }
            else if (m_engine)
            {
                m_engine->RequestRefreshAdapters();
            }
            return 0;
        }

        case kUiCmdShutdown:
            KillTimer(hwnd, kTimerUiReattach);
            DestroyWidgetWindow();
            DestroyWindow(hwnd);
            PostQuitMessage(0);
            return 0;

        default:
            break;
        }
        return DefWindowProcW(hwnd, msg, wParam, lParam);
    }

    LRESULT CALLBACK TaskbarMonitor::UiDispatchWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam)
    {
        TaskbarMonitor* self = nullptr;
        if (msg == WM_NCCREATE)
        {
            auto* cs = reinterpret_cast<CREATESTRUCTW*>(lParam);
            self = static_cast<TaskbarMonitor*>(cs->lpCreateParams);
            SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
        }
        else
        {
            self = reinterpret_cast<TaskbarMonitor*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
        }

        if (self)
            return self->HandleUiDispatchMessage(hwnd, msg, wParam, lParam);
        return DefWindowProcW(hwnd, msg, wParam, lParam);
    }

    void TaskbarMonitor::TryReattachOnUiThread()
    {
        DestroyWidgetWindow();

        HWND dispatch = m_uiDispatchHwnd.load(std::memory_order_acquire);
        if (IsTaskbarReadyForAttach() && CreateWidgetWindow())
        {
            if (dispatch && IsWindow(dispatch))
                KillTimer(dispatch, kTimerUiReattach);
            m_reattachRetries = 0;

            if (m_engine)
            {
                m_latestSnapshot = m_engine->GetSnapshot();
                RenderNow();
                UpdateTooltipText();
            }
            spdlog::info(L"[Monitor] Attached to {} taskbar on dedicated UI thread (DPI={}, history={} records)",
                m_isWin11Taskbar ? L"Win11 XAML" : L"Win10 Classic",
                m_dpi,
                m_engine ? m_engine->GetHistoryRecords().size() : 0);
        }
        else if (m_reattachRetries < kMaxUiReattachRetries)
        {
            ++m_reattachRetries;
            if (dispatch && IsWindow(dispatch))
                SetTimer(dispatch, kTimerUiReattach, 500, nullptr);
        }
        else
        {
            if (dispatch && IsWindow(dispatch))
                KillTimer(dispatch, kTimerUiReattach);
            spdlog::warn(L"[Monitor] Taskbar re-attach reached max retries");
        }
    }

    void TaskbarMonitor::HandleSessionEnding()
    {
        spdlog::info(L"[Monitor] Session ending; flushing history_traffic.dat and config");
        if (m_engine)
        {
            m_engine->FlushHistoryAndBackup();
            m_engine->SaveConfig();
        }
        else
        {
            m_config.Save();
        }
    }

    void TaskbarMonitor::HandleTaskbarCreated()
    {
        PostUiCommand(kUiCmdReattach);
    }

    void TaskbarMonitor::HandlePowerResume()
    {
        PostUiCommand(kUiCmdPowerResume);
    }

    void TaskbarMonitor::HandleDisplayOrDpiChanged()
    {
        PostUiCommand(kUiCmdDpiOrDisplay);
    }

    void TaskbarMonitor::ForceReposition()
    {
        PostUiCommand(kUiCmdForceReposition);
    }

    void TaskbarMonitor::PublishLayoutRect() noexcept
    {
        HWND hwnd = m_hwnd.load(std::memory_order_acquire);
        if (m_attached.load(std::memory_order_acquire) && hwnd && IsWindow(hwnd) && IsWindowVisible(hwnd))
        {
            RECT rc{};
            if (GetWindowRect(hwnd, &rc))
            {
                zeno::shared::TaskbarLayoutCoordinator::Instance().SetMonitorRect(rc, true);
                return;
            }
        }
        zeno::shared::TaskbarLayoutCoordinator::Instance().ClearMonitorRect();
    }

    void TaskbarMonitor::HandleThemeChanged()
    {
        PostUiCommand(kUiCmdThemeChanged);
    }

    UINT TaskbarMonitor::GetDpiForRect(const RECT& rc) noexcept
    {
        return zeno::shared::GetDpiForRect(rc);
    }

    bool TaskbarMonitor::CreateWidgetWindow()
    {
        WNDCLASSEXW wc{};
        wc.cbSize = sizeof(wc);
        wc.style = CS_DBLCLKS;
        wc.lpfnWndProc = WndProc;
        wc.hInstance = m_hInst;
        wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
        wc.lpszClassName = kTaskbarWidgetClass;
        RegisterClassExW(&wc);

        HWND hwnd = CreateWindowExW(
            WS_EX_TOOLWINDOW | WS_EX_LAYERED,
            kTaskbarWidgetClass,
            FixedConfig::kAppName,
            WS_POPUP | WS_CLIPSIBLINGS,
            0, 0, 1, 1,
            nullptr,
            nullptr,
            m_hInst,
            this);

        if (!hwnd)
            return false;

        m_hwnd.store(hwnd, std::memory_order_release);

        if (!AttachToTaskbar())
        {
            DestroyWidgetWindow();
            return false;
        }

        if (m_hTaskbar && GetWindowRect(m_hTaskbar, &m_rcTaskbar))
            m_dpi = GetDpiForRect(m_rcTaskbar);
        else
            m_dpi = GetDpiForWindow(hwnd);

        if (!m_renderer.Initialize(hwnd, m_dpi))
        {
            DestroyWidgetWindow();
            return false;
        }

        AdjustPosition(true);
        ShowWindow(hwnd, SW_SHOWNOACTIVATE);
        PublishLayoutRect();

        // Create native hover tooltip
        m_tooltip = CreateWindowExW(
            WS_EX_TOPMOST,
            TOOLTIPS_CLASSW,
            nullptr,
            WS_POPUP | TTS_ALWAYSTIP | TTS_NOPREFIX,
            CW_USEDEFAULT, CW_USEDEFAULT, CW_USEDEFAULT, CW_USEDEFAULT,
            hwnd,
            nullptr,
            m_hInst,
            nullptr);

        if (m_tooltip)
        {
            SetWindowPos(m_tooltip, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
            SendMessageW(m_tooltip, TTM_SETMAXTIPWIDTH, 0, 600);
            SendMessageW(m_tooltip, TTM_SETDELAYTIME, TTDT_INITIAL, 300);
            SendMessageW(m_tooltip, TTM_SETDELAYTIME, TTDT_AUTOPOP, 30000);

            TOOLINFOW ti{};
            ti.cbSize = sizeof(ti);
            ti.uFlags = TTF_SUBCLASS | TTF_IDISHWND;
            ti.hwnd = hwnd;
            ti.uId = reinterpret_cast<UINT_PTR>(hwnd);
            ti.lpszText = const_cast<wchar_t*>(L"");
            SendMessageW(m_tooltip, TTM_ADDTOOLW, 0, reinterpret_cast<LPARAM>(&ti));
        }

        SetTimer(hwnd, kTimerPosCheck, FixedConfig::kPosCheckIntervalMs, nullptr);
        return true;
    }

    void TaskbarMonitor::DestroyWidgetWindow()
    {
        HWND hwnd = m_hwnd.exchange(nullptr, std::memory_order_acq_rel);
        if (hwnd && IsWindow(hwnd))
        {
            KillTimer(hwnd, kTimerPosCheck);
            KillTimer(hwnd, kTimerResumeRefresh);
        }

        if (m_tooltip)
        {
            if (IsWindow(m_tooltip))
                DestroyWindow(m_tooltip);
            m_tooltip = nullptr;
        }

        m_renderer.Shutdown();

        if (hwnd && IsWindow(hwnd))
        {
            ShowWindow(hwnd, SW_HIDE);
            if (GetParent(hwnd) != nullptr)
            {
                SetParent(hwnd, nullptr);
                LONG_PTR style = GetWindowLongPtrW(hwnd, GWL_STYLE);
                style = (style & ~WS_CHILD) | WS_POPUP;
                SetWindowLongPtrW(hwnd, GWL_STYLE, style);
            }
            DestroyWindow(hwnd);
        }

        RestoreClassicTaskbar();
        m_attached = false;
        zeno::shared::TaskbarLayoutCoordinator::Instance().ClearMonitorRect();
        m_mouseTracking = false;
        m_hTaskbar = nullptr;
        m_hNotify = nullptr;
        m_hStart = nullptr;
        m_hBar = nullptr;
        m_hMin = nullptr;
        m_rcTaskbar = {};
        m_rcMinOriginal = {};
        m_classicLeftSpace = 0;
        m_lastClassicMinWidth = -1;
        m_lastNotifyRect = {};
        m_lastStartRect = {};
        m_lastWindowRect = {};
    }

    bool TaskbarMonitor::IsTaskbarReadyForAttach() const noexcept
    {
        HWND hTaskbar = FindWindowW(L"Shell_TrayWnd", nullptr);
        if (!hTaskbar || !IsWindow(hTaskbar))
            return false;

        // Win11 XAML taskbar ready check
        if (FindWindowExW(hTaskbar, nullptr, L"Windows.UI.Composition.DesktopWindowContentBridge", nullptr) != nullptr)
            return true;

        // Win10 / classic taskbar ready check
        HWND hBar = FindWindowExW(hTaskbar, nullptr, L"ReBarWindow32", nullptr);
        if (!hBar)
            hBar = FindWindowExW(hTaskbar, nullptr, L"WorkerW", nullptr);
        if (hBar)
        {
            if (FindWindowExW(hBar, nullptr, L"MSTaskSwWClass", nullptr) != nullptr ||
                FindWindowExW(hBar, nullptr, L"MSTaskListWClass", nullptr) != nullptr)
                return true;
        }
        return false;
    }

    bool TaskbarMonitor::AttachToTaskbar()
    {
        m_hTaskbar = FindWindowW(L"Shell_TrayWnd", nullptr);
        if (!m_hTaskbar)
        {
            m_attached = false;
            return false;
        }

        GetWindowRect(m_hTaskbar, &m_rcTaskbar);

        // Detect Win11 XAML taskbar vs Win10 classic taskbar
        m_isWin11Taskbar = (FindWindowExW(m_hTaskbar, nullptr, L"Windows.UI.Composition.DesktopWindowContentBridge", nullptr) != nullptr);

        HWND parent = nullptr;
        if (m_isWin11Taskbar)
        {
            m_hNotify = FindWindowExW(m_hTaskbar, nullptr, L"TrayNotifyWnd", nullptr);
            m_hStart = FindWindowExW(m_hTaskbar, nullptr, L"Start", nullptr);
            m_hBar = nullptr;
            m_hMin = nullptr;
            parent = m_hTaskbar;
        }
        else
        {
            m_hNotify = nullptr;
            m_hStart = nullptr;
            m_hBar = FindWindowExW(m_hTaskbar, nullptr, L"ReBarWindow32", nullptr);
            if (!m_hBar)
                m_hBar = FindWindowExW(m_hTaskbar, nullptr, L"WorkerW", nullptr);
            m_hMin = m_hBar ? FindWindowExW(m_hBar, nullptr, L"MSTaskSwWClass", nullptr) : nullptr;
            if (!m_hMin && m_hBar)
                m_hMin = FindWindowExW(m_hBar, nullptr, L"MSTaskListWClass", nullptr);
            parent = m_hBar ? m_hBar : m_hTaskbar;

            if (m_hMin && m_hBar)
            {
                RECT rcMin{}, rcBar{};
                GetWindowRect(m_hMin, &rcMin);
                GetWindowRect(m_hBar, &rcBar);
                m_classicLeftSpace = rcMin.left - rcBar.left;
                m_rcMinOriginal = rcMin;
            }
        }

        // Convert to child style before SetParent for clean shell integration
        HWND hwnd = m_hwnd.load(std::memory_order_acquire);
        if (!hwnd)
            return false;

        LONG_PTR style = GetWindowLongPtrW(hwnd, GWL_STYLE);
        style = (style & ~WS_POPUP) | WS_CHILD;
        SetWindowLongPtrW(hwnd, GWL_STYLE, style);

        m_attached = (SetParent(hwnd, parent) != nullptr);
        return m_attached;
    }

    void TaskbarMonitor::RestoreClassicTaskbar()
    {
        if (!m_isWin11Taskbar && m_hMin && IsWindow(m_hMin) && RectWidth(m_rcMinOriginal) > 0 && RectHeight(m_rcMinOriginal) > 0)
        {
            MoveWindow(m_hMin, m_classicLeftSpace, 0, RectWidth(m_rcMinOriginal), RectHeight(m_rcMinOriginal), TRUE);
        }
    }

    void TaskbarMonitor::UpdateDpiIfChanged(bool force)
    {
        if (!m_hTaskbar || !IsWindow(m_hTaskbar))
            return;

        GetWindowRect(m_hTaskbar, &m_rcTaskbar);
        const UINT newDpi = GetDpiForRect(m_rcTaskbar);
        if (force || newDpi != m_dpi)
        {
            m_dpi = newDpi;
            auto layout = m_renderer.UpdateDpiAndMeasure(m_dpi);
            m_renderer.Resize(layout.window_width, layout.window_height);
            AdjustPosition(true);
            RenderNow();
        }
    }

    void TaskbarMonitor::AdjustPosition(bool force)
    {
        HWND hwnd = m_hwnd.load(std::memory_order_acquire);
        if (!hwnd || !IsWindow(hwnd))
            return;

        if (!m_hTaskbar || !IsWindow(m_hTaskbar))
        {
            if (!AttachToTaskbar())
                return;
            force = true;
        }

        GetWindowRect(m_hTaskbar, &m_rcTaskbar);
        const auto& layout = m_renderer.GetLayout();
        const int w = layout.window_width;
        const int h = layout.window_height;
        if (w <= 0 || h <= 0)
            return;

        RECT targetRect{};
        bool shouldMove = false;

        if (m_isWin11Taskbar)
        {
            if (!m_hNotify || !IsWindow(m_hNotify))
                m_hNotify = FindWindowExW(m_hTaskbar, nullptr, L"TrayNotifyWnd", nullptr);
            if (!m_hStart || !IsWindow(m_hStart))
                m_hStart = FindWindowExW(m_hTaskbar, nullptr, L"Start", nullptr);

            RECT rcNotify{};
            RECT rcStart{};
            if (m_hNotify) GetWindowRect(m_hNotify, &rcNotify);
            if (m_hStart) GetWindowRect(m_hStart, &rcStart);

            if (force || !RectEquals(rcNotify, m_lastNotifyRect) || !RectEquals(rcStart, m_lastStartRect))
            {
                m_lastNotifyRect = rcNotify;
                m_lastStartRect = rcStart;

                // Convert TrayNotifyWnd left edge into Shell_TrayWnd client coordinates
                int notifyX = (RectWidth(rcNotify) > 0)
                    ? (rcNotify.left - m_rcTaskbar.left)
                    : (RectWidth(m_rcTaskbar) - ScaleDpi(FixedConfig::kWin11FallbackRightSpace, m_dpi));

                const int x = std::max(0, notifyX - w + 2);

                // Vertical alignment (handles Win11 22621+ touch taskbar where m_rcTaskbar > rcStart)
                int y = 0;
                const int startH = RectHeight(rcStart);
                const int taskbarH = RectHeight(m_rcTaskbar);
                if (startH > 0 && startH <= taskbarH)
                    y = (startH - h) / 2 + (taskbarH - startH);
                else
                    y = (taskbarH - h) / 2;

                targetRect = { x, y, x + w, y + h };
                shouldMove = force || !RectEquals(targetRect, m_lastWindowRect);
            }
        }
        else
        {
            if (!m_hBar || !IsWindow(m_hBar) || !m_hMin || !IsWindow(m_hMin))
            {
                AttachToTaskbar();
                force = true;
            }
            if (m_hBar && m_hMin)
            {
                if (force)
                    RestoreClassicTaskbar();

                RECT rcMin{}, rcBar{};
                GetWindowRect(m_hMin, &rcMin);
                GetWindowRect(m_hBar, &rcBar);

                if (force || RectWidth(rcMin) != m_lastClassicMinWidth)
                {
                    m_rcMinOriginal = rcMin;
                    m_classicLeftSpace = rcMin.left - rcBar.left;
                    const int newMinWidth = std::max(0, RectWidth(rcMin) - w);
                    m_lastClassicMinWidth = newMinWidth;

                    MoveWindow(m_hMin, m_classicLeftSpace, 0, newMinWidth, RectHeight(rcMin), TRUE);

                    const int x = m_classicLeftSpace + newMinWidth + 2;
                    const int y = (RectHeight(rcBar) - h) / 2;
                    targetRect = { x, y, x + w, y + h };
                    shouldMove = true;
                }
            }
        }

        if (shouldMove)
        {
            m_lastWindowRect = targetRect;
            m_renderer.Resize(w, h);
            SetWindowPos(
                hwnd,
                HWND_TOP,
                targetRect.left,
                targetRect.top,
                w,
                h,
                SWP_NOACTIVATE);
            RenderNow();
            PublishLayoutRect();
        }
    }

    void TaskbarMonitor::RenderNow()
    {
        HWND hwnd = m_hwnd.load(std::memory_order_acquire);
        if (!hwnd || !IsWindow(hwnd))
            return;

        if (!m_renderer.Render(m_latestSnapshot, m_lightTheme))
        {
            // One immediate retry in case device was just recreated after device-lost
            m_renderer.Render(m_latestSnapshot, m_lightTheme);
        }
    }

    std::wstring TaskbarMonitor::BuildTooltipText(const MonitorSnapshot& snap) const
    {
        const uint64_t upKB = snap.today_up_bytes / 1024ULL;
        const uint64_t downKB = snap.today_down_bytes / 1024ULL;
        const uint64_t totalKB = (snap.today_up_bytes + snap.today_down_bytes) / 1024ULL;

        std::wstring tip;
        tip.reserve(256);

        tip += L"\u4eca\u65e5\u5df2\u4f7f\u7528\u6d41\u91cf: ";
        tip += FormatKBytes(totalKB);
        tip += L"\r\n (\u4e0a\u4f20: ";
        tip += FormatKBytes(upKB);
        tip += L"/\u4e0b\u8f7d: ";
        tip += FormatKBytes(downKB);
        tip += L")";

        tip += L"\r\n\u5185\u5b58\u5229\u7528\u7387: ";
        tip += FormatKBytes(snap.used_memory_kb);
        tip += L"/";
        tip += FormatKBytes(snap.total_memory_kb);

        if (snap.cpu_freq_ghz >= 0.0f)
        {
            tip += L"\r\nCPU\u9891\u7387: ";
            tip += FormatCpuFreq(snap.cpu_freq_ghz);
        }
        if (snap.gpu_usage >= 0)
        {
            tip += L"\r\n\u663e\u5361\u5229\u7528\u7387: ";
            tip += FormatPercent(snap.gpu_usage);
        }
        if (snap.disk_usage >= 0)
        {
            tip += L"\r\n\u786c\u76d8\u5229\u7528\u7387: ";
            tip += FormatPercent(snap.disk_usage);
        }

        return tip;
    }

    void TaskbarMonitor::UpdateTooltipText()
    {
        HWND hwnd = m_hwnd.load(std::memory_order_acquire);
        if (!hwnd || !m_tooltip || !IsWindow(m_tooltip))
            return;

        std::wstring tip = BuildTooltipText(m_latestSnapshot);
        TOOLINFOW ti{};
        ti.cbSize = sizeof(ti);
        ti.hwnd = hwnd;
        ti.uId = reinterpret_cast<UINT_PTR>(hwnd);
        ti.lpszText = const_cast<wchar_t*>(tip.c_str());
        SendMessageW(m_tooltip, TTM_UPDATETIPTEXTW, 0, reinterpret_cast<LPARAM>(&ti));
    }

    RuntimeConfig TaskbarMonitor::GetConfigSnapshot() const
    {
        if (m_engine)
            return m_engine->GetConfigSnapshot();
        return m_config;
    }

    void TaskbarMonitor::LaunchDoubleClickApp()
    {
        std::wstring target = GetConfigSnapshot().double_click_exe;
        if (!FileExistsW(target))
            target = RuntimeConfig::GetDefaultDoubleClickExe();

        ShellExecuteW(nullptr, L"open", target.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
    }

    void TaskbarMonitor::OpenHistoryWindow()
    {
        if (!m_engine)
            return;
        HistoryTrafficWindow::ShowOrActivate(m_hInst, nullptr, m_engine->GetHistoryRecords());
    }

    void TaskbarMonitor::ReloadConfig()
    {
        if (m_engine)
            m_engine->ReloadConfig();
        else
            m_config.Load();
    }

    void TaskbarMonitor::PickDoubleClickExe()
    {
        // Launch a short-lived out-of-process file picker (`Zeno.exe --pick-exe`) so
        // GetOpenFileNameW's ExplorerFrame / third-party cloud shell extensions (e.g.,
        // Google Drive / Baidu Netdisk / GDI+ / WinINet) never permanently bloat Zeno.exe's
        // working set.
        const std::wstring exePath = zeno::shared::AppPaths::GetExecutablePath();
        if (exePath.empty())
            return;

        std::wstring cmdLine = L"\"" + exePath + L"\" --pick-exe";
        STARTUPINFOW si{};
        si.cb = sizeof(si);
        PROCESS_INFORMATION pi{};
        if (CreateProcessW(
                exePath.c_str(),
                cmdLine.data(),
                nullptr,
                nullptr,
                FALSE,
                0,
                nullptr,
                nullptr,
                &si,
                &pi))
        {
            CloseHandle(pi.hThread);
            CloseHandle(pi.hProcess);
        }
    }

    void TaskbarMonitor::AppendContextMenuItems(HMENU menu)
    {
        if (!menu)
            return;

        const RuntimeConfig cfg = GetConfigSnapshot();

        // Network adapter submenu
        HMENU nicMenu = CreatePopupMenu();
        AppendMenuW(nicMenu, MF_STRING | (cfg.auto_select_adapter ? MF_CHECKED : 0), kCmdAdapterAuto, L"\u81ea\u52a8\u9009\u62e9");
        AppendMenuW(nicMenu, MF_STRING | (cfg.select_all_adapters ? MF_CHECKED : 0), kCmdAdapterAll, L"\u5168\u90e8\u8fde\u63a5");
        AppendMenuW(nicMenu, MF_SEPARATOR, 0, nullptr);

        if (m_engine)
        {
            const auto adapters = m_engine->GetAdapters();
            const int selectedIdx = m_engine->GetSelectedAdapterIndex();
            for (size_t i = 0; i < adapters.size(); ++i)
            {
                UINT flags = MF_STRING;
                if (!cfg.auto_select_adapter && !cfg.select_all_adapters && static_cast<int>(i) == selectedIdx)
                    flags |= MF_CHECKED;
                std::wstring name = Utf8OrAnsiToWide(adapters[i].description);
                AppendMenuW(nicMenu, flags, kCmdAdapterBase + static_cast<UINT>(i), name.c_str());
            }
        }
        AppendMenuW(nicMenu, MF_SEPARATOR, 0, nullptr);
        AppendMenuW(nicMenu, MF_STRING, kCmdAdapterRefresh, L"\u5237\u65b0\u7f51\u7edc\u5217\u8868");

        AppendMenuW(menu, MF_STRING, kCmdHistory, L"\u67e5\u770b\u5386\u53f2\u6d41\u91cf\u7edf\u8ba1...");
        AppendMenuW(menu, MF_POPUP, reinterpret_cast<UINT_PTR>(nicMenu), L"\u9009\u62e9\u7f51\u7edc\u8fde\u63a5");
        AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);

        std::wstring pickLabel = L"\u8bbe\u7f6e\u53cc\u51fb\u6253\u5f00\u7a0b\u5e8f... (";
        pickLabel += FileNameOnly(cfg.double_click_exe);
        pickLabel += L")";
        AppendMenuW(menu, MF_STRING, kCmdPickDblClickExe, pickLabel.c_str());

        const bool isDefaultExe = (_wcsicmp(cfg.double_click_exe.c_str(), RuntimeConfig::GetDefaultDoubleClickExe().c_str()) == 0);
        if (!isDefaultExe)
            AppendMenuW(menu, MF_STRING, kCmdResetDblClickExe, L"\u6062\u590d\u9ed8\u8ba4\u53cc\u51fb\u7a0b\u5e8f (\u4efb\u52a1\u7ba1\u7406\u5668)");
    }

    bool TaskbarMonitor::HandleExternalMenuCommand(UINT cmdId)
    {
        return HandleMenuCommand(cmdId);
    }

    void TaskbarMonitor::ShowContextMenu(POINT screenPt, HWND menuOwner)
    {
        HMENU menu = CreatePopupMenu();
        if (!menu)
            return;

        AppendContextMenuItems(menu);
        AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
        AppendMenuW(menu, MF_STRING, kCmdExit, L"\u9000\u51fa");

        HWND owner = menuOwner ? menuOwner : m_hostHwnd;
        if (!owner)
        {
            DestroyMenu(menu);
            return;
        }
        SetForegroundWindow(owner);
        const UINT cmd = TrackPopupMenuEx(
            menu,
            TPM_LEFTALIGN | TPM_RIGHTBUTTON | TPM_RETURNCMD | TPM_NONOTIFY,
            screenPt.x,
            screenPt.y,
            owner,
            nullptr);
        PostMessageW(owner, WM_NULL, 0, 0);

        DestroyMenu(menu);

        if (cmd != 0)
            HandleMenuCommand(cmd);
    }

    bool TaskbarMonitor::HandleMenuCommand(UINT cmdId)
    {
        if (cmdId == kCmdHistory)
        {
            OpenHistoryWindow();
            return true;
        }
        else if (cmdId == kCmdPickDblClickExe)
        {
            PickDoubleClickExe();
            return true;
        }
        else if (cmdId == kCmdResetDblClickExe)
        {
            const std::wstring defaultExe = RuntimeConfig::GetDefaultDoubleClickExe();
            if (m_engine)
            {
                m_engine->SetDoubleClickExe(defaultExe);
            }
            else
            {
                m_config.double_click_exe = defaultExe;
                RuntimeConfig::SaveDoubleClickExe(defaultExe);
            }
            return true;
        }
        else if (cmdId == kCmdExit)
        {
            if (m_onExitRequested)
                m_onExitRequested();
            return true;
        }
        else if (cmdId == kCmdAdapterAuto && m_engine)
        {
            m_engine->SelectAutoAdapter();
            return true;
        }
        else if (cmdId == kCmdAdapterAll && m_engine)
        {
            m_engine->SelectAllAdapters();
            return true;
        }
        else if (cmdId == kCmdAdapterRefresh && m_engine)
        {
            m_engine->RequestRefreshAdapters();
            return true;
        }
        else if (cmdId >= kCmdAdapterBase && cmdId < kCmdAdapterBase + 256 && m_engine)
        {
            m_engine->SelectAdapterByIndex(static_cast<int>(cmdId - kCmdAdapterBase));
            return true;
        }
        return false;
    }

    LRESULT TaskbarMonitor::HandleMessage(UINT msg, WPARAM wParam, LPARAM lParam)
    {
        HWND hwnd = m_hwnd.load(std::memory_order_acquire);
        if (msg == m_wmTaskbarCreated && m_wmTaskbarCreated != 0)
        {
            HandleTaskbarCreated();
            return 0;
        }

        switch (msg)
        {
        case WM_APP_MONITOR_UPDATED:
            if (m_engine)
            {
                m_latestSnapshot = m_engine->GetSnapshot();
                RenderNow();
                UpdateTooltipText();
            }
            return 0;

        case WM_TIMER:
            if (wParam == kTimerPosCheck)
            {
                UpdateDpiIfChanged(false);
                AdjustPosition(false);
            }
            else if (wParam == kTimerResumeRefresh)
            {
                KillTimer(hwnd, kTimerResumeRefresh);
                if (m_engine)
                    m_engine->RequestRefreshAdapters();
            }
            return 0;

        case WM_PAINT:
        {
            PAINTSTRUCT ps{};
            BeginPaint(hwnd, &ps);
            EndPaint(hwnd, &ps);
            return 0;
        }

        case WM_ERASEBKGND:
            return 1;

        case WM_MOUSEMOVE:
            if (!m_mouseTracking)
            {
                TRACKMOUSEEVENT tme{};
                tme.cbSize = sizeof(tme);
                tme.dwFlags = TME_LEAVE;
                tme.hwndTrack = hwnd;
                if (TrackMouseEvent(&tme))
                {
                    m_mouseTracking = true;
                    if (m_engine)
                        m_engine->SetTooltipHovered(true);
                }
            }
            return 0;

        case WM_MOUSELEAVE:
            m_mouseTracking = false;
            if (m_engine)
                m_engine->SetTooltipHovered(false);
            return 0;

        case WM_LBUTTONDBLCLK:
            if (m_hostHwnd && IsWindow(m_hostHwnd))
                PostMessageW(m_hostHwnd, kMsgHostDblClick, 0, 0);
            return 0;

        case WM_RBUTTONUP:
        {
            if (m_tooltip && IsWindow(m_tooltip))
                SendMessageW(m_tooltip, TTM_POP, 0, 0);
            POINT pt{};
            GetCursorPos(&pt);
            if (m_hostHwnd && IsWindow(m_hostHwnd))
                PostMessageW(m_hostHwnd, kMsgHostShowMenu, static_cast<WPARAM>(pt.x), static_cast<LPARAM>(pt.y));
            return 0;
        }

        case WM_DPICHANGED:
            UpdateDpiIfChanged(true);
            return 0;

        case WM_DISPLAYCHANGE:
            UpdateDpiIfChanged(true);
            AdjustPosition(true);
            return 0;

        case WM_SETTINGCHANGE:
            HandleThemeChanged();
            return 0;

        case WM_POWERBROADCAST:
            if (wParam == PBT_APMRESUMESUSPEND)
            {
                SetTimer(hwnd, kTimerResumeRefresh, 5000, nullptr);
            }
            return TRUE;

        case WM_QUERYENDSESSION:
            HandleSessionEnding();
            return TRUE;

        case WM_NCDESTROY:
            // Triggered when parent Shell_TrayWnd exits during explorer.exe restart or on normal shutdown.
            // Clear stale handles so HandleTaskbarCreated() cleanly recreates everything.
            SetWindowLongPtrW(hwnd, GWLP_USERDATA, 0);
            if (m_hwnd.load(std::memory_order_acquire) == hwnd)
                m_hwnd.store(nullptr, std::memory_order_release);
            m_tooltip = nullptr;
            m_attached = false;
            m_mouseTracking = false;
            zeno::shared::TaskbarLayoutCoordinator::Instance().ClearMonitorRect();
            if (m_engine)
                m_engine->SetTooltipHovered(false);
            return DefWindowProcW(hwnd, msg, wParam, lParam);

        default:
            return DefWindowProcW(hwnd, msg, wParam, lParam);
        }
    }

    LRESULT CALLBACK TaskbarMonitor::WndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam)
    {
        TaskbarMonitor* self = nullptr;
        if (msg == WM_NCCREATE)
        {
            auto* cs = reinterpret_cast<CREATESTRUCTW*>(lParam);
            self = static_cast<TaskbarMonitor*>(cs->lpCreateParams);
            self->m_hwnd.store(hwnd, std::memory_order_release);
            SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
        }
        else
        {
            self = reinterpret_cast<TaskbarMonitor*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
        }

        if (self)
            return self->HandleMessage(msg, wParam, lParam);
        return DefWindowProcW(hwnd, msg, wParam, lParam);
    }
}

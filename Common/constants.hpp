#pragma once
#include "arch.h"
#include <cstdint>
#include <guiddef.h>

#include "util/null_terminated_string_view.hpp"

#pragma region App

// Mutex name for single-instance enforcement
static constexpr Util::null_terminated_wstring_view MUTEX_GUID = L"8D6E4A2C-7F19-4B83-A1C5-92E0F4B7D318";

// Event used to signal when the TAP is ready
static constexpr Util::null_terminated_wstring_view TAP_READY_EVENT = L"TTBTAP_Ready";

// Current version of the API used for IPC with the TAP
static constexpr std::uint32_t TAP_API_VERSION = 4;

// Tray icon GUID
static constexpr GUID TRAY_GUID = { 0x6B93C412, 0x8E51, 0x4A9D, { 0xB3, 0x24, 0x71, 0xD8, 0x4F, 0x62, 0xA9, 0x15 } };

// GUID of payload injected in Explorer
static constexpr GUID EXPLORER_PAYLOAD = { 0xF5E0B1A9, 0x9D5D, 0x4EB3, { 0x8F, 0x6D, 0x1F, 0x4D, 0x43, 0xD7, 0xCD, 0x0E } };

#pragma endregion

#pragma region Messages

// Message sent by explorer when the taskbar is created
static constexpr Util::null_terminated_wstring_view WM_TASKBARCREATED = L"TaskbarCreated";

// Sent by the hook to the worker when the taskbar is trying to change its composition attribute
static constexpr Util::null_terminated_wstring_view WM_TTBHOOKREQUESTREFRESH = L"TTBHook_RequestAttributeRefresh";

// Sent by the hook to the worker when Task View closes/opens
static constexpr Util::null_terminated_wstring_view WM_TTBHOOKTASKVIEWVISIBILITYCHANGE = L"TTBHook_TaskViewVisibilityChange";

// Sent by the worker to the hook to get the current Task View status
static constexpr Util::null_terminated_wstring_view WM_TTBHOOKISTASKVIEWOPENED = L"TTBHook_IsTaskViewOpened";

// Sent to the worker to force the taskbar to toggle to normal and back to the expected appearance
static constexpr Util::null_terminated_wstring_view WM_TTBFORCEREFRESHTASKBAR = L"TTB_ForceRefreshTaskbar";

// Sent by another instance of Zeno to signal that it was started while this instance is running.
static constexpr Util::null_terminated_wstring_view WM_TTBNEWINSTANCESTARTED = L"Zeno_NewInstanceStarted";

// Sent by the out-of-process --pick-exe helper to tell the running Zeno instance to reload TrafficMonitorLite.ini.
static constexpr Util::null_terminated_wstring_view WM_ZENO_RELOAD_MONITOR_CONFIG = L"Zeno_ReloadMonitorConfig";

// Hotkey IDs
static constexpr int RESET_STATE_GLOBAL_HOTKEY_ID = 2;

#pragma endregion

#pragma region Window classes

// Window class used by our host tray window
static constexpr Util::null_terminated_wstring_view TRAY_WINDOW = L"Zeno_HostWindow";

// Window class and title used by our attribute worker (shared with ExplorerHooks)
static constexpr Util::null_terminated_wstring_view TTB_WORKERWINDOW = L"TTB_WorkerWindow";

// Window class and title used by the Task View monitor
static constexpr Util::null_terminated_wstring_view TTBHOOK_TASKVIEWMONITOR = L"TTBHook_TaskViewMonitor";

// Window class for taskbar on primary monitor
static constexpr Util::null_terminated_wstring_view TASKBAR = L"Shell_TrayWnd";

// Window class for taskbars on other monitors
static constexpr Util::null_terminated_wstring_view SECONDARY_TASKBAR = L"Shell_SecondaryTrayWnd";

// Window class used by UWP
static constexpr Util::null_terminated_wstring_view CORE_WINDOW = L"Windows.UI.Core.CoreWindow";

#pragma endregion

#pragma region Other

// UTF-8 Byte Order Mark
static constexpr Util::null_terminated_string_view UTF8_BOM = "\xEF\xBB\xBF";

#pragma endregion

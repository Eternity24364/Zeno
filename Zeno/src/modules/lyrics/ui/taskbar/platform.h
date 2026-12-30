#pragma once
#include <windows.h>
#include <objbase.h>
#include <uiautomation.h>
#include <string>
#include <vector>

struct TaskbarDisplayInfo {
    HMONITOR monitor = nullptr;
    std::wstring deviceName;
    std::wstring displayName;
    RECT monitorRect{};
    HWND taskbarWindow = nullptr;
    bool primary = false;
    bool horizontalTaskbar = false;
};

std::vector<TaskbarDisplayInfo> enumerateTaskbarDisplays();

namespace taskbar_detail {

bool isTaskbarCenterAlign();
bool isValidTaskbarEdge(UINT edge);
UINT queryTaskbarEdge(HWND taskbar, const RECT& taskbarRect);
bool isVerticalTaskbarEdge(UINT edge);
int taskbarCrossPixels(const RECT& rect, UINT edge);
HWND findTrafficMonitorWnd(HWND taskbar);
void queryKugouTaskbarWindows(HWND taskbar, std::vector<RECT>& out);
void queryTaskbarButtonsUia(IUIAutomation* uia, HWND taskbar, std::vector<RECT>& out);

} // namespace taskbar_detail

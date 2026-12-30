#include "ui/app_icon.h"
#include "ids.h"
#include "model/display_types.h"
#include "resource.h"

#include <array>
#include <mutex>

namespace {

HICON loadIconSized(int resourceId, int cx, int cy) {
    return static_cast<HICON>(LoadImageW(
        GetModuleHandleW(nullptr), MAKEINTRESOURCEW(resourceId), IMAGE_ICON, cx, cy,
        LR_SHARED));
}

HICON loadIconDefault(int resourceId) {
    return static_cast<HICON>(LoadImageW(
        GetModuleHandleW(nullptr), MAKEINTRESOURCEW(resourceId), IMAGE_ICON, 0, 0,
        LR_DEFAULTSIZE | LR_SHARED));
}

std::array<HICON, 2> g_trayIcons{};
std::once_flag g_trayIconOnce;

HICON iconForTheme(bool dark) {
    std::call_once(g_trayIconOnce, [] {
        g_trayIcons[0] = loadIconDefault(IDI_APPICON_DARK);
        g_trayIcons[1] = loadIconDefault(IDI_APPICON_LIGHT);
    });
    return g_trayIcons[dark ? 0 : 1];
}

} // namespace

namespace app_icon {

HICON taskbarIcon() { return iconForTheme(querySystemTaskbarDark()); }
HICON windowIcon() { return loadIconDefault(IDI_MAINICON); }

void applyWindowIcon(HWND hwnd) {
    if (!hwnd || !IsWindow(hwnd))
        return;
    HICON bigIcon = loadIconSized(IDI_MAINICON, GetSystemMetrics(SM_CXICON), GetSystemMetrics(SM_CYICON));
    HICON smallIcon = loadIconSized(IDI_MAINICON, GetSystemMetrics(SM_CXSMICON), GetSystemMetrics(SM_CYSMICON));
    if (bigIcon)
        SendMessageW(hwnd, WM_SETICON, ICON_BIG, reinterpret_cast<LPARAM>(bigIcon));
    if (smallIcon)
        SendMessageW(hwnd, WM_SETICON, ICON_SMALL, reinterpret_cast<LPARAM>(smallIcon));
}

void applyTaskbarIcon(HWND hwnd) { applyWindowIcon(hwnd); }

} // namespace app_icon

#pragma once
#include <windows.h>
#include <array>
#include <cstdint>

inline constexpr wchar_t kDefaultUiFontFamily[] = L"Noto Sans SC";

enum class ThemePreference {
    Auto = 0,  // 跟随系统任务栏深浅色
    Light = 1, // 浅色背景（深色字）
    Dark = 2,  // 深色背景（浅色字）
};

enum class LyricFontStyle {
    Normal = 0,
    Bold = 1,
    Italic = 2,
    BoldItalic = 3,
};

enum class LyricAlignment {
    Left,
    Center,
    Right,
};

enum class TaskbarPlacementStatus {
    Unavailable,
    Safe,
    Compressed,
    Relocated,
    NoSpace,
    ForcedOverlap,
};

enum class TaskbarAnchorEdge {
    Start = 0,
    End = 1,
};

struct TaskbarAnchorSpec {
    int mode = 0; // 0 = 末区末端（默认），1 = 首区起始端，2 = 按比例匹配任意中间空闲区
    double ratio = 1.0;
    TaskbarAnchorEdge edge = TaskbarAnchorEdge::End;

    static constexpr TaskbarAnchorSpec outerEnd() { return {0, 1.0, TaskbarAnchorEdge::End}; }
    static constexpr TaskbarAnchorSpec outerStart() { return {1, 0.0, TaskbarAnchorEdge::Start}; }
    static constexpr TaskbarAnchorSpec relative(double anchorRatio, TaskbarAnchorEdge anchorEdge) {
        const double clamped =
            !(anchorRatio >= 0.0) ? 0.0 : (anchorRatio > 1.0 ? 1.0 : anchorRatio);
        return {2, clamped, anchorEdge};
    }

    bool operator==(const TaskbarAnchorSpec& other) const {
        if (mode != other.mode)
            return false;
        if (mode != 2)
            return true;
        if (edge != other.edge)
            return false;
        const double diff = ratio - other.ratio;
        return (diff < 0.0 ? -diff : diff) < 1e-4;
    }
};

struct TaskbarAnchorOption {
    TaskbarAnchorSpec spec;
    int spanIndex = 0;
    int spanCount = 1;
    bool spanHasBothEdges = false;
    bool vertical = false;
    bool active = false;

    bool operator==(const TaskbarAnchorOption&) const = default;
};

struct PauseHiddenContent {
    bool lyrics = true;
    bool cover = false;
    bool songInfo = false;
    bool any() const { return lyrics || cover || songInfo; }
    bool operator==(const PauseHiddenContent&) const = default;
};

using AlbumPalette = std::array<COLORREF, 4>;

enum class DisplayScene {
    NoPlayback,
    Searching,
    Lyrics,
    Message,
};

inline bool querySystemAppDark() {
    HKEY key = nullptr;
    if (RegOpenKeyExW(HKEY_CURRENT_USER,
                      L"Software\\Microsoft\\Windows\\CurrentVersion\\Themes\\Personalize", 0,
                      KEY_READ, &key) != ERROR_SUCCESS)
        return true;
    DWORD value = 0;
    DWORD size = sizeof(value);
    DWORD type = REG_DWORD;
    const LONG err = RegQueryValueExW(key, L"AppsUseLightTheme", nullptr, &type,
                                      reinterpret_cast<LPBYTE>(&value), &size);
    RegCloseKey(key);
    if (err != ERROR_SUCCESS || type != REG_DWORD)
        return true;
    return value == 0;
}

inline bool querySystemTaskbarDark() {
    HKEY key = nullptr;
    if (RegOpenKeyExW(HKEY_CURRENT_USER,
                      L"Software\\Microsoft\\Windows\\CurrentVersion\\Themes\\Personalize", 0,
                      KEY_READ, &key) != ERROR_SUCCESS)
        return querySystemAppDark();
    DWORD value = 0;
    DWORD size = sizeof(value);
    DWORD type = REG_DWORD;
    const LONG err = RegQueryValueExW(key, L"SystemUsesLightTheme", nullptr, &type,
                                      reinterpret_cast<LPBYTE>(&value), &size);
    RegCloseKey(key);
    if (err != ERROR_SUCCESS || type != REG_DWORD)
        return querySystemAppDark();
    return value == 0;
}

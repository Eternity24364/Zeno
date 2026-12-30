#pragma once

#include "settings/app_settings.h"
#include <windows.h>
#include <functional>
#include <memory>

// 极简原生 Win32 设置窗口：无自绘控件库与额外 GPU 设备链，零常驻开销。
class SettingsDialog {
public:
    struct Callbacks {
        std::function<void(const AppSettings&)> onChanged;
        std::function<bool()> getAutoStart;
        std::function<void(bool)> setAutoStart;
        std::function<void()> onOpenManualSearch;
    };

    SettingsDialog();
    ~SettingsDialog();

    void show(HINSTANCE inst, HWND owner, const AppSettings& current, Callbacks callbacks);
    void sync(const AppSettings& current);
    void close();
    HWND hwnd() const;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

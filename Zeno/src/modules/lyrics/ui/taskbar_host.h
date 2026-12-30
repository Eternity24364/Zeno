#pragma once

#include "lyric/lyric_types.h"
#include "media/smtc_monitor.h"
#include "model/display_types.h"
#include "settings/app_settings.h"
#include "ui/ui_dispatcher.h"

#include <windows.h>
#include <array>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

struct TaskbarFrame {
    bool sessionAlive = false;
    PlaybackStatus status = PlaybackStatus::Stopped;
    SmtcPlayerType player = SmtcPlayerType::Unknown;
    std::wstring title;
    std::wstring artist;
    int64_t durationMs = 0;
    int64_t positionMs = 0;
    uint64_t sampledAtMs = 0;
    bool lyricLoading = false;
    std::vector<LyricLine> lyrics;
    std::shared_ptr<const std::vector<uint8_t>> coverBytes;
    bool hasAlbumColor = false;
    COLORREF albumColor = RGB(49, 194, 124);
};

struct TaskbarPlaybackPatch {
    PlaybackStatus status = PlaybackStatus::Stopped;
    int64_t durationMs = 0;
    int64_t positionMs = 0;
    uint64_t sampledAtMs = 0;
};

// 极简任务栏内嵌宿主：独占专用 STA UI 线程，负责内嵌定位、自动避让、
// 圆形呼吸光晕封面、居中逐字液态填充歌词、底缘频谱带及三态低功耗生命周期。
class TaskbarHost {
public:
    static constexpr int kSpectrumBands = 12;

    TaskbarHost();
    ~TaskbarHost();

    TaskbarHost(const TaskbarHost&) = delete;
    TaskbarHost& operator=(const TaskbarHost&) = delete;

    bool create(HINSTANCE inst);
    void destroy();

    void applySettings(const AppSettings& settings);
    void applyFrame(TaskbarFrame frame);
    void applyPlaybackPatch(const TaskbarPlaybackPatch& patch);
    void setSpectrumReader(std::function<std::array<float, kSpectrumBands>()> reader);
    void setCoverClickCallback(std::function<void()> cb);
    void setContextMenuCallback(std::function<void(POINT)> cb);
    void setAnchorChangedCallback(std::function<void(TaskbarAnchorSpec)> cb);
    void onTaskbarCreated();
    void onMonitorRectChanged();
    void refreshTheme();
    void setDisplaySuspended(bool suspended);

private:
    struct Impl;
    std::unique_ptr<UiDispatcher> callbacks_;
    std::unique_ptr<UiThread> thread_;
    std::shared_ptr<Impl> impl_;
};

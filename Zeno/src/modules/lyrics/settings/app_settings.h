#pragma once

#include "media/smtc_monitor.h"
#include "model/display_types.h"
#include <nlohmann/json_fwd.hpp>
#include <string>

struct AppSettings {
    // 播放器监听开关：默认仅开启 QQ 音乐，其余关闭则不监听
    bool enableQQMusic = true;
    bool enableNetEase = false;
    bool enableSoda = false;
    bool enableSpotify = false;
    bool enableSaltPlayer = false;
    bool enableKuGou = false;
    bool enableGenericSmtc = false;
    bool kugouTimelinePluginEnabled = false;

    // 界面显示（仅任务栏内嵌：圆形呼吸光晕封面 + 居中液态填充歌词 + 底缘频谱带）
    bool enabled = true;
    bool showCover = true;           // 圆形呼吸光晕专辑封面
    bool doubleLineLyrics = false;   // 单行 / 双行平滑滚动歌词
    bool pauseCollapseLyrics = true; // 暂停 1.5s 后平滑收起歌词，仅留圆形封面装饰并停绘
    bool spectrumEnabled = true;     // 固化底缘频谱带
    bool followAlbumColor = false;   // 歌词与频谱跟随专辑主色（Oklab/APCA 自适应）
    bool useCustomColor = false;
    COLORREF customColor = RGB(255, 255, 255);
    ThemePreference themeMode = ThemePreference::Auto;

    // 字体
    std::wstring fontFamily = kDefaultUiFontFamily;
    float fontSize = 15.0f;
    bool fontBold = false;

    // 任务栏锚点、宽度比例（默认 100% = 原版 280 DIP，并随歌词内容自动调整）与防遮挡
    int embeddedWidthPercent = 100;
    TaskbarAnchorSpec taskbarAnchor = TaskbarAnchorSpec::outerEnd();
    bool allowOverlap = false;

    SmtcSelectionConfig toSmtcSelectionConfig() const;
    void readJson(const nlohmann::json& doc);
    nlohmann::json toJson() const;

    bool operator==(const AppSettings&) const = default;
};

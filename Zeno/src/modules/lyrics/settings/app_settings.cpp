#include "settings/app_settings.h"
#include "util/text_encoding.h"

#include <nlohmann/json.hpp>
#include <algorithm>

SmtcSelectionConfig AppSettings::toSmtcSelectionConfig() const {
    SmtcSelectionConfig cfg;
    uint32_t mask = 0;
    if (enableQQMusic)
        mask |= smtcPlayerBit(SmtcPlayerType::QQMusic);
    if (enableNetEase)
        mask |= smtcPlayerBit(SmtcPlayerType::NetEase);
    if (enableSoda)
        mask |= smtcPlayerBit(SmtcPlayerType::Soda);
    if (enableSpotify)
        mask |= smtcPlayerBit(SmtcPlayerType::Spotify);
    if (enableSaltPlayer)
        mask |= smtcPlayerBit(SmtcPlayerType::SaltPlayer);
    if (enableKuGou)
        mask |= smtcPlayerBit(SmtcPlayerType::KuGou);
    if (enableGenericSmtc)
        mask |= smtcPlayerBit(SmtcPlayerType::Generic);
    cfg.enabledPlayersMask = mask;
    cfg.genericFilter.enabled = enableGenericSmtc;
    cfg.genericFilter.mode = GenericSmtcFilterMode::All;
    return cfg;
}

void AppSettings::readJson(const nlohmann::json& doc) {
    if (!doc.is_object())
        return;
    auto getBool = [&](const char* k, bool& dst) {
        if (auto it = doc.find(k); it != doc.end() && it->is_boolean())
            dst = it->get<bool>();
    };
    getBool("enableQQMusic", enableQQMusic);
    getBool("enableNetEase", enableNetEase);
    getBool("enableSoda", enableSoda);
    getBool("enableSpotify", enableSpotify);
    getBool("enableSaltPlayer", enableSaltPlayer);
    getBool("enableKuGou", enableKuGou);
    getBool("enableGenericSmtc", enableGenericSmtc);
    getBool("kugouTimelinePluginEnabled", kugouTimelinePluginEnabled);

    getBool("enabled", enabled);
    getBool("showCover", showCover);
    getBool("doubleLineLyrics", doubleLineLyrics);
    getBool("pauseCollapseLyrics", pauseCollapseLyrics);
    getBool("spectrumEnabled", spectrumEnabled);
    getBool("followAlbumColor", followAlbumColor);
    getBool("useCustomColor", useCustomColor);
    getBool("fontBold", fontBold);
    getBool("allowOverlap", allowOverlap);

    if (auto it = doc.find("customColor"); it != doc.end() && it->is_number_unsigned())
        customColor = static_cast<COLORREF>(it->get<uint32_t>());
    if (auto it = doc.find("themeMode"); it != doc.end() && it->is_number_integer()) {
        const int v = std::clamp(it->get<int>(), 0, 2);
        themeMode = static_cast<ThemePreference>(v);
    }
    if (auto it = doc.find("fontFamily"); it != doc.end() && it->is_string()) {
        std::wstring fam = text_encoding::toWide(it->get<std::string>());
        if (!fam.empty())
            fontFamily = std::move(fam);
    }
    if (auto it = doc.find("fontSize"); it != doc.end() && it->is_number())
        fontSize = std::clamp(it->get<float>(), 10.0f, 26.0f);

    if (auto it = doc.find("embeddedWidthPercent"); it != doc.end() && it->is_number_integer())
        embeddedWidthPercent = std::clamp(it->get<int>(), 60, 200);
    if (auto it = doc.find("anchorMode"); it != doc.end() && it->is_number_integer())
        taskbarAnchor.mode = std::clamp(it->get<int>(), 0, 2);
    if (auto it = doc.find("anchorRatio"); it != doc.end() && it->is_number())
        taskbarAnchor.ratio = std::clamp(it->get<double>(), 0.0, 1.0);
    if (auto it = doc.find("anchorEdge"); it != doc.end() && it->is_number_integer())
        taskbarAnchor.edge = it->get<int>() == 0 ? TaskbarAnchorEdge::Start : TaskbarAnchorEdge::End;
}

nlohmann::json AppSettings::toJson() const {
    return nlohmann::json{
        {"enableQQMusic", enableQQMusic},
        {"enableNetEase", enableNetEase},
        {"enableSoda", enableSoda},
        {"enableSpotify", enableSpotify},
        {"enableSaltPlayer", enableSaltPlayer},
        {"enableKuGou", enableKuGou},
        {"enableGenericSmtc", enableGenericSmtc},
        {"kugouTimelinePluginEnabled", kugouTimelinePluginEnabled},
        {"enabled", enabled},
        {"showCover", showCover},
        {"doubleLineLyrics", doubleLineLyrics},
        {"pauseCollapseLyrics", pauseCollapseLyrics},
        {"spectrumEnabled", spectrumEnabled},
        {"followAlbumColor", followAlbumColor},
        {"useCustomColor", useCustomColor},
        {"customColor", static_cast<uint32_t>(customColor)},
        {"themeMode", static_cast<int>(themeMode)},
        {"fontFamily", text_encoding::toUtf8(fontFamily)},
        {"fontSize", fontSize},
        {"fontBold", fontBold},
        {"embeddedWidthPercent", embeddedWidthPercent},
        {"anchorMode", taskbarAnchor.mode},
        {"anchorRatio", taskbarAnchor.ratio},
        {"anchorEdge", taskbarAnchor.edge == TaskbarAnchorEdge::Start ? 0 : 1},
        {"allowOverlap", allowOverlap},
    };
}

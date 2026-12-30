#pragma once

#include "media/audio_target.h"
#include "media/generic_smtc_filter.h"
#include "media/kugou_timeline_types.h"

#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

enum class PlaybackStatus { Stopped, Playing, Paused, Other };

enum class SmtcPlayerType { Unknown, QQMusic, NetEase, Soda, Spotify, SaltPlayer, KuGou, Generic };

inline constexpr uint32_t smtcPlayerBit(SmtcPlayerType player) noexcept {
    return 1u << static_cast<unsigned>(player);
}

struct SmtcSnapshot {
    uint64_t sessionGeneration = 0;
    SmtcPlayerType player = SmtcPlayerType::Unknown;
    std::wstring title;
    std::wstring artist;
    std::wstring album;
    std::wstring albumArtist;
    std::wstring neteaseSongId;
    std::wstring sourceAppUserModelId;
    bool enhancedSmtc = false;
    int64_t durationMs = 0;
    int64_t positionMs = 0;
    int64_t anchorUtcMs = 0;
    uint64_t sampledAtMs = 0;
    bool timelineStale = false;
    PlaybackStatus status = PlaybackStatus::Stopped;
    bool sessionAlive = false;
    std::shared_ptr<const std::vector<uint8_t>> thumbnail;
    bool canPrev = false;
    bool canPlayPause = false;
    bool canNext = false;
    bool canSeek = false;
    bool canRepeat = false;
    bool canSwitchSource = false;
    int repeatMode = 0;
    bool shuffle = false;

    int playMode() const {
        if (shuffle)
            return 3;
        if (repeatMode == 2)
            return 1;
        if (repeatMode == 1)
            return 2;
        return 0;
    }
    static constexpr int nextPlayMode(int mode) noexcept {
        return mode == 2 ? 3 : (mode == 3 ? 0 : 2);
    }

    bool sameExceptTimeline(const SmtcSnapshot& other) const {
        return sessionGeneration == other.sessionGeneration && player == other.player &&
               title == other.title && artist == other.artist && album == other.album &&
               albumArtist == other.albumArtist && neteaseSongId == other.neteaseSongId &&
               sourceAppUserModelId == other.sourceAppUserModelId &&
               enhancedSmtc == other.enhancedSmtc && durationMs == other.durationMs &&
               timelineStale == other.timelineStale && status == other.status &&
               sessionAlive == other.sessionAlive && thumbnail == other.thumbnail &&
               canPrev == other.canPrev && canPlayPause == other.canPlayPause &&
               canNext == other.canNext && canSeek == other.canSeek &&
               canRepeat == other.canRepeat && canSwitchSource == other.canSwitchSource &&
               repeatMode == other.repeatMode && shuffle == other.shuffle;
    }
};

struct SmtcPlaybackSource {
    std::wstring appUserModelId;
    SmtcPlayerType player;
};

struct SmtcSourceSelection {
    std::vector<SmtcPlaybackSource> available;
    std::wstring preferredAppUserModelId;
};

struct SmtcSelectionConfig {
    // 默认仅开启 QQ 音乐监听；其余播放器关闭即不识别、不挂载。
    uint32_t enabledPlayersMask = smtcPlayerBit(SmtcPlayerType::QQMusic);
    GenericSmtcFilterConfig genericFilter;
    std::vector<std::wstring> highPrioritySources;

    bool isPlayerEnabled(SmtcPlayerType player) const noexcept {
        if (player == SmtcPlayerType::Unknown)
            return false;
        if (player == SmtcPlayerType::Generic)
            return genericFilter.enabled && ((enabledPlayersMask & smtcPlayerBit(player)) != 0);
        return (enabledPlayersMask & smtcPlayerBit(player)) != 0;
    }
};

// 单进程内独立 MTA 后台线程监听系统媒体会话（带异步超时取消与 try/catch 隔离）。
class SmtcMonitor {
public:
    using ChangeCallback = std::function<void()>;

    SmtcMonitor();
    ~SmtcMonitor();

    SmtcMonitor(const SmtcMonitor&) = delete;
    SmtcMonitor& operator=(const SmtcMonitor&) = delete;

    void start(ChangeCallback onChange, ChangeCallback onKugouTimelineStatus = {});
    void stop();
    void setSelectionConfig(SmtcSelectionConfig config);
    void setKugouTimelinePlugin(std::wstring executablePath);
    KugouTimelineState kugouTimelineState() const;
    SmtcSourceSelection sourceSelection() const;
    void selectSource(std::wstring appUserModelId);
    SmtcSnapshot snapshot() const;

    void playPause(uint64_t sessionGeneration);
    void seek(uint64_t sessionGeneration, int64_t positionMs);
    void skipNext(uint64_t sessionGeneration);
    void skipPrevious(uint64_t sessionGeneration);

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

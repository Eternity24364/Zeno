#pragma once

#include "media/generic_smtc_filter.h"
#include "media/kugou_timeline_types.h"
#include "media/smtc/smtc_player_adapter.h"

#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

namespace smtc_events {

enum class ControlAction : uint8_t { PlayPause, SkipNext, SkipPrevious, Seek };

struct ControlCommand {
    ControlAction action = ControlAction::PlayPause;
    uint64_t hostSession = 0;
    int64_t positionMs = 0;
    SmtcPlayerType player = SmtcPlayerType::Unknown;
    PlaybackStatus status = PlaybackStatus::Stopped;
    bool canPrev = false;
    bool canPlayPause = false;
    bool canNext = false;
};

struct ThumbnailRequest {
    uint64_t generation = 0;
    std::wstring source;
    std::wstring title;
    std::wstring artist;
    std::wstring album;
};

struct SessionAttached {
    uint64_t hostSession = 0;
    bool alive = false;
};

struct PlaybackReport {
    uint64_t hostSession = 0;
    int64_t readUtcMs = 0;
    smtc::PlaybackSample playback;
    smtc::TimelineSample timeline;
};

struct FullReport {
    uint64_t hostSession = 0;
    int64_t readUtcMs = 0;
    smtc::SmtcSessionIdentity identity;
    bool mediaPropertiesChanged = false;
    bool metadataRead = false;
    bool metadataFieldsRead = false;
    std::wstring title;
    std::wstring artist;
    std::wstring album;
    std::wstring albumArtist;
    bool hasNeteaseSongId = false;
    std::wstring neteaseSongId;
    bool samplesRead = false;
    smtc::TimelineSample timeline;
    smtc::PlaybackSample playback;
    bool playbackInfoPresent = false;
};

enum class ThumbnailOutcome : uint8_t { Missing, Failed, Loaded };

struct ThumbnailResult {
    uint64_t generation = 0;
    uint64_t sequence = 0;
    ThumbnailOutcome outcome = ThumbnailOutcome::Missing;
    std::shared_ptr<const std::vector<uint8_t>> bytes;
};

struct HostCallbacks {
    std::function<void(const SessionAttached&)> onSessionAttached;
    std::function<void(const PlaybackReport&)> onPlaybackReport;
    std::function<void(const FullReport&)> onFullReport;
    std::function<void(SmtcSourceSelection)> onSourceList;
    std::function<void(const ThumbnailResult&)> onThumbnail;
    std::function<void(KugouTimelineState)> onKugouTimelineStatus;
};

} // namespace smtc_events

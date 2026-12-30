#pragma once

#include "lyric/cover_provider.h"
#include "lyric/lyric_provider.h"
#include "media/smtc_monitor.h"
#include "model/display_types.h"

#include <windows.h>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

enum class CoverSource { None, Smtc, QqApi, NeteaseApi, MusicBrainz };

struct CoverPayload {
    std::wstring key;
    uint64_t requestGeneration = 0;
    CoverSource source = CoverSource::Smtc;
    std::shared_ptr<const std::vector<uint8_t>> cover;
};

struct QqCoverInfoPayload {
    std::wstring key;
    uint64_t requestGeneration = 0;
    std::wstring albummid;
};

struct LyricPayload {
    std::wstring key;
    uint64_t requestGeneration = 0;
    LyricResult result;
};

struct PlaybackState {
    std::wstring currentKey;
    std::wstring currentTitle;
    std::wstring currentArtist;
    int64_t currentDurationMs = 0;
    PlaybackStatus lastStatus = PlaybackStatus::Stopped;
    SmtcPlayerType lastPlayer = SmtcPlayerType::Unknown;
    bool lyricLoading = false;
    bool lyricDebounceArmed = false;
    ULONGLONG lyricDebounceDeadline = 0;
    bool lyricRequestStale = false;
    std::vector<LyricLine> currentLyrics;
    SongInfo currentLyricInfo;
    uint64_t requestGeneration = 0;
    uint64_t songIdentityGeneration = 0;
    std::shared_ptr<const std::vector<uint8_t>> lastSmtcThumbnail;
    bool hasAlbumColor = false;
    bool hasRetainedAlbumColor = false;
    COLORREF albumColor = RGB(49, 194, 124);
    std::shared_ptr<const std::vector<uint8_t>> lastCover;
    CoverSource lastCoverSource = CoverSource::None;
    bool coverDownloadInFlight = false;
    bool qqCoverSearchInFlight = false;
    bool triedQqCover = false;
    bool triedNeteaseCover = false;
    bool triedMusicBrainzCover = false;
};

struct TrackChange {
    bool trackChanged = false;
    bool durationOnly = false;
    bool songIdentityChanged = false;
};

class PlaybackController {
public:
    static constexpr UINT kMsgLyricReady = WM_APP + 101;
    static constexpr UINT kMsgCoverReady = WM_APP + 102;
    static constexpr UINT kMsgQqCoverInfoReady = WM_APP + 103;
    static constexpr UINT_PTR kTimerLyricDebounce = 3;

    PlaybackController(std::function<SmtcSnapshot()> snapshot,
                       std::function<void(const SmtcSnapshot&, bool lyricsChanged, bool coverChanged)>
                           onUpdated);
    ~PlaybackController();

    const PlaybackState& state() const { return state_; }
    LyricProvider& lyricProvider() { return provider_; }
    CoverProvider& coverProvider() { return coverProvider_; }

    void setMessageWindow(HWND hwnd) { messageHwnd_ = hwnd; }
    TrackChange updateTrack(const SmtcSnapshot& snap);
    void closeSession();
    void applyManualLyrics(LyricResult result, const SmtcSnapshot& snap);
    void startLyricRequest(const SmtcSnapshot& snap);
    void cancelLyricDebounce();
    void onLyricDebounce();
    void onLyricReady(std::unique_ptr<LyricPayload> payload);
    void onQqCoverInfoReady(std::unique_ptr<QqCoverInfoPayload> payload);
    void onCoverReady(std::unique_ptr<CoverPayload> payload);

private:
    void requestFallbackCover(const SmtcSnapshot& snap, const std::wstring& key, uint64_t gen,
                              const std::wstring& qqAlbummid);
    void tryNextFallbackCover(const SmtcSnapshot& snap);
    void updateAlbumColorFromCover();

    PlaybackState state_;
    LyricProvider provider_;
    CoverProvider coverProvider_;
    std::function<SmtcSnapshot()> snapshotFn_;
    std::function<void(const SmtcSnapshot&, bool, bool)> onUpdated_;
    HWND messageHwnd_ = nullptr;
};

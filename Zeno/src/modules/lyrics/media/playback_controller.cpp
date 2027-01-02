#include "media/playback_controller.h"

#include "lyric/word_timing.h"
#include "media/player_source.h"
#include "media/track_identity.h"
#include "util/dominant_color.h"

#include <spdlog/spdlog.h>

#include <algorithm>
#include <utility>

namespace {

constexpr UINT kQqDebounceMs = 220;
constexpr UINT kSaltDebounceMs = 280;
constexpr ULONGLONG kMaxDebounceWaitMs = 900;

bool isUsableAlbumMid(const std::wstring& mid) {
    return !mid.empty() && mid.find_first_not_of(L'0') != std::wstring::npos;
}

} // namespace

PlaybackController::PlaybackController(
    std::function<SmtcSnapshot()> snapshot,
    std::function<void(const SmtcSnapshot&, bool, bool)> onUpdated)
    : snapshotFn_(std::move(snapshot)), onUpdated_(std::move(onUpdated)) {}

PlaybackController::~PlaybackController() { cancelLyricDebounce(); }

void PlaybackController::cancelLyricDebounce() {
    if (state_.lyricDebounceArmed && messageHwnd_)
        KillTimer(messageHwnd_, kTimerLyricDebounce);
    state_.lyricDebounceArmed = false;
    state_.lyricDebounceDeadline = 0;
}

void PlaybackController::closeSession() {
    cancelLyricDebounce();
    ++state_.requestGeneration;
    ++state_.songIdentityGeneration;
    state_.currentKey.clear();
    state_.currentTitle.clear();
    state_.currentArtist.clear();
    state_.currentDurationMs = 0;
    state_.lastStatus = PlaybackStatus::Stopped;
    state_.lastPlayer = SmtcPlayerType::Unknown;
    state_.lyricLoading = false;
    state_.lyricRequestStale = false;
    state_.currentLyrics.clear();
    state_.currentLyricInfo = {};
    state_.lastSmtcThumbnail.reset();
    state_.lastCover.reset();
    state_.lastCoverSource = CoverSource::None;
    state_.coverDownloadInFlight = false;
    state_.qqCoverSearchInFlight = false;
    state_.triedQqCover = false;
    state_.triedNeteaseCover = false;
    state_.triedMusicBrainzCover = false;
    state_.hasAlbumColor = false;
    state_.hasRetainedAlbumColor = false;
}

void PlaybackController::updateAlbumColorFromCover() {
    if (!state_.lastCover || state_.lastCover->empty()) {
        state_.hasAlbumColor = false;
        return;
    }
    if (auto colors = extractAlbumColors(*state_.lastCover)) {
        state_.albumColor = colors->dominant;
        state_.hasAlbumColor = true;
        state_.hasRetainedAlbumColor = true;
    }
}

TrackChange PlaybackController::updateTrack(const SmtcSnapshot& snap) {
    TrackChange change;
    if (!snap.sessionAlive)
        return change;

    const std::wstring key = makeTrackKey(snap);
    const bool sameSongIdentity = !state_.currentKey.empty() &&
                                  state_.lastPlayer == snap.player &&
                                  state_.currentTitle == snap.title &&
                                  state_.currentArtist == snap.artist;
    change.trackChanged = key != state_.currentKey;
    change.durationOnly = change.trackChanged && sameSongIdentity;
    change.songIdentityChanged = change.trackChanged && !change.durationOnly;

    if (snap.thumbnail != state_.lastSmtcThumbnail) {
        state_.lastSmtcThumbnail = snap.thumbnail;
        if (snap.thumbnail && !snap.thumbnail->empty()) {
            state_.lastCover = snap.thumbnail;
            state_.lastCoverSource = CoverSource::Smtc;
            updateAlbumColorFromCover();
        }
    }

    if (change.trackChanged) {
        const bool needDebounce =
            (snap.player == SmtcPlayerType::QQMusic ||
             snap.player == SmtcPlayerType::SaltPlayer) &&
            (snap.timelineStale || snap.title.empty());

        ++state_.requestGeneration;
        state_.currentKey = key;
        state_.currentTitle = snap.title;
        state_.currentArtist = snap.artist;
        state_.currentDurationMs = snap.durationMs;
        state_.lastPlayer = snap.player;

        if (change.songIdentityChanged) {
            ++state_.songIdentityGeneration;
            state_.currentLyrics.clear();
            state_.currentLyricInfo = {};
            state_.hasAlbumColor = false;
            state_.coverDownloadInFlight = false;
            state_.qqCoverSearchInFlight = false;
            state_.triedQqCover = false;
            state_.triedNeteaseCover = false;
            state_.triedMusicBrainzCover = false;
            if (!snap.thumbnail || snap.thumbnail->empty()) {
                state_.lastCover.reset();
                state_.lastCoverSource = CoverSource::None;
            }
        }

        if (needDebounce && messageHwnd_) {
            const ULONGLONG now = GetTickCount64();
            if (!state_.lyricDebounceArmed)
                state_.lyricDebounceDeadline = now + kMaxDebounceWaitMs;
            if (now < state_.lyricDebounceDeadline) {
                state_.lyricDebounceArmed = true;
                state_.lyricLoading = true;
                SetTimer(messageHwnd_, kTimerLyricDebounce,
                         snap.player == SmtcPlayerType::QQMusic ? kQqDebounceMs : kSaltDebounceMs,
                         nullptr);
                return change;
            }
        }

        cancelLyricDebounce();
        startLyricRequest(snap);
    } else if (state_.lyricRequestStale && !snap.timelineStale && !snap.title.empty()) {
        ++state_.requestGeneration;
        startLyricRequest(snap);
    }

    state_.lastStatus = snap.status;
    return change;
}

void PlaybackController::onLyricDebounce() {
    cancelLyricDebounce();
    if (!snapshotFn_)
        return;
    const SmtcSnapshot snap = snapshotFn_();
    if (!snap.sessionAlive)
        return;
    if ((snap.timelineStale || snap.title.empty()) &&
        GetTickCount64() < state_.lyricDebounceDeadline && messageHwnd_) {
        state_.lyricDebounceArmed = true;
        SetTimer(messageHwnd_, kTimerLyricDebounce, 150, nullptr);
        return;
    }
    startLyricRequest(snap);
}

void PlaybackController::startLyricRequest(const SmtcSnapshot& snap) {
    if (!snap.sessionAlive || snap.title.empty()) {
        state_.lyricLoading = false;
        return;
    }
    state_.lyricLoading = true;
    state_.lyricRequestStale = snap.timelineStale;
    const std::wstring key = state_.currentKey;
    const uint64_t gen = state_.requestGeneration;
    HWND hwnd = messageHwnd_;
    auto cb = [hwnd, key, gen](LyricResult res) {
        if (!hwnd)
            return;
        auto* payload = new LyricPayload{key, gen, std::move(res)};
        if (!PostMessageW(hwnd, kMsgLyricReady, 0, reinterpret_cast<LPARAM>(payload)))
            delete payload;
    };

    if (snap.player == SmtcPlayerType::NetEase) {
        provider_.requestNeteaseAsync(snap.neteaseSongId, snap.title, snap.artist, snap.album,
                                      snap.durationMs, std::move(cb));
    } else if (snap.player == SmtcPlayerType::Soda) {
        provider_.requestSodaAsync(snap.title, snap.artist, snap.album, snap.durationMs,
                                   std::move(cb));
    } else {
        LyricProvider::RequestSource src = LyricProvider::RequestSource::Default;
        if (snap.player == SmtcPlayerType::Spotify)
            src = LyricProvider::RequestSource::Spotify;
        else if (snap.player == SmtcPlayerType::SaltPlayer)
            src = LyricProvider::RequestSource::SaltPlayer;
        else if (snap.player == SmtcPlayerType::KuGou)
            src = LyricProvider::RequestSource::KuGou;
        else if (snap.player == SmtcPlayerType::Generic)
            src = LyricProvider::RequestSource::Generic;
        provider_.requestAsync(snap.title, snap.artist, snap.durationMs, std::move(cb), src,
                               snap.album);
    }

    // 若无 SMTC 缩略图，仅已知 neteaseSongId 的网易云场景立即直连拉封面；
    // 其余来源延后至 onLyricReady() 复用歌词带回的 albummid/neteaseSongId，消除并发重复 QQ 搜索。
    if ((!state_.lastCover || state_.lastCover->empty()) &&
        !state_.coverDownloadInFlight && !state_.qqCoverSearchInFlight &&
        snap.player == SmtcPlayerType::NetEase && !snap.neteaseSongId.empty() &&
        !state_.triedNeteaseCover) {
        requestFallbackCover(snap, key, state_.songIdentityGeneration, {});
    }
}

void PlaybackController::requestFallbackCover(const SmtcSnapshot& snap, const std::wstring& key,
                                              uint64_t gen, const std::wstring& qqAlbummid) {
    if (!messageHwnd_)
        return;
    HWND hwnd = messageHwnd_;
    auto postCover = [hwnd, key, gen](CoverSource src,
                                      std::shared_ptr<const std::vector<uint8_t>> bytes) {
        auto* payload = new CoverPayload{key, gen, src, std::move(bytes)};
        if (!PostMessageW(hwnd, kMsgCoverReady, 0, reinterpret_cast<LPARAM>(payload)))
            delete payload;
    };

    if (isUsableAlbumMid(qqAlbummid)) {
        state_.triedQqCover = true;
        state_.coverDownloadInFlight = true;
        coverProvider_.requestAsync(qqAlbummid,
                                    [postCover](auto bytes) { postCover(CoverSource::QqApi, bytes); });
        return;
    }
    if (snap.player == SmtcPlayerType::NetEase && !snap.neteaseSongId.empty() &&
        !state_.triedNeteaseCover) {
        state_.triedNeteaseCover = true;
        state_.coverDownloadInFlight = true;
        coverProvider_.requestNeteaseAsync(
            snap.neteaseSongId,
            [postCover](auto bytes) { postCover(CoverSource::NeteaseApi, bytes); });
        return;
    }
    if (!snap.title.empty() && !state_.triedQqCover && !state_.qqCoverSearchInFlight) {
        state_.qqCoverSearchInFlight = true;
        provider_.requestQqSongInfoAsync(
            snap.title, snap.artist, snap.durationMs,
            [hwnd, key, gen](const SongInfo& info) {
                auto* payload = new QqCoverInfoPayload{key, gen, info.albummid};
                if (!PostMessageW(hwnd, kMsgQqCoverInfoReady, 0,
                                  reinterpret_cast<LPARAM>(payload)))
                    delete payload;
            },
            snap.album);
    }
}

void PlaybackController::tryNextFallbackCover(const SmtcSnapshot& snap) {
    if (!messageHwnd_ || !snap.sessionAlive || (state_.lastCover && !state_.lastCover->empty()) ||
        state_.coverDownloadInFlight)
        return;

    HWND hwnd = messageHwnd_;
    const std::wstring key = state_.currentKey;
    const uint64_t gen = state_.songIdentityGeneration;
    auto postCover = [hwnd, key, gen](CoverSource src,
                                      std::shared_ptr<const std::vector<uint8_t>> bytes) {
        auto* payload = new CoverPayload{key, gen, src, std::move(bytes)};
        if (!PostMessageW(hwnd, kMsgCoverReady, 0, reinterpret_cast<LPARAM>(payload)))
            delete payload;
    };

    if (!state_.triedQqCover && isUsableAlbumMid(state_.currentLyricInfo.albummid)) {
        state_.triedQqCover = true;
        state_.coverDownloadInFlight = true;
        coverProvider_.requestAsync(
            state_.currentLyricInfo.albummid,
            [postCover](auto bytes) { postCover(CoverSource::QqApi, bytes); });
        return;
    }

    if (!state_.triedNeteaseCover) {
        state_.triedNeteaseCover = true;
        const std::wstring& neteaseId = !snap.neteaseSongId.empty()
                                            ? snap.neteaseSongId
                                            : state_.currentLyricInfo.neteaseSongId;
        if (!neteaseId.empty()) {
            state_.coverDownloadInFlight = true;
            coverProvider_.requestNeteaseAsync(
                neteaseId, [postCover](auto bytes) { postCover(CoverSource::NeteaseApi, bytes); });
            return;
        }
        if (!snap.title.empty()) {
            state_.coverDownloadInFlight = true;
            coverProvider_.requestNeteaseByMetadataAsync(
                snap.title, snap.artist, snap.album, snap.durationMs,
                [postCover](auto bytes) { postCover(CoverSource::NeteaseApi, bytes); });
            return;
        }
    }

    if (!state_.triedMusicBrainzCover && !snap.album.empty() &&
        (!snap.albumArtist.empty() || !snap.artist.empty())) {
        state_.triedMusicBrainzCover = true;
        state_.coverDownloadInFlight = true;
        coverProvider_.requestMusicBrainzAsync(
            snap.album, snap.albumArtist.empty() ? snap.artist : snap.albumArtist,
            [postCover](auto bytes) { postCover(CoverSource::MusicBrainz, bytes); });
        return;
    }

    if (!snap.title.empty()) {
        spdlog::warn(L"[Lyrics][Cover] All cover sources exhausted for '{}' - '{}'",
                     snap.title, snap.artist);
    }
}

void PlaybackController::onLyricReady(std::unique_ptr<LyricPayload> payload) {
    if (!payload || payload->requestGeneration != state_.requestGeneration ||
        payload->key != state_.currentKey)
        return;
    state_.lyricLoading = false;
    if (payload->result.ok) {
        lyric_timing::repairWordTimings(payload->result.lines);
        state_.currentLyrics = std::move(payload->result.lines);
        state_.currentLyricInfo = std::move(payload->result.info);
    } else {
        state_.currentLyrics.clear();
        state_.currentLyricInfo = {};
    }
    if (!snapshotFn_)
        return;
    const SmtcSnapshot snap = snapshotFn_();
    if (snap.sessionAlive && (!state_.lastCover || state_.lastCover->empty()) &&
        !state_.coverDownloadInFlight && !state_.qqCoverSearchInFlight) {
        if (!state_.triedQqCover && isUsableAlbumMid(state_.currentLyricInfo.albummid)) {
            requestFallbackCover(snap, state_.currentKey, state_.songIdentityGeneration,
                                 state_.currentLyricInfo.albummid);
        } else if (!state_.triedNeteaseCover && !state_.currentLyricInfo.neteaseSongId.empty()) {
            tryNextFallbackCover(snap);
        } else if (!state_.triedQqCover) {
            requestFallbackCover(snap, state_.currentKey, state_.songIdentityGeneration, {});
        } else if (!state_.triedNeteaseCover || !state_.triedMusicBrainzCover) {
            tryNextFallbackCover(snap);
        }
    }
    if (onUpdated_)
        onUpdated_(snap, true, false);
}

void PlaybackController::onQqCoverInfoReady(std::unique_ptr<QqCoverInfoPayload> payload) {
    if (!payload || payload->requestGeneration != state_.songIdentityGeneration)
        return;
    state_.qqCoverSearchInFlight = false;
    if (state_.lastCover && !state_.lastCover->empty())
        return;
    // 若歌词回调已抢先发起了在途封面下载，切勿覆写 CoverProvider generation 导致其被取消；
    // 先暂存查到的 albummid，万一当前在途下载失败，后续兜底链还能继续使用它。
    if (state_.coverDownloadInFlight) {
        if (!isUsableAlbumMid(state_.currentLyricInfo.albummid) &&
            isUsableAlbumMid(payload->albummid)) {
            state_.currentLyricInfo.albummid = payload->albummid;
        }
        return;
    }
    if (!snapshotFn_)
        return;
    const SmtcSnapshot snap = snapshotFn_();
    if (!state_.triedQqCover && isUsableAlbumMid(payload->albummid)) {
        requestFallbackCover(snap, state_.currentKey, state_.songIdentityGeneration, payload->albummid);
    } else {
        state_.triedQqCover = true;
        tryNextFallbackCover(snap);
    }
}

void PlaybackController::onCoverReady(std::unique_ptr<CoverPayload> payload) {
    if (!payload || payload->requestGeneration != state_.songIdentityGeneration)
        return;
    state_.coverDownloadInFlight = false;
    if (!payload->cover || payload->cover->empty()) {
        if (snapshotFn_)
            tryNextFallbackCover(snapshotFn_());
        return;
    }
    if (state_.lastCoverSource == CoverSource::Smtc && state_.lastCover &&
        !state_.lastCover->empty())
        return;
    state_.lastCover = std::move(payload->cover);
    state_.lastCoverSource = payload->source;
    updateAlbumColorFromCover();
    if (onUpdated_ && snapshotFn_)
        onUpdated_(snapshotFn_(), false, true);
}

void PlaybackController::applyManualLyrics(LyricResult result, const SmtcSnapshot& snap) {
    if (!result.ok || result.lines.empty())
        return;
    lyric_timing::repairWordTimings(result.lines);
    provider_.setManualOverride(snap.title, snap.artist, snap.durationMs, result.lines,
                                result.info, snap.player, snap.album);
    state_.lyricLoading = false;
    state_.currentLyrics = std::move(result.lines);
    state_.currentLyricInfo = std::move(result.info);
    if (onUpdated_)
        onUpdated_(snap, true, false);
}

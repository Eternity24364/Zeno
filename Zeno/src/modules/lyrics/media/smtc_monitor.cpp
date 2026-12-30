#include "media/smtc_monitor.h"
#include "media/player_source.h"
#include "media/smtc/kugou_smtc_adapter.h"
#include "media/smtc/netease_smtc_adapter.h"
#include "media/smtc/qq_music_smtc_adapter.h"
#include "media/smtc/sampled_smtc_adapter.h"
#include "media/smtc/smtc_common.h"
#include "media/smtc_host.h"
#include "logging/ui_timing.h"

#include <algorithm>
#include <cwchar>
#include <memory>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

struct SmtcMonitor::Impl {
    mutable std::mutex mtx;
    SmtcSnapshot snap;
    SmtcSourceSelection sourceSelection;
    SmtcMonitor::ChangeCallback onChange;
    SmtcMonitor::ChangeCallback onKugouTimelineStatus;

    std::vector<std::unique_ptr<smtc::SmtcPlayerAdapter>> adapters;
    uint64_t hostSession = 0;

    mutable std::mutex kugouTimelineMtx;
    KugouTimelineState kugouTimelineState = KugouTimelineState::Disabled;

    std::wstring thumbCacheKey_;
    std::shared_ptr<const std::vector<uint8_t>> thumbCache_;
    uint64_t thumbnailGeneration = 0;
    bool thumbnailPending = false;
    int thumbnailMissingRetries = 0;
    bool thumbnailMissingExhausted = false;
    int64_t thumbnailRetryAtMs = 0;
    bool thumbnailRefresh_ = false;
    int64_t sampledPositionMs = 0;
    int64_t sampledDurationMs = 0;
    int64_t sampledAnchorMs = 0;

    smtc_host::InProcessHost host;

    Impl() {
        adapters.emplace_back(std::make_unique<smtc::QqMusicSmtcAdapter>());
        adapters.emplace_back(std::make_unique<smtc::NeteaseSmtcAdapter>());
        adapters.emplace_back(std::make_unique<smtc::SampledSmtcAdapter>(SmtcPlayerType::Soda));
        adapters.emplace_back(std::make_unique<smtc::SampledSmtcAdapter>(SmtcPlayerType::Spotify));
        adapters.emplace_back(
            std::make_unique<smtc::SampledSmtcAdapter>(SmtcPlayerType::SaltPlayer));
        adapters.emplace_back(std::make_unique<smtc::KugouSmtcAdapter>());
        adapters.emplace_back(std::make_unique<smtc::SampledSmtcAdapter>(SmtcPlayerType::Generic));
    }

    ~Impl() { host.stop(); }

    smtc::SmtcPlayerAdapter* adapterFor(SmtcPlayerType player) const {
        for (const auto& adapter : adapters) {
            if (adapter && adapter->playerType() == player)
                return adapter.get();
        }
        return nullptr;
    }

    static std::wstring thumbnailKey(const SmtcSnapshot& snapshot) {
        return snapshot.sourceAppUserModelId + L'\x1f' + snapshot.neteaseSongId + L'\x1f' +
               snapshot.title + L'\x1f' + snapshot.artist + L'\x1f' + snapshot.album;
    }

    void notify() {
        if (onChange)
            onChange();
    }

    void resetSessionLocked() {
        const auto generation = snap.sessionGeneration + 1;
        snap = {};
        snap.sessionGeneration = generation;
        thumbCacheKey_.clear();
        thumbCache_.reset();
        thumbnailRefresh_ = false;
        ++thumbnailGeneration;
        thumbnailPending = false;
        thumbnailMissingRetries = 0;
        thumbnailMissingExhausted = false;
        thumbnailRetryAtMs = 0;
        sampledPositionMs = 0;
        sampledDurationMs = 0;
        sampledAnchorMs = 0;
        for (auto& adapter : adapters) {
            if (adapter)
                adapter->reset();
        }
    }

    void onSessionAttached(const smtc_events::SessionAttached& message) {
        bool sessionCleared = false;
        {
            std::lock_guard<std::mutex> lk(mtx);
            hostSession = message.hostSession;
            resetSessionLocked();
            sessionCleared = !message.alive;
        }
        if (sessionCleared)
            notify();
    }

    void applyPlaybackReport(const smtc_events::PlaybackReport& report) {
        bool playbackChanged = false;
        {
            std::lock_guard<std::mutex> lk(mtx);
            if (report.hostSession != hostSession)
                return;
            if (report.playback.valid && snap.sessionAlive) {
                const PlaybackStatus previousStatus = snap.status;
                if (report.playback.status != snap.status) {
                    if (auto* adapter = adapterFor(snap.player))
                        adapter->refreshPlayback(report.playback, report.timeline, snap,
                                                 report.readUtcMs);
                    snap.status = report.playback.status;
                }
                smtc::applyPlaybackControls(report.playback, snap);
                playbackChanged = snap.status != previousStatus;
            }
        }
        if (playbackChanged)
            notify();
    }

    void applyFullReport(const smtc_events::FullReport& report) {
        bool changed = false;
        bool needThumbnailCheck = false;
        smtc_events::ThumbnailRequest thumbnailRequest;
        {
            std::lock_guard<std::mutex> lk(mtx);
            if (report.hostSession != hostSession)
                return;
            const SmtcSnapshot previous = snap;
            SmtcSnapshot next = previous;
            if (!next.sessionAlive) {
                next.player = report.identity.player;
                next.neteaseSongId = report.identity.neteaseSongId;
                next.sourceAppUserModelId = report.identity.sourceAppUserModelId;
                next.enhancedSmtc = report.identity.enhancedSmtc;
                next.sessionAlive = report.identity.player != SmtcPlayerType::Unknown;
            }
            if (auto* adapter = adapterFor(next.player)) {
                if (report.metadataFieldsRead) {
                    next.title = report.title;
                    next.artist = report.artist;
                    next.album = report.album;
                    if (player_source::usesMetadataLyricPath(next.player))
                        next.albumArtist = report.albumArtist;
                    if (report.hasNeteaseSongId)
                        next.neteaseSongId = report.neteaseSongId;
                }

                const bool trackChanged = !previous.sessionAlive ||
                                          next.title != previous.title ||
                                          next.artist != previous.artist ||
                                          next.neteaseSongId != previous.neteaseSongId;

                const auto& timelineSample = report.timeline;
                const auto& playbackSample = report.playback;
                const int64_t eventNowMs = report.readUtcMs;
                if (timelineSample.valid && playbackSample.valid) {
                    if (trackChanged) {
                        next.positionMs = timelineSample.positionMs;
                        next.durationMs = timelineSample.durationMs;
                        next.anchorUtcMs = timelineSample.anchorUtcMs > 0
                                               ? timelineSample.anchorUtcMs
                                               : eventNowMs;
                        next.timelineStale = false;
                        adapter->prepareInitialSnapshot(next);
                        next.status = playbackSample.status;
                    } else {
                        if (playbackSample.status != next.status)
                            adapter->refreshPlayback(playbackSample, timelineSample, next,
                                                     eventNowMs);
                        if (next.timelineStale ||
                            timelineSample.positionMs != sampledPositionMs ||
                            timelineSample.durationMs != sampledDurationMs ||
                            timelineSample.anchorUtcMs != sampledAnchorMs) {
                            adapter->refreshTimeline(playbackSample, timelineSample, next,
                                                     eventNowMs);
                        }
                    }
                    smtc::applyPlaybackControls(playbackSample, next);
                    sampledPositionMs = timelineSample.positionMs;
                    sampledDurationMs = timelineSample.durationMs;
                    sampledAnchorMs = timelineSample.anchorUtcMs;
                }

                const std::wstring key = thumbnailKey(next);
                if (key != thumbCacheKey_) {
                    thumbCacheKey_ = key;
                    thumbCache_.reset();
                    thumbnailRefresh_ = false;
                    ++thumbnailGeneration;
                    thumbnailPending = false;
                    thumbnailMissingRetries = 0;
                    thumbnailMissingExhausted = false;
                    thumbnailRetryAtMs = 0;
                } else if (report.mediaPropertiesChanged) {
                    thumbnailRefresh_ = true;
                    ++thumbnailGeneration;
                    thumbnailPending = false;
                    thumbnailMissingRetries = 0;
                    thumbnailMissingExhausted = false;
                    thumbnailRetryAtMs = 0;
                }
                next.thumbnail = thumbCache_;
                changed = next.sessionAlive != snap.sessionAlive || next.player != snap.player ||
                          next.title != snap.title || next.artist != snap.artist ||
                          next.album != snap.album || next.albumArtist != snap.albumArtist ||
                          next.neteaseSongId != snap.neteaseSongId || next.status != snap.status ||
                          next.durationMs != snap.durationMs ||
                          next.positionMs != snap.positionMs ||
                          next.anchorUtcMs != snap.anchorUtcMs ||
                          next.timelineStale != snap.timelineStale ||
                          next.thumbnail != snap.thumbnail;
                snap = std::move(next);
                if (report.metadataRead && (!thumbCache_ || thumbnailRefresh_) &&
                    !thumbnailPending && !thumbnailMissingExhausted &&
                    smtc::nowUtcMs() >= thumbnailRetryAtMs) {
                    needThumbnailCheck = true;
                    thumbnailPending = true;
                    thumbnailRequest.generation = thumbnailGeneration;
                    thumbnailRequest.source = snap.sourceAppUserModelId;
                    thumbnailRequest.title = snap.title;
                    thumbnailRequest.artist = snap.artist;
                    thumbnailRequest.album = snap.album;
                }
            }
        }
        if (needThumbnailCheck)
            host.requestThumbnail(std::move(thumbnailRequest));
        if (changed)
            notify();
    }

    void applyThumbnail(const smtc_events::ThumbnailResult& result) {
        if (result.outcome == smtc_events::ThumbnailOutcome::Missing) {
            std::lock_guard<std::mutex> lk(mtx);
            if (thumbnailGeneration == result.generation) {
                thumbnailPending = false;
                thumbnailRefresh_ = false;
                if (!thumbCache_ && thumbnailMissingRetries < 3) {
                    ++thumbnailMissingRetries;
                    thumbnailRetryAtMs = smtc::nowUtcMs() + 700;
                } else {
                    thumbnailMissingExhausted = true;
                }
            }
            return;
        }
        bool changed = false;
        {
            std::lock_guard<std::mutex> lk(mtx);
            if (result.generation == thumbnailGeneration) {
                thumbnailPending = false;
                thumbnailRetryAtMs = smtc::nowUtcMs() + 1000;
                if (result.bytes) {
                    thumbnailRefresh_ = false;
                    thumbnailMissingRetries = 0;
                    if (!thumbCache_ || *thumbCache_ != *result.bytes) {
                        thumbCache_ = result.bytes;
                        snap.thumbnail = thumbCache_;
                        changed = true;
                    }
                }
            }
        }
        if (changed)
            notify();
    }

    void applySourceList(SmtcSourceSelection selection) {
        bool changed = false;
        {
            std::lock_guard<std::mutex> lk(mtx);
            const bool couldSwitch = sourceSelection.available.size() > 1;
            sourceSelection = std::move(selection);
            changed = couldSwitch != (sourceSelection.available.size() > 1);
        }
        if (changed)
            notify();
    }

    void applyKugouStatus(KugouTimelineState state) {
        bool changed = false;
        {
            std::lock_guard<std::mutex> lk(kugouTimelineMtx);
            changed = kugouTimelineState != state;
            kugouTimelineState = state;
        }
        if (changed && onKugouTimelineStatus)
            onKugouTimelineStatus();
    }

    void requestControl(smtc_events::ControlAction action, uint64_t sessionGeneration,
                        int64_t positionMs = 0) {
        smtc_events::ControlCommand command;
        command.action = action;
        {
            std::lock_guard<std::mutex> lk(mtx);
            if (!snap.sessionAlive || sessionGeneration != snap.sessionGeneration)
                return;
            command.hostSession = hostSession;
            command.player = snap.player;
            command.status = snap.status;
            command.canPrev = snap.canPrev;
            command.canPlayPause = snap.canPlayPause;
            command.canNext = snap.canNext;
            if (action == smtc_events::ControlAction::Seek) {
                if (!snap.canSeek || snap.timelineStale || snap.durationMs <= 0)
                    return;
                command.positionMs = std::clamp(positionMs, int64_t{0}, snap.durationMs);
            }
        }
        host.enqueueControl(std::move(command));
    }
};

SmtcMonitor::SmtcMonitor() : impl_(std::make_unique<Impl>()) {}
SmtcMonitor::~SmtcMonitor() = default;

void SmtcMonitor::start(ChangeCallback onChange, ChangeCallback onKugouTimelineStatus) {
    impl_->onChange = std::move(onChange);
    impl_->onKugouTimelineStatus = std::move(onKugouTimelineStatus);
    smtc_events::HostCallbacks callbacks;
    callbacks.onSessionAttached = [impl = impl_.get()](const auto& msg) {
        impl->onSessionAttached(msg);
    };
    callbacks.onPlaybackReport = [impl = impl_.get()](const auto& msg) {
        impl->applyPlaybackReport(msg);
    };
    callbacks.onFullReport = [impl = impl_.get()](const auto& msg) {
        impl->applyFullReport(msg);
    };
    callbacks.onSourceList = [impl = impl_.get()](auto sel) {
        impl->applySourceList(std::move(sel));
    };
    callbacks.onThumbnail = [impl = impl_.get()](const auto& res) { impl->applyThumbnail(res); };
    callbacks.onKugouTimelineStatus = [impl = impl_.get()](KugouTimelineState s) {
        impl->applyKugouStatus(s);
    };
    impl_->host.start(std::move(callbacks));
}

void SmtcMonitor::stop() { impl_->host.stop(); }

void SmtcMonitor::setSelectionConfig(SmtcSelectionConfig config) {
    impl_->host.setSelectionConfig(std::move(config));
}

void SmtcMonitor::setKugouTimelinePlugin(std::wstring executablePath) {
    impl_->host.setKugouTimelinePath(std::move(executablePath));
}

KugouTimelineState SmtcMonitor::kugouTimelineState() const {
    std::lock_guard<std::mutex> lk(impl_->kugouTimelineMtx);
    return impl_->kugouTimelineState;
}

SmtcSourceSelection SmtcMonitor::sourceSelection() const {
    std::lock_guard<std::mutex> lk(impl_->mtx);
    return impl_->sourceSelection;
}

void SmtcMonitor::selectSource(std::wstring appUserModelId) {
    {
        std::lock_guard<std::mutex> lk(impl_->mtx);
        impl_->sourceSelection.preferredAppUserModelId = appUserModelId;
    }
    impl_->host.selectSource(std::move(appUserModelId));
}

SmtcSnapshot SmtcMonitor::snapshot() const {
    std::lock_guard<std::mutex> lk(impl_->mtx);
    SmtcSnapshot source = impl_->snap;
    source.canSwitchSource = impl_->sourceSelection.available.size() > 1;
    source.sampledAtMs = runtime_log::uiTimeMs();
    if (!source.sessionAlive)
        return source;
    if (auto* adapter = impl_->adapterFor(source.player))
        return adapter->snapshot(source, smtc::nowUtcMs());
    return source;
}

void SmtcMonitor::playPause(uint64_t sessionGeneration) {
    impl_->requestControl(smtc_events::ControlAction::PlayPause, sessionGeneration);
}

void SmtcMonitor::seek(uint64_t sessionGeneration, int64_t positionMs) {
    impl_->requestControl(smtc_events::ControlAction::Seek, sessionGeneration, positionMs);
}

void SmtcMonitor::skipNext(uint64_t sessionGeneration) {
    impl_->requestControl(smtc_events::ControlAction::SkipNext, sessionGeneration);
}

void SmtcMonitor::skipPrevious(uint64_t sessionGeneration) {
    impl_->requestControl(smtc_events::ControlAction::SkipPrevious, sessionGeneration);
}

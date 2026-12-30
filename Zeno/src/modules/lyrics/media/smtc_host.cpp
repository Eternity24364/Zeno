#include "media/smtc_host.h"

#include "logging/runtime_logger.h"
#include "media/kugou_timeline_runner.h"
#include "media/player_source.h"
#include "media/smtc/kugou_smtc_adapter.h"
#include "media/smtc/netease_smtc_adapter.h"
#include "media/smtc/qq_music_smtc_adapter.h"
#include "media/smtc/sampled_smtc_adapter.h"
#include "media/smtc/smtc_common.h"

#include <tlhelp32.h>
#include <winrt/Windows.Foundation.h>
#include <winrt/Windows.Foundation.Collections.h>
#include <winrt/Windows.Media.h>
#include <winrt/Windows.Media.Control.h>

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <memory>
#include <mutex>
#include <optional>
#include <thread>
#include <tuple>
#include <utility>
#include <vector>

using Session = smtc::Session;
using namespace winrt;
using namespace winrt::Windows::Media::Control;

namespace smtc_host {
namespace {

constexpr auto kHealthCheckInterval = std::chrono::milliseconds(1000);
constexpr auto kSessionLossStabilityWindow = std::chrono::milliseconds(1500);

bool processAlive(const wchar_t* executableName) {
    if (!executableName || !*executableName)
        return false;
    HANDLE snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snapshot == INVALID_HANDLE_VALUE)
        return false;
    PROCESSENTRY32W entry{};
    entry.dwSize = sizeof(entry);
    bool found = false;
    if (Process32FirstW(snapshot, &entry)) {
        do {
            if (_wcsicmp(entry.szExeFile, executableName) == 0) {
                found = true;
                break;
            }
        } while (Process32NextW(snapshot, &entry));
    }
    CloseHandle(snapshot);
    return found;
}

bool playerProcessAlive(SmtcPlayerType player) {
    const auto* source = player_source::find(player);
    return source && !source->processNames.empty() && processAlive(source->processNames.front());
}

std::wstring sessionSourceAppUserModelId(const Session& session) {
    if (!session)
        return L"";
    try {
        return session.SourceAppUserModelId().c_str();
    } catch (...) {
        return L"";
    }
}

bool sameSelection(const SmtcSourceSelection& left, const SmtcSourceSelection& right) {
    if (left.preferredAppUserModelId != right.preferredAppUserModelId ||
        left.available.size() != right.available.size())
        return false;
    for (size_t i = 0; i < left.available.size(); ++i) {
        if (left.available[i].appUserModelId != right.available[i].appUserModelId ||
            left.available[i].player != right.available[i].player)
            return false;
    }
    return true;
}

} // namespace

struct InProcessHost::Impl {
    using Status = GlobalSystemMediaTransportControlsSessionPlaybackStatus;
    using PlaybackClock = std::chrono::steady_clock;

    struct RefreshSignal {
        std::mutex mtx;
        std::condition_variable cv;
        bool stopping = false;
        bool requested = false;
        bool rebuildWatchers = false;
        bool mediaPropertiesChanged = false;
        std::optional<SmtcSelectionConfig> pendingSelectionConfig;
        std::optional<std::wstring> pendingSourceSelection;
        std::deque<smtc_events::ControlCommand> pendingControls;
        std::optional<smtc_events::ThumbnailRequest> pendingThumbnail;
    };

    struct ThumbnailJob {
        GlobalSystemMediaTransportControlsSessionMediaProperties props{nullptr};
        uint64_t generation = 0;
        uint64_t sequence = 0;
        std::wstring title;
        std::wstring artist;
        std::wstring album;
        std::wstring source;
    };

    class PlaybackActivity {
    public:
        struct Snapshot {
            Status status = Status::Closed;
            PlaybackClock::time_point startedAt;
            bool betweenTracks = false;
        };

        explicit PlaybackActivity(bool rankInitialPlayback)
            : rankInitialPlayback_(rankInitialPlayback) {}

        Snapshot sample(const Session& session,
                        PlaybackClock::time_point now = PlaybackClock::now()) {
            Status status;
            try {
                const auto info = session.GetPlaybackInfo();
                if (!info)
                    return {};
                status = info.PlaybackStatus();
            } catch (...) {
                return {};
            }

            std::lock_guard<std::mutex> lk(mtx_);
            if (now > observedAt_) {
                const bool stopped = stoppedAt_ != PlaybackClock::time_point{} &&
                                     now - stoppedAt_ >= kHealthCheckInterval;
                switch (status) {
                case Status::Playing:
                    if ((!playing_ || stopped) &&
                        (rankInitialPlayback_ || observedAt_ != PlaybackClock::time_point{}))
                        startedAt_ = now;
                    playing_ = true;
                    stoppedAt_ = {};
                    break;
                case Status::Stopped:
                    if (playing_ && stoppedAt_ == PlaybackClock::time_point{})
                        stoppedAt_ = now;
                    break;
                case Status::Opened:
                case Status::Changing:
                    break;
                default:
                    playing_ = false;
                    stoppedAt_ = {};
                    break;
                }
                status_ = status;
                observedAt_ = now;
            }
            const bool inTransition = status_ == Status::Opened || status_ == Status::Changing ||
                                      status_ == Status::Stopped;
            const bool betweenTracks = playing_ && inTransition &&
                                       (stoppedAt_ == PlaybackClock::time_point{} ||
                                        observedAt_ - stoppedAt_ < kHealthCheckInterval);
            return {status_, startedAt_, betweenTracks};
        }

    private:
        const bool rankInitialPlayback_;
        std::mutex mtx_;
        Status status_ = Status::Closed;
        bool playing_ = false;
        PlaybackClock::time_point observedAt_;
        PlaybackClock::time_point startedAt_;
        PlaybackClock::time_point stoppedAt_;
    };

    struct SessionWatcher {
        Session session{nullptr};
        std::shared_ptr<PlaybackActivity> activity;
        std::optional<Session::PlaybackInfoChanged_revoker> playbackRevoker;
        std::optional<Session::MediaPropertiesChanged_revoker> propsRevoker;
    };

    smtc_events::HostCallbacks callbacks;
    GlobalSystemMediaTransportControlsSessionManager manager{nullptr};
    Session session{nullptr};
    uint64_t hostSession = 0;
    bool identified = false;
    smtc::SmtcSessionIdentity identity;
    PlaybackStatus lastStatus = PlaybackStatus::Stopped;
    GlobalSystemMediaTransportControlsSessionMediaProperties latestProps{nullptr};
    SmtcSourceSelection sourceSelection;
    SmtcSourceSelection publishedSelection;
    bool selectionPublished = false;
    uint64_t thumbnailReadSequence = 0;

    GlobalSystemMediaTransportControlsSessionManager::SessionsChanged_revoker sessionsRevoker;
    GlobalSystemMediaTransportControlsSessionManager::CurrentSessionChanged_revoker
        currentSessionRevoker;
    Session::TimelinePropertiesChanged_revoker timelineRevoker;
    Session::MediaPropertiesChanged_revoker selectedPropsRevoker;

    std::vector<SessionWatcher> sessionWatchers;
    bool observedSessions = false;
    std::vector<std::unique_ptr<smtc::SmtcPlayerAdapter>> adapters;
    SmtcSelectionConfig selectionConfig;

    std::shared_ptr<RefreshSignal> refreshSignal = std::make_shared<RefreshSignal>();
    std::thread pollThread;
    std::mutex thumbnailMtx;
    std::condition_variable thumbnailCv;
    bool thumbnailStopping = false;
    ThumbnailJob thumbnailJob;
    std::thread thumbnailThread;

    std::mutex kugouTimelineMtx;
    std::wstring kugouTimelinePath;
    KugouTimelineRunner kugouTimeline{[signal = refreshSignal] { requestRefresh(signal); }};
    bool kugouStatusSent = false;
    KugouTimelineState kugouSentState = KugouTimelineState::Disabled;

    std::chrono::steady_clock::time_point sessionLossCandidateSince;
    std::chrono::steady_clock::time_point preferredSourceLossSince;
    std::chrono::steady_clock::time_point nextSourceListRefresh;
    bool running = false;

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

    ~Impl() { stop(); }

    static void requestRefresh(const std::shared_ptr<RefreshSignal>& signal,
                               bool rebuildWatchers = false,
                               bool mediaPropertiesChanged = false) {
        {
            std::lock_guard<std::mutex> lk(signal->mtx);
            if (signal->stopping)
                return;
            signal->requested = true;
            signal->rebuildWatchers = signal->rebuildWatchers || rebuildWatchers;
            signal->mediaPropertiesChanged =
                signal->mediaPropertiesChanged || mediaPropertiesChanged;
        }
        signal->cv.notify_one();
    }

    void start(smtc_events::HostCallbacks cb) {
        if (running)
            return;
        running = true;
        callbacks = std::move(cb);
        refreshSignal->stopping = false;
        thumbnailStopping = false;
        startThumbnailReader();
        startPolling();
    }

    void stop() {
        if (!running)
            return;
        running = false;
        {
            std::lock_guard<std::mutex> lk(refreshSignal->mtx);
            refreshSignal->stopping = true;
            refreshSignal->pendingControls.clear();
        }
        refreshSignal->cv.notify_all();
        if (pollThread.joinable())
            pollThread.join();
        kugouTimeline.stop();
        {
            std::lock_guard<std::mutex> lk(thumbnailMtx);
            thumbnailStopping = true;
            thumbnailJob = {};
        }
        thumbnailCv.notify_all();
        if (thumbnailThread.joinable())
            thumbnailThread.join();
    }

    bool isStopping() const {
        std::lock_guard<std::mutex> lk(refreshSignal->mtx);
        return refreshSignal->stopping;
    }

    void startThumbnailReader() {
        thumbnailThread = std::thread([this] {
            try {
                winrt::init_apartment(winrt::apartment_type::multi_threaded);
            } catch (...) {
                return;
            }
            for (;;) {
                ThumbnailJob job;
                {
                    std::unique_lock<std::mutex> lk(thumbnailMtx);
                    thumbnailCv.wait(lk, [this] {
                        return thumbnailStopping || static_cast<bool>(thumbnailJob.props);
                    });
                    if (thumbnailStopping) {
                        thumbnailJob = {};
                        break;
                    }
                    job = std::move(thumbnailJob);
                    thumbnailJob = {};
                }
                smtc_events::ThumbnailResult result;
                result.generation = job.generation;
                result.sequence = job.sequence;
                try {
                    result.bytes = smtc::readThumbnail(job.props, job.sequence);
                } catch (...) {
                    result.bytes.reset();
                }
                result.outcome = result.bytes ? smtc_events::ThumbnailOutcome::Loaded
                                              : smtc_events::ThumbnailOutcome::Failed;
                job.props = nullptr;
                if (callbacks.onThumbnail)
                    callbacks.onThumbnail(result);
            }
            winrt::uninit_apartment();
        });
    }

    void sendThumbnailMissing(uint64_t generation) {
        smtc_events::ThumbnailResult result;
        result.generation = generation;
        result.outcome = smtc_events::ThumbnailOutcome::Missing;
        if (callbacks.onThumbnail)
            callbacks.onThumbnail(result);
    }

    void enqueueThumbnailCheck(const smtc_events::ThumbnailRequest& request) {
        const auto props = latestProps;
        const uint64_t generation = request.generation;
        if (!props) {
            sendThumbnailMissing(generation);
            return;
        }
        bool queued = false;
        try {
            if (!props.Thumbnail()) {
                sendThumbnailMissing(generation);
                return;
            }
            const uint64_t sequence = ++thumbnailReadSequence;
            {
                std::lock_guard<std::mutex> lk(thumbnailMtx);
                if (thumbnailStopping) {
                    sendThumbnailMissing(generation);
                    return;
                }
                thumbnailJob = {props,        generation,    sequence,      request.title,
                                request.artist, request.album, request.source};
                queued = true;
            }
            thumbnailCv.notify_one();
        } catch (...) {
            if (!queued)
                sendThumbnailMissing(generation);
        }
    }

    void publishSourceSelection() {
        if (selectionPublished && sameSelection(sourceSelection, publishedSelection))
            return;
        publishedSelection = sourceSelection;
        selectionPublished = true;
        if (callbacks.onSourceList)
            callbacks.onSourceList(publishedSelection);
    }

    bool isKugouSession() const {
        return identified && identity.player == SmtcPlayerType::KuGou &&
               selectionConfig.isPlayerEnabled(SmtcPlayerType::KuGou);
    }

    void syncKugouTimeline() {
        std::wstring path;
        {
            std::lock_guard<std::mutex> lk(kugouTimelineMtx);
            path = kugouTimelinePath;
        }
        kugouTimeline.update(path, isKugouSession());
        const KugouTimelineState state = kugouTimeline.state();
        if (kugouStatusSent && state == kugouSentState)
            return;
        kugouStatusSent = true;
        kugouSentState = state;
        if (callbacks.onKugouTimelineStatus)
            callbacks.onKugouTimelineStatus(state);
    }

    void applyKugouTimeline(smtc::TimelineSample& timeline, bool playing) {
        const auto sample = kugouTimeline.sample();
        if (!sample)
            return;
        timeline.valid = true;
        timeline.positionMs = sample->positionMs;
        timeline.durationMs = sample->durationMs;
        timeline.anchorUtcMs = sample->sampleUtcMs;
        timeline.settled = sample->settled;
        kugouTimeline.markReported(*sample, playing);
    }

    smtc::SmtcSessionIdentity identifySession(const Session& candidate) const {
        for (const auto& adapter : adapters) {
            if (!adapter)
                continue;
            // 未开启的播放器直接跳过，不做 WinRT 进一步识别与挂载。
            if (!selectionConfig.isPlayerEnabled(adapter->playerType()))
                continue;
            auto result = adapter->identifySession(candidate);
            if (result.player == SmtcPlayerType::Unknown)
                continue;
            if (!selectionConfig.isPlayerEnabled(result.player))
                continue;
            return result;
        }
        return {};
    }

    static bool isResponsivePlaybackStatus(Status status) noexcept {
        return status == Status::Opened || status == Status::Changing ||
               status == Status::Playing || status == Status::Paused ||
               status == Status::Stopped;
    }

    void attach(const Session& selected) {
        try {
            timelineRevoker.revoke();
        } catch (...) {
        }
        try {
            selectedPropsRevoker.revoke();
        } catch (...) {
        }
        session = selected;
        ++hostSession;
        identified = false;
        identity = {};
        lastStatus = PlaybackStatus::Stopped;
        latestProps = nullptr;
        if (callbacks.onSessionAttached)
            callbacks.onSessionAttached({hostSession, static_cast<bool>(selected)});
        if (!selected)
            return;
        try {
            timelineRevoker = selected.TimelinePropertiesChanged(
                winrt::auto_revoke, [signal = refreshSignal](auto&&, auto&&) {
                    requestRefresh(signal);
                });
        } catch (...) {
        }
        try {
            selectedPropsRevoker = selected.MediaPropertiesChanged(
                winrt::auto_revoke, [signal = refreshSignal](auto&&, auto&&) {
                    requestRefresh(signal, false, true);
                });
        } catch (...) {
        }
    }

    PlaybackActivity& watchSession(const Session& candidate, bool rebuildWatchers) {
        auto existing = std::find_if(sessionWatchers.begin(), sessionWatchers.end(),
                                     [&](const SessionWatcher& watcher) {
                                         return smtc::sameSession(watcher.session, candidate);
                                     });
        if (existing != sessionWatchers.end() && !rebuildWatchers)
            return *existing->activity;

        if (existing == sessionWatchers.end()) {
            auto activity = std::make_shared<PlaybackActivity>(observedSessions);
            sessionWatchers.push_back({candidate, std::move(activity), {}, {}});
            existing = sessionWatchers.end() - 1;
        }
        if (!existing->playbackRevoker) {
            try {
                existing->playbackRevoker.emplace(candidate.PlaybackInfoChanged(
                    winrt::auto_revoke,
                    [signal = refreshSignal, activity = existing->activity](const Session& sender,
                                                                            auto&&) {
                        activity->sample(sender);
                        requestRefresh(signal);
                    }));
            } catch (...) {
            }
        }
        if (!existing->propsRevoker) {
            try {
                existing->propsRevoker.emplace(candidate.MediaPropertiesChanged(
                    winrt::auto_revoke, [signal = refreshSignal](auto&&, auto&&) {
                        requestRefresh(signal);
                    }));
            } catch (...) {
            }
        }
        return *existing->activity;
    }

    void updateSession(bool rebuildWatchers, const std::optional<std::wstring>& sourceRequest) {
        Session found{nullptr};
        Session preferred{nullptr};
        const Session selectedSession = session;
        const bool selectedSessionAlive = identified;
        const SmtcPlayerType selectedPlayer = identity.player;
        const std::wstring selectedSourceId = identity.sourceAppUserModelId;
        if (sourceRequest)
            sourceSelection.preferredAppUserModelId = *sourceRequest;
        std::wstring preferredSourceId = sourceSelection.preferredAppUserModelId;
        const bool selectedDisallowed =
            selectedSessionAlive && !selectionConfig.isPlayerEnabled(selectedPlayer);
        const bool selectedMatchesPreference =
            selectedSessionAlive && !selectedDisallowed && !preferredSourceId.empty() &&
            _wcsicmp(selectedSourceId.c_str(), preferredSourceId.c_str()) == 0;
        bool selectedPreferenceEnded = false;
        if (sourceRequest)
            preferredSourceLossSince = {};

        // 全部播放器开关均关闭时直接解绑，释放监听占用。
        if (selectionConfig.enabledPlayersMask == 0) {
            sourceSelection.available.clear();
            if (session)
                attach(nullptr);
            return;
        }

        if (manager) {
            try {
                const auto current = manager.GetCurrentSession();
                const auto sessions = manager.GetSessions();
                Session currentIdentified{nullptr};
                Session firstIdentified{nullptr};
                bool selectedResponsive = false;
                if (sessions) {
                    const auto now = PlaybackClock::now();
                    const bool refreshSourceList =
                        rebuildWatchers || sourceRequest || now >= nextSourceListRefresh;
                    if (refreshSourceList) {
                        std::erase_if(sessionWatchers, [&](const SessionWatcher& watcher) {
                            for (const auto& candidate : sessions) {
                                if (smtc::sameSession(watcher.session, candidate))
                                    return false;
                            }
                            return true;
                        });
                    }
                    struct CandidatePlayback {
                        Session session;
                        PlaybackActivity::Snapshot playback;
                    };
                    std::vector<CandidatePlayback> candidates;
                    candidates.reserve(sessions.Size());
                    for (const auto& candidate : sessions) {
                        if (candidate) {
                            // 仅对开启监听的播放器挂载事件监听，避免无关应用唤醒后台线程。
                            auto id = identifySession(candidate);
                            if (id.player == SmtcPlayerType::Unknown &&
                                (!smtc::sameSession(candidate, selectedSession) ||
                                 !selectedSessionAlive || selectedDisallowed))
                                continue;
                            auto& activity = watchSession(candidate, rebuildWatchers);
                            candidates.push_back({candidate, activity.sample(candidate, now)});
                        }
                    }
                    observedSessions = true;

                    std::vector<SmtcPlaybackSource> available;
                    bool preferredPlaying = false;
                    bool preferredIsSelected = false;
                    std::tuple<PlaybackClock::time_point, int> bestPriority;
                    for (const auto& [candidate, playback] : candidates) {
                        if (!isResponsivePlaybackStatus(playback.status))
                            continue;
                        const bool isCurrent = smtc::sameSession(candidate, current);
                        const bool isSelected = smtc::sameSession(candidate, selectedSession);
                        const bool isSelectedPreference = isSelected && selectedMatchesPreference;
                        const bool playing = playback.status == Status::Playing;
                        const bool keepDuringTrackChange = playback.betweenTracks && isSelected;
                        int tiePriority = isCurrent ? 1 : 0;
                        if (isSelected && !sourceRequest && !selectedMatchesPreference)
                            tiePriority = 2;
                        const bool eligibleForAuto = playing || keepDuringTrackChange;
                        const auto priority = std::tuple{playback.startedAt, tiePriority};
                        const bool takesPriority =
                            eligibleForAuto && (!found || priority > bestPriority);

                        auto candidateIdentity = identifySession(candidate);
                        if (candidateIdentity.player == SmtcPlayerType::Unknown &&
                            (!isSelected || !selectedSessionAlive || selectedDisallowed))
                            continue;

                        if (isSelected)
                            selectedResponsive = true;
                        if (candidateIdentity.player != SmtcPlayerType::Unknown) {
                            if (!firstIdentified)
                                firstIdentified = candidate;
                            if (isCurrent)
                                currentIdentified = candidate;
                        } else if (isSelectedPreference || playing || keepDuringTrackChange ||
                                   playback.status == Status::Opened ||
                                   playback.status == Status::Changing) {
                            candidateIdentity.player = selectedPlayer;
                            candidateIdentity.sourceAppUserModelId = selectedSourceId;
                        }
                        if (candidateIdentity.player == SmtcPlayerType::Unknown)
                            continue;
                        if (takesPriority) {
                            found = candidate;
                            bestPriority = priority;
                        }
                        if (candidateIdentity.sourceAppUserModelId.empty())
                            continue;
                        const auto sameSource = [&](const std::wstring& id) {
                            return _wcsicmp(id.c_str(),
                                            candidateIdentity.sourceAppUserModelId.c_str()) == 0;
                        };
                        if (!preferredSourceId.empty() && sameSource(preferredSourceId) &&
                            (!preferred || isSelected ||
                             (!preferredIsSelected && playing && !preferredPlaying))) {
                            preferred = candidate;
                            preferredPlaying = playing;
                            preferredIsSelected = isSelected;
                        }
                        if (refreshSourceList &&
                            std::none_of(available.begin(), available.end(), [&](const auto& s) {
                                return sameSource(s.appUserModelId);
                            }))
                            available.push_back({std::move(candidateIdentity.sourceAppUserModelId),
                                                 candidateIdentity.player});
                    }
                    bool waitingForPreferred = false;
                    if (preferred) {
                        found = preferred;
                        preferredSourceLossSince = {};
                    } else if (!preferredSourceId.empty()) {
                        const auto preferredPlayer =
                            player_source::resolvePlayerType(preferredSourceId);
                        if (selectionConfig.isPlayerEnabled(preferredPlayer)) {
                            const auto checkedAt = std::chrono::steady_clock::now();
                            if (preferredSourceLossSince == std::chrono::steady_clock::time_point{})
                                preferredSourceLossSince = checkedAt;
                            waitingForPreferred =
                                checkedAt - preferredSourceLossSince < kSessionLossStabilityWindow;
                            if (!waitingForPreferred && selectedMatchesPreference &&
                                playerProcessAlive(selectedPlayer)) {
                                waitingForPreferred = true;
                                preferredSourceLossSince = checkedAt;
                            }
                        }
                        if (waitingForPreferred) {
                            if (refreshSourceList)
                                available.push_back({preferredSourceId, preferredPlayer});
                        } else {
                            selectedPreferenceEnded = selectedMatchesPreference;
                            preferredSourceId.clear();
                            preferredSourceLossSince = {};
                            nextSourceListRefresh = {};
                        }
                    }
                    if (refreshSourceList) {
                        std::sort(available.begin(), available.end(),
                                  [](const auto& a, const auto& b) {
                                      return _wcsicmp(a.appUserModelId.c_str(),
                                                      b.appUserModelId.c_str()) < 0;
                                  });
                        sourceSelection.available = std::move(available);
                        nextSourceListRefresh =
                            std::chrono::steady_clock::now() + std::chrono::seconds(1);
                    }
                    sourceSelection.preferredAppUserModelId = preferredSourceId;
                    if (waitingForPreferred) {
                        sessionLossCandidateSince = {};
                        return;
                    }
                }
                if (!found && selectedSessionAlive && !selectedDisallowed && selectedResponsive)
                    found = selectedSession;
                if (!found)
                    found = currentIdentified;
                if (!found && (!selectedSessionAlive || selectedPreferenceEnded))
                    found = firstIdentified;
            } catch (...) {
            }
        }

        if (!preferredSourceId.empty() && !preferred) {
            preferredSourceLossSince = {};
            return;
        }

        if (!found && selectedSessionAlive && selectedSession && !selectedDisallowed &&
            !selectedPreferenceEnded) {
            if (selectedPlayer != SmtcPlayerType::Soda &&
                !player_source::usesMetadataLyricPath(selectedPlayer) &&
                playerProcessAlive(selectedPlayer)) {
                sessionLossCandidateSince = {};
                return;
            }
            const auto now = std::chrono::steady_clock::now();
            if (sessionLossCandidateSince == std::chrono::steady_clock::time_point{})
                sessionLossCandidateSince = now;
            if (now - sessionLossCandidateSince < kSessionLossStabilityWindow)
                return;
            sessionLossCandidateSince = {};
        } else {
            sessionLossCandidateSince = {};
        }

        if (!smtc::sameSession(session, found)) {
            try {
                attach(found);
            } catch (...) {
            }
        }
    }

    void refreshAll(bool mediaPropertiesChanged) {
        if (!session)
            return;
        const Session currentSession = session;

        smtc_events::PlaybackReport phase1;
        phase1.hostSession = hostSession;
        try {
            if (auto info = currentSession.GetPlaybackInfo()) {
                phase1.playback = smtc::readPlaybackSample(info);
                if (phase1.playback.valid && identified && phase1.playback.status != lastStatus) {
                    phase1.timeline =
                        smtc::readTimelineSample(currentSession.GetTimelineProperties());
                }
            }
        } catch (...) {
        }
        phase1.readUtcMs = smtc::nowUtcMs();
        if (phase1.timeline.valid && isKugouSession())
            applyKugouTimeline(phase1.timeline, phase1.playback.status == PlaybackStatus::Playing);
        if (phase1.playback.valid && identified)
            lastStatus = phase1.playback.status;
        if (callbacks.onPlaybackReport)
            callbacks.onPlaybackReport(phase1);

        if (!identified) {
            identity = identifySession(currentSession);
            identified = identity.player != SmtcPlayerType::Unknown;
        }

        smtc_events::FullReport report;
        report.hostSession = hostSession;
        report.identity = identity;
        report.mediaPropertiesChanged = mediaPropertiesChanged;
        if (!identified) {
            report.readUtcMs = smtc::nowUtcMs();
            if (callbacks.onFullReport)
                callbacks.onFullReport(report);
            return;
        }

        GlobalSystemMediaTransportControlsSessionMediaProperties props{nullptr};
        try {
            auto operation = currentSession.TryGetMediaPropertiesAsync();
            if (operation.wait_for(std::chrono::seconds(1)) ==
                winrt::Windows::Foundation::AsyncStatus::Completed)
                props = operation.GetResults();
            else
                operation.Cancel();
            if (props) {
                report.metadataRead = true;
                report.title = props.Title().c_str();
                report.artist = props.Artist().c_str();
                report.album = props.AlbumTitle().c_str();
                if (player_source::usesMetadataLyricPath(identity.player))
                    report.albumArtist = props.AlbumArtist().c_str();
                if (identity.player == SmtcPlayerType::NetEase) {
                    for (const auto& genre : props.Genres()) {
                        const std::wstring value = genre.c_str();
                        if (value.starts_with(L"NCM-") && value.size() > 4 &&
                            value.find_first_not_of(L"0123456789", 4) == std::wstring::npos) {
                            report.hasNeteaseSongId = true;
                            report.neteaseSongId = value.substr(4);
                            break;
                        }
                    }
                }
                report.metadataFieldsRead = true;
            }
        } catch (...) {
        }

        try {
            auto timeline = currentSession.GetTimelineProperties();
            auto info = currentSession.GetPlaybackInfo();
            report.timeline = smtc::readTimelineSample(timeline);
            report.playback = smtc::readPlaybackSample(info);
            report.samplesRead = true;
            report.playbackInfoPresent = static_cast<bool>(info);
        } catch (...) {
        }
        if (report.timeline.valid && isKugouSession())
            applyKugouTimeline(report.timeline, report.playback.status == PlaybackStatus::Playing);
        report.readUtcMs = smtc::nowUtcMs();
        if (report.timeline.valid && report.playback.valid)
            lastStatus = report.playback.status;
        latestProps = props;
        if (callbacks.onFullReport)
            callbacks.onFullReport(report);
    }

    void executeControl(const smtc_events::ControlCommand& request) {
        if (request.hostSession != hostSession || !session)
            return;
        const Session current = session;
        try {
            auto waitOp = [](auto&& op) {
                if (!op)
                    return;
                const auto status = op.wait_for(std::chrono::milliseconds(1500));
                if (status == winrt::Windows::Foundation::AsyncStatus::Completed)
                    op.GetResults();
                else if (status == winrt::Windows::Foundation::AsyncStatus::Started)
                    op.Cancel();
            };
            switch (request.action) {
            case smtc_events::ControlAction::PlayPause:
                waitOp(current.TryTogglePlayPauseAsync());
                break;
            case smtc_events::ControlAction::SkipNext:
                waitOp(current.TrySkipNextAsync());
                break;
            case smtc_events::ControlAction::SkipPrevious:
                waitOp(current.TrySkipPreviousAsync());
                break;
            case smtc_events::ControlAction::Seek: {
                const auto timeline = current.GetTimelineProperties();
                auto ticks = request.positionMs * 10000;
                if (timeline && timeline.MaxSeekTime() > timeline.MinSeekTime()) {
                    ticks = std::clamp<int64_t>(ticks, timeline.MinSeekTime().count(),
                                                timeline.MaxSeekTime().count());
                }
                waitOp(current.TryChangePlaybackPositionAsync(ticks));
                break;
            }
            }
            requestRefresh(refreshSignal);
        } catch (...) {
        }
    }

    void initializeManagerOnPollThread() {
        try {
            auto managerOp = GlobalSystemMediaTransportControlsSessionManager::RequestAsync();
            if (!managerOp)
                return;
            while (!isStopping()) {
                const auto status = managerOp.Status();
                if (status == winrt::Windows::Foundation::AsyncStatus::Completed) {
                    manager = managerOp.GetResults();
                    break;
                }
                if (status != winrt::Windows::Foundation::AsyncStatus::Started)
                    return;
                std::unique_lock<std::mutex> lk(refreshSignal->mtx);
                refreshSignal->cv.wait_for(lk, std::chrono::milliseconds(100),
                                           [this] { return refreshSignal->stopping; });
            }
            if (isStopping()) {
                if (managerOp.Status() == winrt::Windows::Foundation::AsyncStatus::Started)
                    managerOp.Cancel();
                return;
            }
            if (!manager)
                return;
            sessionsRevoker = manager.SessionsChanged(
                winrt::auto_revoke,
                [signal = refreshSignal](auto&&, auto&&) { requestRefresh(signal, true); });
            currentSessionRevoker = manager.CurrentSessionChanged(
                winrt::auto_revoke,
                [signal = refreshSignal](auto&&, auto&&) { requestRefresh(signal); });
        } catch (...) {
            manager = nullptr;
        }
    }

    void shutdownWinrtOnPollThread() {
        auto safeRevoke = [](auto& revoker) {
            try {
                revoker.revoke();
            } catch (...) {
            }
        };
        safeRevoke(timelineRevoker);
        safeRevoke(selectedPropsRevoker);
        safeRevoke(currentSessionRevoker);
        safeRevoke(sessionsRevoker);
        try {
            sessionWatchers.clear();
        } catch (...) {
        }
        latestProps = nullptr;
        session = nullptr;
        manager = nullptr;
    }

    void startPolling() {
        pollThread = std::thread([this] {
            try {
                winrt::init_apartment(winrt::apartment_type::multi_threaded);
            } catch (...) {
                return;
            }
            initializeManagerOnPollThread();
            requestRefresh(refreshSignal, true);
            for (;;) {
                bool refresh = false;
                bool rebuildWatchers = false;
                bool mediaPropertiesChanged = false;
                std::deque<smtc_events::ControlCommand> controls;
                std::optional<SmtcSelectionConfig> config;
                std::optional<std::wstring> sourceRequest;
                std::optional<smtc_events::ThumbnailRequest> thumbnailRequest;
                {
                    std::unique_lock<std::mutex> lk(refreshSignal->mtx);
                    const bool signaled =
                        refreshSignal->cv.wait_for(lk, kHealthCheckInterval, [this] {
                            return refreshSignal->stopping || refreshSignal->requested ||
                                   !refreshSignal->pendingControls.empty() ||
                                   refreshSignal->pendingThumbnail.has_value();
                        });
                    if (refreshSignal->stopping)
                        break;
                    refresh = !signaled || refreshSignal->requested;
                    rebuildWatchers = refreshSignal->rebuildWatchers;
                    mediaPropertiesChanged = refreshSignal->mediaPropertiesChanged;
                    refreshSignal->requested = false;
                    refreshSignal->rebuildWatchers = false;
                    refreshSignal->mediaPropertiesChanged = false;
                    controls.swap(refreshSignal->pendingControls);
                    config.swap(refreshSignal->pendingSelectionConfig);
                    sourceRequest.swap(refreshSignal->pendingSourceSelection);
                    thumbnailRequest.swap(refreshSignal->pendingThumbnail);
                }
                if (config)
                    selectionConfig = std::move(*config);
                if (!sourceRequest) {
                    for (const auto& action : controls)
                        executeControl(action);
                }
                if (refresh || sourceRequest) {
                    try {
                        updateSession(rebuildWatchers || config.has_value(), sourceRequest);
                        publishSourceSelection();
                        refreshAll(mediaPropertiesChanged);
                        if (sourceRequest) {
                            const std::wstring activeSourceId =
                                identified ? identity.sourceAppUserModelId : std::wstring{};
                            if (sourceRequest->empty() ||
                                _wcsicmp(sourceRequest->c_str(), activeSourceId.c_str()) == 0) {
                                for (const auto& action : controls)
                                    executeControl(action);
                            }
                        }
                    } catch (...) {
                    }
                }
                if (thumbnailRequest)
                    enqueueThumbnailCheck(*thumbnailRequest);
                syncKugouTimeline();
            }
            shutdownWinrtOnPollThread();
            winrt::uninit_apartment();
        });
    }
};

InProcessHost::InProcessHost() : impl_(std::make_unique<Impl>()) {}
InProcessHost::~InProcessHost() = default;

void InProcessHost::start(smtc_events::HostCallbacks callbacks) {
    impl_->start(std::move(callbacks));
}

void InProcessHost::stop() { impl_->stop(); }

void InProcessHost::setSelectionConfig(SmtcSelectionConfig config) {
    {
        std::lock_guard<std::mutex> lk(impl_->refreshSignal->mtx);
        impl_->refreshSignal->pendingSelectionConfig = std::move(config);
        impl_->refreshSignal->requested = true;
        impl_->refreshSignal->rebuildWatchers = true;
    }
    impl_->refreshSignal->cv.notify_one();
}

void InProcessHost::selectSource(std::wstring appUserModelId) {
    {
        std::lock_guard<std::mutex> lk(impl_->refreshSignal->mtx);
        impl_->refreshSignal->pendingSourceSelection = std::move(appUserModelId);
        impl_->refreshSignal->pendingControls.clear();
        impl_->refreshSignal->requested = true;
    }
    impl_->refreshSignal->cv.notify_one();
}

void InProcessHost::enqueueControl(smtc_events::ControlCommand command) {
    {
        std::lock_guard<std::mutex> lk(impl_->refreshSignal->mtx);
        impl_->refreshSignal->pendingControls.push_back(std::move(command));
    }
    impl_->refreshSignal->cv.notify_one();
}

void InProcessHost::requestThumbnail(smtc_events::ThumbnailRequest request) {
    {
        std::lock_guard<std::mutex> lk(impl_->refreshSignal->mtx);
        impl_->refreshSignal->pendingThumbnail = std::move(request);
    }
    impl_->refreshSignal->cv.notify_one();
}

void InProcessHost::setKugouTimelinePath(std::wstring path) {
    {
        std::lock_guard<std::mutex> lk(impl_->kugouTimelineMtx);
        impl_->kugouTimelinePath = std::move(path);
    }
    Impl::requestRefresh(impl_->refreshSignal);
}

} // namespace smtc_host

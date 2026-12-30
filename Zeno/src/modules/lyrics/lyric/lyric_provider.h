#pragma once

#include "lyric/lyric_types.h"
#include "media/smtc_monitor.h"

#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

enum class LyricOrigin { Unknown, QqMusic, Kugou, Netease, Soda, Lrclib };

struct LyricRequestDiagnostic {
    std::wstring source;
    int64_t elapsedMs = 0;
    long httpStatus = 0;
    int networkError = 0;
};

struct SongInfo {
    std::wstring songmid;
    std::wstring albummid;
    std::wstring neteaseSongId;
    LyricOrigin lyricOrigin = LyricOrigin::Unknown;
    std::wstring matchedTitle;
    std::wstring matchedArtist;
    int64_t matchedDurationMs = 0;
    int64_t timingOffsetMs = 0;
    bool timingOffsetKnown = false;
    int64_t sourceOffsetMs = 0;
};

struct LyricResult {
    bool ok = false;
    std::vector<LyricLine> lines;
    SongInfo info;
    bool fromManual = false;
    bool fromCache = false;
    int64_t elapsedMs = 0;
    std::vector<LyricRequestDiagnostic> diagnostics;
};

enum class LyricSource {
    Qrc,
    Krc,
    Lrc,
    Yrc,
    Soda,
    Lrclib,
};

struct SearchCandidate {
    std::wstring songmid;
    std::wstring songid;
    std::wstring albummid;
    std::wstring kugouHash;
    std::wstring name;
    std::wstring singer;
    int64_t durationMs = 0;
    LyricSource source = LyricSource::Lrc;
    std::wstring neteaseSongId;
    std::wstring sodaSongId;
    int64_t previewStartMs = 0;
    int64_t previewDurationMs = 0;
    std::wstring album;
    int64_t lrclibId = 0;
    bool lrclibWordSync = false;
};

class LyricProvider {
public:
    using ReadyCallback = std::function<void(LyricResult)>;
    using SearchBatchCallback =
        std::function<void(const std::vector<SearchCandidate>& batch, bool done)>;
    using FetchCallback = std::function<void(bool ok, const std::vector<LyricLine>& lines,
                                             const SongInfo& info)>;
    using SongInfoCallback = std::function<void(const SongInfo& info)>;

    LyricProvider();
    ~LyricProvider();

    LyricProvider(const LyricProvider&) = delete;
    LyricProvider& operator=(const LyricProvider&) = delete;

    enum class RequestSource { Default, Spotify, SaltPlayer, KuGou, Generic };

    void requestAsync(const std::wstring& title, const std::wstring& artist, int64_t durationMs,
                      ReadyCallback cb, RequestSource source = RequestSource::Default,
                      const std::wstring& album = {});

    void requestNeteaseAsync(const std::wstring& songId, const std::wstring& title,
                             const std::wstring& artist, const std::wstring& album,
                             int64_t durationMs, ReadyCallback cb);

    void requestSodaAsync(const std::wstring& title, const std::wstring& artist,
                          const std::wstring& album, int64_t durationMs, ReadyCallback cb);

    void requestQqSongInfoAsync(const std::wstring& title, const std::wstring& artist,
                                int64_t durationMs, SongInfoCallback cb,
                                const std::wstring& album = {});

    // 保留手动搜索后端 3 接口：流式并发候选检索、异步拉取预览歌词、按歌持久化手动选词。
    void searchCandidatesStreamAsync(const std::wstring& title, const std::wstring& artist,
                                     SearchBatchCallback cb, SmtcPlayerType player);
    void cancelSearchCandidates();
    void fetchLyricAsync(const SearchCandidate& cand, FetchCallback cb,
                         int64_t playbackDurationMs = 0);
    void setManualOverride(const std::wstring& title, const std::wstring& artist,
                           int64_t durationMs, std::vector<LyricLine> lines, SongInfo info,
                           SmtcPlayerType player, const std::wstring& album);

    void setManualOverrideDir(const std::wstring& dir);

    static std::wstring makeKey(const std::wstring& title, const std::wstring& artist,
                                int64_t durationMs);
    static std::wstring makeSpotifyKey(const std::wstring& title, const std::wstring& artist,
                                       const std::wstring& album, int64_t durationMs);
    static std::wstring makeSaltPlayerKey(const std::wstring& title, const std::wstring& artist,
                                          const std::wstring& album, int64_t durationMs);
    static std::wstring makeGenericKey(const std::wstring& title, const std::wstring& artist,
                                       const std::wstring& album, int64_t durationMs);
    static int findLine(const std::vector<LyricLine>& lines, int64_t positionMs);

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

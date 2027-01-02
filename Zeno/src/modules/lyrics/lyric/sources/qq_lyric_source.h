#pragma once

#include "lyric/lyric_http.h"
#include "lyric/lyric_matching.h"
#include "lyric/lyric_provider.h"

#include <curl/curl.h>

#include <atomic>
#include <cstdint>
#include <string>
#include <utility>
#include <vector>

namespace lyric_detail {

struct QqCandidate {
    std::string songmid;
    std::string songid;
    std::string albummid;
    std::wstring name;
    std::wstring singer;
    std::wstring album;
    int64_t intervalMs = 0;
};

bool parseQqSearchV2Response(const std::string& body, std::vector<QqCandidate>& out,
                             int* apiCodeOut = nullptr);
bool parseQqDownloadResponse(const std::string& body, std::vector<LyricLine>& out);

bool searchQqSongs(CURL* curl, const std::wstring& query, std::vector<QqCandidate>& out,
                   const LyricRequest* request = nullptr,
                   const std::atomic<bool>* cancel = nullptr, long timeoutMs = 0);
std::vector<std::pair<int, const QqCandidate*>> rankQqCandidates(
    const MatchQuery& q, std::vector<QqCandidate>& candidates);

bool downloadQqQrc(CURL* curl, const std::string& songid, std::vector<LyricLine>& out,
                   const LyricRequest* request = nullptr,
                   const std::atomic<bool>* cancel = nullptr, long timeoutMs = 0);
bool downloadQqLrc(CURL* curl, const std::string& songmid, std::vector<LyricLine>& out,
                   const LyricRequest* request = nullptr,
                   const std::atomic<bool>* cancel = nullptr, long timeoutMs = 0);
void fillQqSongInfo(CURL* curl, const std::wstring& title, const std::wstring& artist,
                    int64_t durationMs, SongInfo& info,
                    const LyricRequest* request = nullptr,
                    const std::atomic<bool>* cancel = nullptr, long timeoutMs = 0,
                    size_t maxVariants = 0, const std::wstring& album = {});

} // namespace lyric_detail

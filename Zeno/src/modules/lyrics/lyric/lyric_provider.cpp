#include "lyric/lyric_provider.h"

#include "logging/runtime_logger.h"
#include "lyric/lyric_http.h"
#include "lyric/lyric_matching.h"
#include "lyric/soda_lyric_timing.h"
#include "lyric/sources/kugou_lyric_source.h"
#include "lyric/sources/lrclib_lyric_source.h"
#include "lyric/sources/netease_lyric_source.h"
#include "lyric/sources/qq_lyric_source.h"
#include "lyric/sources/soda_lyric_source.h"
#include "media/player_source.h"
#include "util/background_threads.h"

#include <curl/curl.h>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <list>
#include <memory>
#include <mutex>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <utility>

namespace {

constexpr size_t kCacheCapacity = 32;
constexpr long kAutoOnlineTimeoutMs = 4500;
constexpr long kLrclibAutoTimeoutMs = 4000;
constexpr long kManualSearchTimeoutMs = 5000;
constexpr long kManualLrclibTimeoutMs = 4500;

struct ThreadJoinGuard {
    std::vector<std::thread>& threads;
    ~ThreadJoinGuard() {
        for (auto& t : threads) {
            if (t.joinable())
                t.join();
        }
    }
};

std::wstring candidateDedupKey(const SearchCandidate& candidate) {
    std::wstring id;
    switch (candidate.source) {
    case LyricSource::Krc:
        id = candidate.kugouHash;
        break;
    case LyricSource::Qrc:
        id = candidate.songid;
        break;
    case LyricSource::Lrc:
        id = candidate.songmid;
        break;
    case LyricSource::Yrc:
        id = candidate.neteaseSongId;
        break;
    case LyricSource::Soda:
        id = candidate.sodaSongId;
        break;
    case LyricSource::Lrclib:
        id = std::to_wstring(candidate.lrclibId);
        break;
    }
    return std::to_wstring(static_cast<int>(candidate.source)) + L"|" + id;
}

struct CacheEntry {
    std::vector<LyricLine> lines;
    SongInfo info;
};

std::wstring sanitizeFileName(const std::wstring& s) {
    std::wstring out;
    out.reserve(s.size());
    for (wchar_t ch : s) {
        if (ch == L'\\' || ch == L'/' || ch == L':' || ch == L'*' || ch == L'?' || ch == L'"' ||
            ch == L'<' || ch == L'>' || ch == L'|' || ch < 0x20)
            out.push_back(L'_');
        else
            out.push_back(ch);
    }
    while (!out.empty() && (out.back() == L' ' || out.back() == L'.'))
        out.pop_back();
    if (out.size() > 50)
        out.resize(50);
    return out.empty() ? L"lyric" : out;
}

uint64_t fnv1a64(const std::string& s) {
    uint64_t h = 14695981039346656037ull;
    for (unsigned char c : s) {
        h ^= c;
        h *= 1099511628211ull;
    }
    return h;
}

std::wstring manualFileName(const std::wstring& title, const std::wstring& artist,
                            const std::wstring& key, SmtcPlayerType player) {
    const std::wstring readable = sanitizeFileName(title + L" - " + artist);
    wchar_t hex[17];
    std::swprintf(hex, 17, L"%016llx",
                  static_cast<unsigned long long>(fnv1a64(lyric_detail::toUtf8(key))));
    const wchar_t* prefix = player == SmtcPlayerType::Spotify    ? L"spotify-"
                            : player == SmtcPlayerType::SaltPlayer ? L"saltplayer-"
                            : player_source::usesGenericLyricIdentity(player) ? L"generic-"
                            : player == SmtcPlayerType::Soda       ? L"soda-"
                            : player == SmtcPlayerType::NetEase    ? L"netease-"
                                                                   : L"qq-";
    return std::wstring(prefix) + readable + L"-" + hex + L".json";
}

} // namespace

struct LyricProvider::Impl {
    mutable std::mutex mtx;
    std::unordered_map<std::wstring, CacheEntry> cache;
    std::unordered_map<std::wstring, CacheEntry> manualOverrides;
    std::wstring overrideDir;
    std::list<std::wstring> lru;
    std::unordered_map<std::wstring, std::list<std::wstring>::iterator> lruIt;
    std::atomic<uint64_t> generation{0};
    std::atomic<uint64_t> searchGeneration{0};
    BackgroundThreads threads;

    ~Impl() {
        lyric_detail::setLyricShutdown(true);
        threads.stopAndJoin();
    }

    bool cacheGet(const std::wstring& key, CacheEntry& out) {
        const auto it = cache.find(key);
        if (it == cache.end())
            return false;
        lru.erase(lruIt[key]);
        lru.push_front(key);
        lruIt[key] = lru.begin();
        out = it->second;
        return true;
    }

    void cachePut(const std::wstring& key, CacheEntry entry) {
        cache[key] = std::move(entry);
        const auto it = lruIt.find(key);
        if (it != lruIt.end())
            lru.erase(it->second);
        lru.push_front(key);
        lruIt[key] = lru.begin();
        while (lru.size() > kCacheCapacity) {
            const std::wstring victim = lru.back();
            cache.erase(victim);
            lruIt.erase(victim);
            lru.pop_back();
        }
    }

    std::wstring overrideFilePath(const std::wstring& key, const std::wstring& title,
                                  const std::wstring& artist, SmtcPlayerType player) const {
        if (overrideDir.empty())
            return {};
        return overrideDir + L"\\" + manualFileName(title, artist, key, player);
    }

    bool loadOverrideFile(const std::wstring& path, CacheEntry& entry) {
        try {
            std::ifstream f(std::filesystem::path(path), std::ios::binary);
            if (!f)
                return false;
            auto e = nlohmann::json::parse(f, nullptr, false);
            if (e.is_discarded() || !e.is_object())
                return false;
            entry.info.songmid = lyric_detail::toWide(e.value("songmid", std::string()));
            entry.info.albummid = lyric_detail::toWide(e.value("albummid", std::string()));
            entry.info.neteaseSongId =
                lyric_detail::toWide(e.value("neteaseSongId", std::string()));
            if (e["lines"].is_array()) {
                for (const auto& l : e["lines"]) {
                    if (!l.is_array() || l.size() < 2)
                        continue;
                    LyricLine line{l[0].get<int64_t>(),
                                   lyric_detail::toWide(l[1].get<std::string>()),
                                   {}};
                    if (l.size() >= 3 && l[2].is_array()) {
                        for (const auto& c : l[2]) {
                            if (!c.is_array() || c.size() < 3)
                                continue;
                            line.chars.push_back(
                                {c[0].get<int64_t>(), c[1].get<int64_t>(),
                                 lyric_detail::toWide(c[2].get<std::string>())});
                        }
                    }
                    entry.lines.push_back(std::move(line));
                }
            }
            return !entry.lines.empty();
        } catch (...) {
            return false;
        }
    }

    void saveOverrideFile(const std::wstring& path, const std::wstring& title,
                          const std::wstring& artist, int64_t durationMs,
                          const CacheEntry& entry) {
        try {
            std::filesystem::create_directories(std::filesystem::path(path).parent_path());
            nlohmann::json e;
            e["title"] = lyric_detail::toUtf8(title);
            e["artist"] = lyric_detail::toUtf8(artist);
            e["durationMs"] = durationMs;
            e["songmid"] = lyric_detail::toUtf8(entry.info.songmid);
            e["albummid"] = lyric_detail::toUtf8(entry.info.albummid);
            e["neteaseSongId"] = lyric_detail::toUtf8(entry.info.neteaseSongId);
            nlohmann::json arr = nlohmann::json::array();
            for (const auto& l : entry.lines) {
                nlohmann::json chars = nlohmann::json::array();
                for (const auto& c : l.chars)
                    chars.push_back({c.startMs, c.endMs, lyric_detail::toUtf8(c.text)});
                arr.push_back({l.ms, lyric_detail::toUtf8(l.text), std::move(chars)});
            }
            e["lines"] = std::move(arr);
            std::ofstream f(std::filesystem::path(path), std::ios::binary | std::ios::trunc);
            f << e.dump(2);
        } catch (...) {
        }
    }

    bool manualOverrideGet(const std::wstring& key, const std::wstring& title,
                           const std::wstring& artist, SmtcPlayerType player, CacheEntry& out) {
        const auto it = manualOverrides.find(key);
        if (it != manualOverrides.end()) {
            out = it->second;
            return true;
        }
        const std::wstring path = overrideFilePath(key, title, artist, player);
        if (path.empty())
            return false;
        CacheEntry entry;
        if (!loadOverrideFile(path, entry))
            return false;
        manualOverrides[key] = entry;
        out = std::move(entry);
        return true;
    }

    bool fetchNetease(const std::wstring& songId, std::vector<LyricLine>& out, SongInfo& info) {
        if (songId.empty())
            return false;
        CURL* curl = curl_easy_init();
        if (!curl)
            return false;
        const bool ok = lyric_detail::downloadNeteaseLyric(curl, songId, out);
        curl_easy_cleanup(curl);
        if (ok) {
            info.neteaseSongId = songId;
            info.lyricOrigin = LyricOrigin::Netease;
        }
        return ok;
    }

    bool fetchOnline(const std::wstring& title, const std::wstring& artist,
                     const std::wstring& album, int64_t durationMs, std::vector<LyricLine>& out,
                     SongInfo& info, SmtcPlayerType player,
                     const lyric_detail::LyricRequest& request) {
        if (title.empty() || request.cancelled())
            return false;
        out.clear();
        info = {};

        const lyric_detail::MatchQuery q{title, artist, durationMs,
                                         lyric_detail::extractVersionTags(title), album};
        const std::vector<lyric_detail::SearchVariant> variants =
            lyric_detail::buildSearchVariants(q);
        const bool preferQq = (player == SmtcPlayerType::QQMusic);

        struct WorkerOutcome {
            bool done = false;
            bool ok = false;
            bool isWordSync = false;
            int matchScore = 0;
            std::vector<LyricLine> lines;
            SongInfo info;
        };

        // 第一波受控并发：酷狗、QQ（QRC/LRC）、网易云
        {
            std::atomic<bool> wave1Cancel{false};
            std::mutex waveMtx;
            std::condition_variable waveCv;
            WorkerOutcome kugouOutcome;
            WorkerOutcome qqOutcome;
            WorkerOutcome neteaseOutcome;
            std::string bestQqSongmid;
            std::string bestQqAlbummid;
            int bestQqScore = 0;
            const bool runNetease = player != SmtcPlayerType::NetEase;
            if (!runNetease)
                neteaseOutcome.done = true;

            std::vector<std::thread> wave1Threads;
            ThreadJoinGuard wave1Join{wave1Threads};
            wave1Threads.reserve(runNetease ? 3 : 2);

            wave1Threads.emplace_back([&]() {
                bool ok = false;
                int localMatchScore = 0;
                std::vector<LyricLine> lines;
                SongInfo localInfo;
                const std::unique_ptr<CURL, decltype(&curl_easy_cleanup)> handle(
                    curl_easy_init(), curl_easy_cleanup);
                CURL* curl = handle.get();
                if (curl && !request.cancelled() && !wave1Cancel.load()) {
                    std::unordered_set<std::wstring> searchedQueries;
                    std::unordered_set<std::string> attemptedHashes;
                    for (const auto& variant : variants) {
                        if (request.cancelled() || wave1Cancel.load())
                            break;
                        const std::wstring queryKey =
                            lyric_detail::lowerW(lyric_detail::makeSearchQuery(variant));
                        if (!searchedQueries.insert(queryKey).second)
                            continue;
                        std::vector<lyric_detail::KugouSong> songs;
                        if (!lyric_detail::kugouSearchSongs(curl, variant.title, variant.artist, 10,
                                                            songs, &request, &wave1Cancel,
                                                            kAutoOnlineTimeoutMs))
                            continue;
                        const auto ranked = lyric_detail::rankKugouCandidates(q, songs);
                        for (const auto& [score, song] : ranked) {
                            if (request.cancelled() || wave1Cancel.load())
                                break;
                            if (!attemptedHashes.insert(song->hash).second)
                                continue;
                            lines.clear();
                            const int64_t lyricDuration =
                                q.durationMs > 0 ? q.durationMs : song->durationMs;
                            if (lyric_detail::fetchKrcByHash(curl, song->hash, lyricDuration, lines,
                                                             &request, &wave1Cancel,
                                                             kAutoOnlineTimeoutMs) &&
                                !lines.empty()) {
                                localInfo.lyricOrigin = LyricOrigin::Kugou;
                                localInfo.matchedTitle = song->name;
                                localInfo.matchedArtist = song->singer;
                                localInfo.matchedDurationMs = song->durationMs;
                                localMatchScore = score;
                                ok = true;
                                break;
                            }
                        }
                        if (ok)
                            break;
                    }
                }
                {
                    std::lock_guard<std::mutex> lk(waveMtx);
                    kugouOutcome.done = true;
                    kugouOutcome.ok = ok;
                    kugouOutcome.isWordSync = ok;
                    kugouOutcome.matchScore = localMatchScore;
                    if (ok) {
                        kugouOutcome.lines = std::move(lines);
                        kugouOutcome.info = std::move(localInfo);
                    }
                }
                waveCv.notify_all();
            });

            wave1Threads.emplace_back([&]() {
                bool ok = false;
                bool isQrc = false;
                int localMatchScore = 0;
                std::vector<LyricLine> lines;
                SongInfo localInfo;
                std::string seenSongmid;
                std::string seenAlbummid;
                int seenBestScore = 0;
                const std::unique_ptr<CURL, decltype(&curl_easy_cleanup)> handle(
                    curl_easy_init(), curl_easy_cleanup);
                CURL* curl = handle.get();
                if (curl && !request.cancelled() && !wave1Cancel.load()) {
                    std::vector<std::vector<lyric_detail::QqCandidate>> cachedCandidates;
                    cachedCandidates.reserve(variants.size());
                    std::unordered_set<std::wstring> searchedQueries;
                    std::unordered_set<std::string> attemptedQrcIds;
                    std::unordered_set<std::string> attemptedLrcMids;
                    for (const auto& variant : variants) {
                        if (request.cancelled() || wave1Cancel.load())
                            break;
                        const std::wstring keyword = lyric_detail::makeSearchQuery(variant);
                        if (!searchedQueries.insert(lyric_detail::lowerW(keyword)).second)
                            continue;
                        std::vector<lyric_detail::QqCandidate> cands;
                        if (!lyric_detail::searchQqSongs(curl, keyword, cands, &request,
                                                         &wave1Cancel, kAutoOnlineTimeoutMs))
                            continue;
                        const auto ranked = lyric_detail::rankQqCandidates(q, cands);
                        if (!ranked.empty() && ranked.front().first > seenBestScore) {
                            seenBestScore = ranked.front().first;
                            seenSongmid = ranked.front().second->songmid;
                            seenAlbummid.clear();
                            for (const auto& [sc, cand] : ranked) {
                                (void)sc;
                                if (!cand->albummid.empty() &&
                                    cand->albummid.find_first_not_of('0') != std::string::npos) {
                                    seenAlbummid = cand->albummid;
                                    break;
                                }
                            }
                        }
                        for (const auto& [score, candidate] : ranked) {
                            if (request.cancelled() || wave1Cancel.load())
                                break;
                            if (candidate->songid.empty() ||
                                !attemptedQrcIds.insert(candidate->songid).second)
                                continue;
                            lines.clear();
                            if (lyric_detail::downloadQqQrc(curl, candidate->songid, lines,
                                                            &request, &wave1Cancel,
                                                            kAutoOnlineTimeoutMs) &&
                                !lines.empty()) {
                                localInfo.songmid = lyric_detail::toWide(candidate->songmid);
                                localInfo.albummid = lyric_detail::toWide(candidate->albummid);
                                localInfo.lyricOrigin = LyricOrigin::QqMusic;
                                localInfo.matchedTitle = candidate->name;
                                localInfo.matchedArtist = candidate->singer;
                                localInfo.matchedDurationMs = candidate->intervalMs;
                                localMatchScore = score;
                                ok = true;
                                isQrc = true;
                                break;
                            }
                        }
                        if (ok)
                            break;
                        cachedCandidates.push_back(std::move(cands));
                    }
                    if (!ok && !request.cancelled() && !wave1Cancel.load()) {
                        for (auto& cands : cachedCandidates) {
                            if (request.cancelled() || wave1Cancel.load())
                                break;
                            const auto ranked = lyric_detail::rankQqCandidates(q, cands);
                            for (const auto& [score, candidate] : ranked) {
                                if (request.cancelled() || wave1Cancel.load())
                                    break;
                                if (candidate->songmid.empty() ||
                                    !attemptedLrcMids.insert(candidate->songmid).second)
                                    continue;
                                lines.clear();
                                if (lyric_detail::downloadQqLrc(curl, candidate->songmid, lines,
                                                                &request, &wave1Cancel,
                                                                kAutoOnlineTimeoutMs) &&
                                    !lines.empty()) {
                                    localInfo.songmid = lyric_detail::toWide(candidate->songmid);
                                    localInfo.albummid = lyric_detail::toWide(candidate->albummid);
                                    localInfo.lyricOrigin = LyricOrigin::QqMusic;
                                    localInfo.matchedTitle = candidate->name;
                                    localInfo.matchedArtist = candidate->singer;
                                    localInfo.matchedDurationMs = candidate->intervalMs;
                                    localMatchScore = score;
                                    ok = true;
                                    isQrc = false;
                                    break;
                                }
                            }
                            if (ok)
                                break;
                        }
                    }
                }
                {
                    std::lock_guard<std::mutex> lk(waveMtx);
                    if (seenBestScore > bestQqScore) {
                        bestQqScore = seenBestScore;
                        bestQqSongmid = std::move(seenSongmid);
                        bestQqAlbummid = std::move(seenAlbummid);
                    }
                    qqOutcome.done = true;
                    qqOutcome.ok = ok;
                    qqOutcome.isWordSync = isQrc;
                    qqOutcome.matchScore = localMatchScore;
                    if (ok) {
                        qqOutcome.lines = std::move(lines);
                        qqOutcome.info = std::move(localInfo);
                    }
                }
                waveCv.notify_all();
            });

            if (runNetease) {
                wave1Threads.emplace_back([&]() {
                    bool ok = false;
                    int localMatchScore = 0;
                    std::vector<LyricLine> lines;
                    SongInfo localInfo;
                    const std::unique_ptr<CURL, decltype(&curl_easy_cleanup)> handle(
                        curl_easy_init(), curl_easy_cleanup);
                    CURL* curl = handle.get();
                    if (curl && !request.cancelled() && !wave1Cancel.load()) {
                        ok = lyric_detail::fetchNeteaseByMetadata(
                            curl, q, lines, request, localInfo, &wave1Cancel, kAutoOnlineTimeoutMs,
                            &localMatchScore);
                        if (ok)
                            localInfo.lyricOrigin = LyricOrigin::Netease;
                    }
                    {
                        std::lock_guard<std::mutex> lk(waveMtx);
                        neteaseOutcome.done = true;
                        neteaseOutcome.ok = ok;
                        neteaseOutcome.isWordSync =
                            ok && std::any_of(lines.begin(), lines.end(),
                                              [](const LyricLine& l) { return !l.chars.empty(); });
                        neteaseOutcome.matchScore = localMatchScore;
                        if (ok) {
                            neteaseOutcome.lines = std::move(lines);
                            neteaseOutcome.info = std::move(localInfo);
                        }
                    }
                    waveCv.notify_all();
                });
            }

            enum class Chosen { None, Kugou, Qq, Netease };
            Chosen chosen = Chosen::None;
            std::chrono::steady_clock::time_point graceDeadline{};
            bool graceArmed = false;
            const auto isHighConfidence = [](const WorkerOutcome& outcome) {
                return outcome.ok && outcome.matchScore >= lyric_detail::kImmediateAcceptScore;
            };

            {
                std::unique_lock<std::mutex> lk(waveMtx);
                while (true) {
                    if (request.cancelled()) {
                        wave1Cancel.store(true);
                        break;
                    }
                    if (preferQq) {
                        // QQ 音乐播放时同源优先：QQ 拿到高置信度 QRC 直接采用，不再等酷狗截胡
                        if (isHighConfidence(qqOutcome) && qqOutcome.isWordSync) {
                            chosen = Chosen::Qq;
                            wave1Cancel.store(true);
                            break;
                        }
                        if (qqOutcome.done && (!qqOutcome.ok || !qqOutcome.isWordSync) &&
                            isHighConfidence(kugouOutcome) &&
                            (!qqOutcome.ok || kugouOutcome.matchScore >= qqOutcome.matchScore - 3)) {
                            chosen = Chosen::Kugou;
                            wave1Cancel.store(true);
                            break;
                        }
                        if (kugouOutcome.done && qqOutcome.done && !kugouOutcome.ok &&
                            !qqOutcome.ok && neteaseOutcome.ok) {
                            chosen = Chosen::Netease;
                            wave1Cancel.store(true);
                            break;
                        }
                        if (isHighConfidence(kugouOutcome) && !qqOutcome.done) {
                            const auto now = std::chrono::steady_clock::now();
                            if (!graceArmed) {
                                graceArmed = true;
                                graceDeadline = now + std::chrono::milliseconds(800);
                            }
                            if (now >= graceDeadline) {
                                chosen = Chosen::Kugou;
                                wave1Cancel.store(true);
                                break;
                            }
                            waveCv.wait_until(lk, graceDeadline);
                            continue;
                        }
                    } else {
                        if (isHighConfidence(kugouOutcome)) {
                            chosen = Chosen::Kugou;
                            wave1Cancel.store(true);
                            break;
                        }
                        if (kugouOutcome.done && !isHighConfidence(kugouOutcome) &&
                            isHighConfidence(qqOutcome)) {
                            chosen = Chosen::Qq;
                            wave1Cancel.store(true);
                            break;
                        }
                        if (kugouOutcome.done && qqOutcome.done && !kugouOutcome.ok &&
                            !qqOutcome.ok && neteaseOutcome.ok) {
                            chosen = Chosen::Netease;
                            wave1Cancel.store(true);
                            break;
                        }
                        if (isHighConfidence(qqOutcome) && qqOutcome.isWordSync &&
                            !kugouOutcome.done) {
                            const auto now = std::chrono::steady_clock::now();
                            if (!graceArmed) {
                                graceArmed = true;
                                graceDeadline = now + std::chrono::milliseconds(600);
                            }
                            if (now >= graceDeadline) {
                                chosen = Chosen::Qq;
                                wave1Cancel.store(true);
                                break;
                            }
                            waveCv.wait_until(lk, graceDeadline);
                            continue;
                        }
                    }
                    if (kugouOutcome.done && qqOutcome.done && neteaseOutcome.done)
                        break;
                    waveCv.wait_for(lk, std::chrono::milliseconds(100));
                }
            }
            wave1Cancel.store(true);
            for (auto& t : wave1Threads) {
                if (t.joinable())
                    t.join();
            }
            if (request.cancelled())
                return false;

            if (chosen == Chosen::None) {
                // 综合匹配分、逐字能力与同源偏好择优，确保高精准匹配（如 Live 专辑/时长吻合）胜出
                auto effectiveRank = [&](const WorkerOutcome& outcome, bool isPreferredSource) {
                    if (!outcome.ok)
                        return -1;
                    return outcome.matchScore * 10 + (outcome.isWordSync ? 30 : 0) +
                           (isPreferredSource ? 20 : 0);
                };
                const int qqRank = effectiveRank(qqOutcome, preferQq);
                const int kgRank = effectiveRank(kugouOutcome, !preferQq);
                const int neRank = effectiveRank(neteaseOutcome, false);
                if (qqRank >= kgRank && qqRank >= neRank && qqRank >= 0)
                    chosen = Chosen::Qq;
                else if (kgRank >= qqRank && kgRank >= neRank && kgRank >= 0)
                    chosen = Chosen::Kugou;
                else if (neRank >= 0)
                    chosen = Chosen::Netease;
            }

            if (chosen == Chosen::Kugou) {
                out = std::move(kugouOutcome.lines);
                info = std::move(kugouOutcome.info);
                if (!bestQqSongmid.empty())
                    info.songmid = lyric_detail::toWide(bestQqSongmid);
                if (!bestQqAlbummid.empty())
                    info.albummid = lyric_detail::toWide(bestQqAlbummid);
                return !request.cancelled();
            }
            if (chosen == Chosen::Qq) {
                out = std::move(qqOutcome.lines);
                info = std::move(qqOutcome.info);
                return true;
            }
            if (chosen == Chosen::Netease) {
                out = std::move(neteaseOutcome.lines);
                info = std::move(neteaseOutcome.info);
                return true;
            }
        }

        if (request.cancelled())
            return false;

        // 第二波受控并发：LRCLIB 与汽水
        {
            std::atomic<bool> wave2Cancel{false};
            std::mutex waveMtx;
            std::condition_variable waveCv;
            WorkerOutcome lrclibOutcome;
            WorkerOutcome sodaOutcome;
            const bool runSoda = player != SmtcPlayerType::Soda;
            if (!runSoda)
                sodaOutcome.done = true;

            std::vector<std::thread> wave2Threads;
            ThreadJoinGuard wave2Join{wave2Threads};
            wave2Threads.reserve(runSoda ? 2 : 1);

            wave2Threads.emplace_back([&]() {
                SongInfo localInfo;
                auto lines = lyric_detail::fetchLrclib(title, artist, album, durationMs, request,
                                                       localInfo, &wave2Cancel,
                                                       kLrclibAutoTimeoutMs);
                const bool ok = !lines.empty();
                if (ok)
                    localInfo.lyricOrigin = LyricOrigin::Lrclib;
                {
                    std::lock_guard<std::mutex> lk(waveMtx);
                    lrclibOutcome.done = true;
                    lrclibOutcome.ok = ok;
                    if (ok) {
                        lrclibOutcome.lines = std::move(lines);
                        lrclibOutcome.info = std::move(localInfo);
                    }
                }
                waveCv.notify_all();
            });

            if (runSoda) {
                wave2Threads.emplace_back([&]() {
                    SongInfo localInfo;
                    std::vector<LyricLine> lines;
                    bool ok = false;
                    if (!request.cancelled() && !wave2Cancel.load()) {
                        ok = lyric_detail::fetchSodaLyrics(title, artist, durationMs, lines,
                                                           request, localInfo, &wave2Cancel,
                                                           kAutoOnlineTimeoutMs);
                        if (ok)
                            localInfo.lyricOrigin = LyricOrigin::Soda;
                    }
                    {
                        std::lock_guard<std::mutex> lk(waveMtx);
                        sodaOutcome.done = true;
                        sodaOutcome.ok = ok;
                        if (ok) {
                            sodaOutcome.lines = std::move(lines);
                            sodaOutcome.info = std::move(localInfo);
                        }
                    }
                    waveCv.notify_all();
                });
            }

            {
                std::unique_lock<std::mutex> lk(waveMtx);
                while (true) {
                    if (request.cancelled()) {
                        wave2Cancel.store(true);
                        break;
                    }
                    if (lrclibOutcome.ok) {
                        wave2Cancel.store(true);
                        break;
                    }
                    if (lrclibOutcome.done && sodaOutcome.done)
                        break;
                    waveCv.wait_for(lk, std::chrono::milliseconds(100));
                }
            }
            wave2Cancel.store(true);
            for (auto& t : wave2Threads) {
                if (t.joinable())
                    t.join();
            }
            if (request.cancelled())
                return false;

            if (lrclibOutcome.ok) {
                out = std::move(lrclibOutcome.lines);
                info = std::move(lrclibOutcome.info);
                return true;
            }
            if (sodaOutcome.ok) {
                out = std::move(sodaOutcome.lines);
                info = std::move(sodaOutcome.info);
                return true;
            }
        }
        return false;
    }
};

LyricProvider::LyricProvider() : impl_(std::make_unique<Impl>()) {
    lyric_detail::setLyricShutdown(false);
    curl_global_init(CURL_GLOBAL_DEFAULT);
}

LyricProvider::~LyricProvider() = default;

std::wstring LyricProvider::makeKey(const std::wstring& title, const std::wstring& artist,
                                    int64_t durationMs) {
    const int64_t bucket = durationMs > 0 ? (durationMs / 5000) : -1;
    return title + L"|" + artist + L"|" + std::to_wstring(bucket);
}

std::wstring LyricProvider::makeSpotifyKey(const std::wstring& title, const std::wstring& artist,
                                           const std::wstring& album, int64_t durationMs) {
    return L"spotify|" + makeKey(title, artist, durationMs) + L"|" + album;
}

std::wstring LyricProvider::makeSaltPlayerKey(const std::wstring& title,
                                              const std::wstring& artist,
                                              const std::wstring& album, int64_t durationMs) {
    return L"saltplayer|" + makeKey(title, artist, durationMs) + L"|" + album;
}

std::wstring LyricProvider::makeGenericKey(const std::wstring& title, const std::wstring& artist,
                                           const std::wstring& album, int64_t durationMs) {
    return L"generic|" + makeKey(title, artist, durationMs) + L"|" + album;
}

int LyricProvider::findLine(const std::vector<LyricLine>& lines, int64_t positionMs) {
    if (lines.empty())
        return -1;
    auto it = std::upper_bound(lines.begin(), lines.end(), positionMs,
                               [](int64_t pos, const LyricLine& l) { return pos < l.ms; });
    if (it == lines.begin())
        return -1;
    return static_cast<int>(std::distance(lines.begin(), it)) - 1;
}

void LyricProvider::requestAsync(const std::wstring& title, const std::wstring& artist,
                                 int64_t durationMs, ReadyCallback cb, RequestSource source,
                                 const std::wstring& album) {
    const SmtcPlayerType player = source == RequestSource::SaltPlayer ? SmtcPlayerType::SaltPlayer
                                  : source == RequestSource::Spotify  ? SmtcPlayerType::Spotify
                                  : source == RequestSource::KuGou    ? SmtcPlayerType::KuGou
                                  : source == RequestSource::Generic  ? SmtcPlayerType::Generic
                                                                      : SmtcPlayerType::QQMusic;
    const std::wstring key =
        source == RequestSource::SaltPlayer ? makeSaltPlayerKey(title, artist, album, durationMs)
        : source == RequestSource::Spotify  ? makeSpotifyKey(title, artist, album, durationMs)
        : (source == RequestSource::KuGou || source == RequestSource::Generic)
            ? makeGenericKey(title, artist, album, durationMs)
            : makeKey(title, artist, durationMs);
    const uint64_t gen = ++impl_->generation;
    Impl* impl = impl_.get();
    impl->threads.start([impl, gen, key, title, artist, album, durationMs, player,
                         cb = std::move(cb)](const std::atomic<bool>&) mutable {
        const lyric_detail::LyricRequest request{impl->generation, gen};
        LyricResult ready;
        {
            std::lock_guard<std::mutex> lk(impl->mtx);
            if (impl->generation != gen)
                return;
            CacheEntry entry;
            if (impl->manualOverrideGet(key, title, artist, player, entry)) {
                ready = {true, std::move(entry.lines), std::move(entry.info), true, false};
            } else if (impl->cacheGet(key, entry)) {
                ready = {true, std::move(entry.lines), std::move(entry.info), false, true};
            }
        }
        if (ready.ok) {
            if (impl->generation == gen && cb)
                cb(std::move(ready));
            return;
        }
        std::vector<LyricLine> result;
        SongInfo info;
        const bool ok =
            impl->fetchOnline(title, artist, album, durationMs, result, info, player, request);
        if (impl->generation != gen)
            return;
        if (ok) {
            std::lock_guard<std::mutex> lk(impl->mtx);
            if (impl->generation == gen)
                impl->cachePut(key, CacheEntry{result, info});
        }
        if (impl->generation == gen && cb)
            cb(LyricResult{ok, std::move(result), std::move(info), false, false});
    });
}

void LyricProvider::requestNeteaseAsync(const std::wstring& songId, const std::wstring& title,
                                        const std::wstring& artist, const std::wstring& album,
                                        int64_t durationMs, ReadyCallback cb) {
    const std::wstring key =
        songId.empty() ? L"netease|" + makeKey(title, artist, durationMs) + L'|' + album
                       : L"netease|" + songId;
    const uint64_t gen = ++impl_->generation;
    Impl* impl = impl_.get();
    impl->threads.start([impl, gen, key, songId, title, artist, album, durationMs,
                         cb = std::move(cb)](const std::atomic<bool>&) mutable {
        const lyric_detail::LyricRequest request{impl->generation, gen};
        LyricResult ready;
        {
            std::lock_guard<std::mutex> lk(impl->mtx);
            if (impl->generation != gen)
                return;
            CacheEntry entry;
            if (impl->manualOverrideGet(key, title, artist, SmtcPlayerType::NetEase, entry)) {
                ready = {true, std::move(entry.lines), std::move(entry.info), true, false};
            } else if (impl->cacheGet(key, entry)) {
                ready = {true, std::move(entry.lines), std::move(entry.info), false, true};
            }
        }
        if (ready.ok) {
            if (impl->generation == gen && cb)
                cb(std::move(ready));
            return;
        }
        std::vector<LyricLine> result;
        SongInfo info;
        bool ok = !songId.empty() && impl->fetchNetease(songId, result, info);
        if (ok) {
            info.matchedTitle = title;
            info.matchedArtist = artist;
            info.matchedDurationMs = durationMs;
        } else if (!request.cancelled()) {
            ok = impl->fetchOnline(title, artist, album, durationMs, result, info,
                                   SmtcPlayerType::NetEase, request);
        }
        if (impl->generation != gen)
            return;
        if (ok) {
            std::lock_guard<std::mutex> lk(impl->mtx);
            if (impl->generation == gen)
                impl->cachePut(key, CacheEntry{result, info});
        }
        if (impl->generation == gen && cb)
            cb(LyricResult{ok, std::move(result), std::move(info), false, false});
    });
}

void LyricProvider::requestSodaAsync(const std::wstring& title, const std::wstring& artist,
                                     const std::wstring& album, int64_t durationMs,
                                     ReadyCallback cb) {
    const std::wstring key = L"soda|" + makeKey(title, artist, durationMs);
    const uint64_t gen = ++impl_->generation;
    Impl* impl = impl_.get();
    impl->threads.start([impl, gen, key, title, artist, album, durationMs,
                         cb = std::move(cb)](const std::atomic<bool>&) mutable {
        const lyric_detail::LyricRequest request{impl->generation, gen};
        LyricResult ready;
        {
            std::lock_guard<std::mutex> lk(impl->mtx);
            if (impl->generation != gen)
                return;
            CacheEntry entry;
            if (impl->manualOverrideGet(key, title, artist, SmtcPlayerType::Soda, entry)) {
                ready = {true, std::move(entry.lines), std::move(entry.info), true, false};
            } else if (impl->cacheGet(key, entry)) {
                ready = {true, std::move(entry.lines), std::move(entry.info), false, true};
            }
        }
        if (ready.ok) {
            if (impl->generation == gen && cb)
                cb(std::move(ready));
            return;
        }
        std::vector<LyricLine> result;
        SongInfo info;
        bool ok = lyric_detail::fetchSodaLyrics(title, artist, durationMs, result, request, info,
                                                nullptr, kAutoOnlineTimeoutMs);
        if (ok)
            info.lyricOrigin = LyricOrigin::Soda;
        if (!ok && !request.cancelled()) {
            ok = impl->fetchOnline(title, artist, album, durationMs, result, info,
                                   SmtcPlayerType::Soda, request);
        }
        if (impl->generation != gen)
            return;
        if (ok) {
            std::lock_guard<std::mutex> lk(impl->mtx);
            if (impl->generation == gen)
                impl->cachePut(key, CacheEntry{result, info});
        }
        if (impl->generation == gen && cb)
            cb(LyricResult{ok, std::move(result), std::move(info), false, false});
    });
}

void LyricProvider::requestQqSongInfoAsync(const std::wstring& title, const std::wstring& artist,
                                           int64_t durationMs, SongInfoCallback cb,
                                           const std::wstring& album) {
    impl_->threads.start(
        [title, artist, durationMs, album, cb = std::move(cb)](const std::atomic<bool>&) mutable {
            SongInfo info;
            CURL* curl = curl_easy_init();
            if (curl) {
                lyric_detail::fillQqSongInfo(curl, title, artist, durationMs, info, nullptr,
                                             nullptr, 4500, 0, album);
                curl_easy_cleanup(curl);
            }
            if (cb)
                cb(info);
        });
}

void LyricProvider::cancelSearchCandidates() { ++impl_->searchGeneration; }

void LyricProvider::searchCandidatesStreamAsync(const std::wstring& title,
                                                const std::wstring& artist,
                                                SearchBatchCallback cb, SmtcPlayerType player) {
    (void)player;
    const uint64_t searchGen = ++impl_->searchGeneration;
    Impl* impl = impl_.get();
    impl->threads.start([impl, searchGen, title, artist,
                         cb = std::move(cb)](const std::atomic<bool>&) mutable {
        const lyric_detail::LyricRequest searchReq{impl->searchGeneration, searchGen};
        std::mutex emitMtx;
        std::unordered_set<std::wstring> seen;
        auto emitBatch = [&](std::vector<SearchCandidate> batch) {
            if (batch.empty() || searchReq.cancelled())
                return;
            std::vector<SearchCandidate> filtered;
            {
                std::lock_guard<std::mutex> lock(emitMtx);
                if (searchReq.cancelled())
                    return;
                for (auto& c : batch) {
                    if (seen.insert(candidateDedupKey(c)).second)
                        filtered.push_back(std::move(c));
                }
            }
            if (!filtered.empty() && !searchReq.cancelled() && cb)
                cb(filtered, false);
        };

        const std::wstring rawTitle = lyric_detail::trimW(title);
        const std::wstring rawArtist = lyric_detail::trimW(artist);
        const bool keepVersionInManual = !lyric_detail::extractVersionTags(rawTitle).empty();
        std::wstring baseTitle = rawTitle;
        if (!keepVersionInManual) {
            lyric_detail::stripTrailingBrackets(baseTitle, nullptr);
            if (baseTitle.empty())
                baseTitle = rawTitle;
        }
        const std::wstring queryTitle = lyric_detail::simplifiedChinese(baseTitle);
        const std::wstring simpleRawTitle = lyric_detail::simplifiedChinese(rawTitle);
        const std::wstring simpleArtist = lyric_detail::simplifiedChinese(rawArtist);
        const std::wstring queryArtist =
            lyric_detail::titleEndsWithArtist(queryTitle, simpleArtist) ? std::wstring()
                                                                        : simpleArtist;
        const std::wstring query = lyric_detail::makeSearchQuery({queryTitle, queryArtist});

        if (!queryTitle.empty() || !queryArtist.empty()) {
            std::vector<std::thread> workers;
            ThreadJoinGuard joinGuard{workers};
            workers.reserve(5);

            // 酷狗
            workers.emplace_back([&]() {
                const std::unique_ptr<CURL, decltype(&curl_easy_cleanup)> handle(
                    curl_easy_init(), curl_easy_cleanup);
                CURL* curl = handle.get();
                if (!curl || searchReq.cancelled())
                    return;
                std::vector<lyric_detail::KugouSong> songs;
                lyric_detail::kugouSearchSongs(curl, queryTitle, queryArtist, 5, songs, &searchReq,
                                               nullptr, kManualSearchTimeoutMs);
                if (songs.empty() && !queryArtist.empty() && !searchReq.cancelled()) {
                    lyric_detail::kugouSearchSongs(curl, queryTitle, L"", 5, songs, &searchReq,
                                                   nullptr, kManualSearchTimeoutMs);
                }
                std::vector<SearchCandidate> batch;
                for (const auto& song : songs) {
                    batch.push_back({{}, {}, {}, lyric_detail::toWide(song.hash), song.name,
                                     song.singer, song.durationMs, LyricSource::Krc});
                }
                emitBatch(std::move(batch));
            });

            // QQ 音乐
            workers.emplace_back([&]() {
                const std::unique_ptr<CURL, decltype(&curl_easy_cleanup)> handle(
                    curl_easy_init(), curl_easy_cleanup);
                CURL* curl = handle.get();
                if (!curl || searchReq.cancelled())
                    return;
                std::vector<lyric_detail::QqCandidate> cands;
                lyric_detail::searchQqSongs(curl, query, cands, &searchReq, nullptr,
                                            kManualSearchTimeoutMs);
                if (cands.empty() && query != queryTitle && !searchReq.cancelled()) {
                    lyric_detail::searchQqSongs(curl, queryTitle, cands, &searchReq, nullptr,
                                                kManualSearchTimeoutMs);
                }
                std::vector<SearchCandidate> batch;
                for (size_t i = 0; i < cands.size() && i < 5; ++i) {
                    const auto& c = cands[i];
                    if (!c.songid.empty()) {
                        batch.push_back({lyric_detail::toWide(c.songmid),
                                         lyric_detail::toWide(c.songid),
                                         lyric_detail::toWide(c.albummid), {}, c.name, c.singer,
                                         c.intervalMs, LyricSource::Qrc});
                    }
                    if (!c.songmid.empty()) {
                        batch.push_back({lyric_detail::toWide(c.songmid),
                                         lyric_detail::toWide(c.songid),
                                         lyric_detail::toWide(c.albummid), {}, c.name, c.singer,
                                         c.intervalMs, LyricSource::Lrc});
                    }
                }
                emitBatch(std::move(batch));
            });

            // 网易云
            workers.emplace_back([&]() {
                const std::unique_ptr<CURL, decltype(&curl_easy_cleanup)> handle(
                    curl_easy_init(), curl_easy_cleanup);
                CURL* curl = handle.get();
                if (!curl || searchReq.cancelled())
                    return;
                std::vector<lyric_detail::NeteaseSong> songs;
                lyric_detail::searchNeteaseSongs(curl, query, 5, songs, &searchReq, nullptr,
                                                 kManualSearchTimeoutMs);
                if (songs.empty() && query != queryTitle && !searchReq.cancelled()) {
                    lyric_detail::searchNeteaseSongs(curl, queryTitle, 5, songs, &searchReq,
                                                     nullptr, kManualSearchTimeoutMs);
                }
                std::vector<SearchCandidate> batch;
                for (const auto& song : songs) {
                    batch.push_back({{}, {}, {}, {}, song.name, song.singer, song.durationMs,
                                     LyricSource::Yrc, lyric_detail::toWide(song.id)});
                }
                emitBatch(std::move(batch));
            });

            // 汽水
            workers.emplace_back([&]() {
                const std::unique_ptr<CURL, decltype(&curl_easy_cleanup)> handle(
                    curl_easy_init(), curl_easy_cleanup);
                CURL* curl = handle.get();
                if (!curl || searchReq.cancelled())
                    return;
                std::vector<lyric_detail::SodaSong> songs;
                lyric_detail::searchSodaSongs(curl, queryTitle, queryArtist, songs, &searchReq,
                                              nullptr, kManualSearchTimeoutMs);
                if (songs.empty() && !queryArtist.empty() && !searchReq.cancelled()) {
                    lyric_detail::searchSodaSongs(curl, queryTitle, L"", songs, &searchReq, nullptr,
                                                  kManualSearchTimeoutMs);
                }
                std::vector<SearchCandidate> batch;
                for (const auto& song : songs) {
                    SearchCandidate candidate;
                    candidate.name = song.title;
                    candidate.singer = song.artist;
                    candidate.durationMs = song.durationMs;
                    candidate.source = LyricSource::Soda;
                    candidate.sodaSongId = lyric_detail::toWide(song.id);
                    candidate.previewStartMs = song.previewStartMs;
                    candidate.previewDurationMs = song.previewDurationMs;
                    batch.push_back(std::move(candidate));
                }
                emitBatch(std::move(batch));
            });

            // LRCLIB
            workers.emplace_back([&]() {
                const std::unique_ptr<CURL, decltype(&curl_easy_cleanup)> handle(
                    curl_easy_init(), curl_easy_cleanup);
                CURL* curl = handle.get();
                if (!curl || searchReq.cancelled())
                    return;
                std::vector<SearchCandidate> batch;
                lyric_detail::searchLrclib(curl,
                                           simpleRawTitle.empty() ? queryTitle : simpleRawTitle,
                                           queryArtist, batch, &searchReq, nullptr,
                                           kManualLrclibTimeoutMs);
                emitBatch(std::move(batch));
            });
        }

        if (!searchReq.cancelled() && cb)
            cb({}, true);
    });
}

void LyricProvider::fetchLyricAsync(const SearchCandidate& cand, FetchCallback cb,
                                    int64_t playbackDurationMs) {
    impl_->threads.start(
        [cand, cb = std::move(cb), playbackDurationMs](const std::atomic<bool>&) mutable {
            CURL* curl = curl_easy_init();
            std::vector<LyricLine> lines;
            bool ok = false;
            if (curl) {
                if (cand.source == LyricSource::Lrclib) {
                    if (cand.lrclibId > 0) {
                        lines = lyric_detail::parseLrclibLyrics(
                            lyric_detail::getLrclib(curl, "get/" + std::to_string(cand.lrclibId)));
                    }
                    ok = !lines.empty();
                } else if (cand.source == LyricSource::Soda) {
                    const lyric_detail::SodaSong song{
                        lyric_detail::toUtf8(cand.sodaSongId), cand.name, cand.singer,
                        cand.durationMs, cand.previewStartMs, cand.previewDurationMs};
                    ok = lyric_detail::downloadSodaLyrics(curl, song, playbackDurationMs, lines);
                } else if (cand.source == LyricSource::Qrc) {
                    ok = lyric_detail::downloadQqQrc(curl, lyric_detail::toUtf8(cand.songid),
                                                     lines);
                } else if (cand.source == LyricSource::Krc) {
                    ok = lyric_detail::fetchKrcByHash(curl, lyric_detail::toUtf8(cand.kugouHash),
                                                      cand.durationMs, lines);
                } else if (cand.source == LyricSource::Yrc) {
                    ok = lyric_detail::downloadNeteaseLyric(curl, cand.neteaseSongId, lines);
                } else {
                    ok = lyric_detail::downloadQqLrc(curl, lyric_detail::toUtf8(cand.songmid),
                                                     lines);
                }
                curl_easy_cleanup(curl);
            }
            SongInfo info{cand.songmid, cand.albummid, cand.neteaseSongId};
            info.matchedTitle = cand.name;
            info.matchedArtist = cand.singer;
            info.matchedDurationMs = cand.durationMs;
            if (cand.source == LyricSource::Soda) {
                info.sourceOffsetMs = -soda_lyrics::previewOffset(
                    cand.durationMs, cand.previewStartMs, cand.previewDurationMs,
                    playbackDurationMs);
            }
            switch (cand.source) {
            case LyricSource::Qrc:
            case LyricSource::Lrc:
                info.lyricOrigin = LyricOrigin::QqMusic;
                break;
            case LyricSource::Krc:
                info.lyricOrigin = LyricOrigin::Kugou;
                break;
            case LyricSource::Yrc:
                info.lyricOrigin = LyricOrigin::Netease;
                break;
            case LyricSource::Soda:
                info.lyricOrigin = LyricOrigin::Soda;
                break;
            case LyricSource::Lrclib:
                info.lyricOrigin = LyricOrigin::Lrclib;
                break;
            }
            if (cb)
                cb(ok, std::move(lines), info);
        });
}

void LyricProvider::setManualOverride(const std::wstring& title, const std::wstring& artist,
                                      int64_t durationMs, std::vector<LyricLine> lines,
                                      SongInfo info, SmtcPlayerType player,
                                      const std::wstring& album) {
    const std::wstring key =
        player == SmtcPlayerType::SaltPlayer ? makeSaltPlayerKey(title, artist, album, durationMs)
        : player == SmtcPlayerType::Spotify  ? makeSpotifyKey(title, artist, album, durationMs)
        : player_source::usesGenericLyricIdentity(player)
            ? makeGenericKey(title, artist, album, durationMs)
        : player == SmtcPlayerType::NetEase
            ? (info.neteaseSongId.empty()
                   ? L"netease|" + makeKey(title, artist, durationMs) + L'|' + album
                   : L"netease|" + info.neteaseSongId)
        : player == SmtcPlayerType::Soda ? L"soda|" + makeKey(title, artist, durationMs)
                                         : makeKey(title, artist, durationMs);
    CacheEntry entry{std::move(lines), std::move(info)};
    std::wstring path;
    {
        std::lock_guard<std::mutex> lk(impl_->mtx);
        impl_->manualOverrides[key] = entry;
        path = impl_->overrideFilePath(key, title, artist, player);
    }
    if (!path.empty())
        impl_->saveOverrideFile(path, title, artist, durationMs, entry);
}

void LyricProvider::setManualOverrideDir(const std::wstring& dir) {
    std::lock_guard<std::mutex> lk(impl_->mtx);
    impl_->overrideDir = dir;
}

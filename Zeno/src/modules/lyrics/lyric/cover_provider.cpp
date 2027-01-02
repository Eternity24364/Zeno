#include "cover_provider.h"

#include "app_info.h"
#include "logging/runtime_logger.h"
#include "lyric/lyric_http.h"
#include "lyric/lyric_matching.h"
#include "lyric/sources/netease_lyric_source.h"
#include "util/background_threads.h"
#include "util/text_encoding.h"

#include <curl/curl.h>
#include <nlohmann/json.hpp>
#include <spdlog/spdlog.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cwchar>
#include <cwctype>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iterator>
#include <mutex>
#include <thread>
#include <vector>

#include <windows.h>
#include <wincodec.h>
#include <wrl/client.h>

namespace {

constexpr char kQqReferer[] = "https://y.qq.com/";
constexpr char kNeteaseReferer[] = "https://music.163.com/";
constexpr char kImageAcceptHeader[] =
    "image/jpeg, image/png, image/bmp, image/gif;q=0.8";

using text_encoding::toUtf8;

// 进程退出标志：CoverProvider 析构前置位，传给 lyric_detail::httpGet 立即中断在途下载，
// 避免退出时主线程被 join 堵在最长 10s 的超时上
std::atomic<bool> g_shutdown{false};

bool isWicDecodableImage(const std::vector<uint8_t>& data) {
    if (data.size() < 12)
        return false;
    const HRESULT coHr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    const bool needUninit = (coHr == S_OK || coHr == S_FALSE);
    bool ok = false;
    {
        Microsoft::WRL::ComPtr<IWICImagingFactory> wic;
        Microsoft::WRL::ComPtr<IWICStream> stream;
        Microsoft::WRL::ComPtr<IWICBitmapDecoder> decoder;
        Microsoft::WRL::ComPtr<IWICBitmapFrameDecode> frame;
        UINT w = 0, h = 0;
        if (SUCCEEDED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER,
                                       IID_PPV_ARGS(wic.GetAddressOf()))) && wic &&
            SUCCEEDED(wic->CreateStream(stream.GetAddressOf())) && stream &&
            SUCCEEDED(stream->InitializeFromMemory(const_cast<BYTE*>(data.data()),
                                                   static_cast<DWORD>(data.size()))) &&
            SUCCEEDED(wic->CreateDecoderFromStream(stream.Get(), nullptr,
                                                   WICDecodeMetadataCacheOnDemand,
                                                   decoder.GetAddressOf())) && decoder &&
            SUCCEEDED(decoder->GetFrame(0, frame.GetAddressOf())) && frame &&
            SUCCEEDED(frame->GetSize(&w, &h)) && w > 0 && h > 0) {
            constexpr UINT kProbePx = 16;
            Microsoft::WRL::ComPtr<IWICBitmapSource> src = frame;
            Microsoft::WRL::ComPtr<IWICBitmapScaler> scaler;
            if (SUCCEEDED(wic->CreateBitmapScaler(scaler.GetAddressOf())) && scaler &&
                SUCCEEDED(scaler->Initialize(frame.Get(), kProbePx, kProbePx,
                                             WICBitmapInterpolationModeNearestNeighbor))) {
                src = scaler;
            }
            Microsoft::WRL::ComPtr<IWICFormatConverter> converter;
            UINT pw = 0, ph = 0;
            if (SUCCEEDED(wic->CreateFormatConverter(converter.GetAddressOf())) && converter &&
                SUCCEEDED(converter->Initialize(src.Get(), GUID_WICPixelFormat32bppPBGRA,
                                                WICBitmapDitherTypeNone, nullptr, 0.0,
                                                WICBitmapPaletteTypeCustom)) &&
                SUCCEEDED(converter->GetSize(&pw, &ph)) && pw > 0 && ph > 0) {
                std::vector<BYTE> pixels(static_cast<size_t>(pw) * ph * 4);
                ok = SUCCEEDED(converter->CopyPixels(
                    nullptr, pw * 4, static_cast<UINT>(pixels.size()), pixels.data()));
            }
        }
    }
    if (needUninit)
        CoUninitialize();
    return ok;
}

bool looksLikeImage(const std::vector<uint8_t>& data) {
    if (data.size() >= 3 && data[0] == 0xFF && data[1] == 0xD8 && data[2] == 0xFF)
        return true;
    if (data.size() >= 8 && data[0] == 0x89 && data[1] == 'P' && data[2] == 'N' &&
        data[3] == 'G' && data[4] == 0x0D && data[5] == 0x0A && data[6] == 0x1A &&
        data[7] == 0x0A)
        return true;
    if (data.size() >= 6 && data[0] == 'G' && data[1] == 'I' && data[2] == 'F')
        return true;
    if (data.size() >= 2 && data[0] == 'B' && data[1] == 'M')
        return true;
    return data.size() >= 12 && data[0] == 'R' && data[1] == 'I' && data[2] == 'F' &&
           data[3] == 'F' && data[8] == 'W' && data[9] == 'E' && data[10] == 'B' &&
           data[11] == 'P';
}

constexpr size_t kMinCachedCoverBytes = 64;
constexpr size_t kMaxCachedCoverBytes = 20 * 1024 * 1024;
constexpr size_t kMaxCoverCacheFiles = 200;
constexpr uintmax_t kMaxCoverCacheTotalBytes = 100ull * 1024 * 1024;

uint64_t fnv1a64(const std::string& text) {
    uint64_t hash = 14695981039346656037ull;
    for (unsigned char c : text) {
        hash ^= c;
        hash *= 1099511628211ull;
    }
    return hash;
}

std::wstring lowerWide(std::wstring text) {
    std::transform(text.begin(), text.end(), text.begin(),
                   [](wchar_t c) { return static_cast<wchar_t>(::towlower(c)); });
    return text;
}

std::wstring coverCachePath(const std::wstring& dir, const wchar_t* prefix,
                            const std::wstring& key) {
    if (dir.empty() || key.empty())
        return {};
    wchar_t hex[17]{};
    std::swprintf(hex, std::size(hex), L"%016llx",
                  static_cast<unsigned long long>(fnv1a64(toUtf8(key))));
    return dir + L"\\" + prefix + L"-" + hex + L".img";
}

std::shared_ptr<const std::vector<uint8_t>> loadCachedCover(const std::wstring& path) {
    if (path.empty())
        return nullptr;
    try {
        std::error_code ec;
        const auto filePath = std::filesystem::path(path);
        const uintmax_t size = std::filesystem::file_size(filePath, ec);
        if (ec || size < kMinCachedCoverBytes || size > kMaxCachedCoverBytes)
            return nullptr;
        std::ifstream file(filePath, std::ios::binary);
        if (!file)
            return nullptr;
        std::vector<uint8_t> data(static_cast<size_t>(size));
        if (!file.read(reinterpret_cast<char*>(data.data()), static_cast<std::streamsize>(size)))
            return nullptr;
        if (!looksLikeImage(data) || !isWicDecodableImage(data)) {
            std::filesystem::remove(filePath, ec);
            return nullptr;
        }
        return std::make_shared<const std::vector<uint8_t>>(std::move(data));
    } catch (...) {
        return nullptr;
    }
}

void pruneCoverCacheDir(const std::filesystem::path& dir, const std::filesystem::path& keepPath) {
    if (dir.empty())
        return;
    static std::mutex pruneMutex;
    std::lock_guard<std::mutex> lock(pruneMutex);

    struct CacheEntryInfo {
        std::filesystem::path path;
        uintmax_t size = 0;
        std::filesystem::file_time_type mtime{};
    };

    std::error_code ec;
    std::vector<CacheEntryInfo> files;
    uintmax_t totalBytes = 0;
    for (const auto& entry : std::filesystem::directory_iterator(
             dir, std::filesystem::directory_options::skip_permission_denied, ec)) {
        if (ec)
            break;
        std::error_code itemEc;
        if (!entry.is_regular_file(itemEc) || itemEc)
            continue;
        const auto& entryPath = entry.path();
        if (_wcsicmp(entryPath.extension().c_str(), L".img") != 0)
            continue;
        const uintmax_t size = entry.file_size(itemEc);
        if (itemEc)
            continue;
        const auto mtime = entry.last_write_time(itemEc);
        if (itemEc)
            continue;
        totalBytes += size;
        files.push_back({entryPath, size, mtime});
    }

    if (files.size() <= kMaxCoverCacheFiles && totalBytes <= kMaxCoverCacheTotalBytes)
        return;

    std::sort(files.begin(), files.end(), [](const CacheEntryInfo& a, const CacheEntryInfo& b) {
        return a.mtime < b.mtime;
    });

    size_t remainingFiles = files.size();
    for (const auto& file : files) {
        if (remainingFiles <= kMaxCoverCacheFiles && totalBytes <= kMaxCoverCacheTotalBytes)
            break;
        if (!keepPath.empty() && file.path == keepPath)
            continue;
        std::error_code rmEc;
        if (std::filesystem::remove(file.path, rmEc) && !rmEc) {
            totalBytes = totalBytes >= file.size ? (totalBytes - file.size) : 0;
            --remainingFiles;
        }
    }
}

void saveCachedCover(const std::wstring& path,
                     const std::shared_ptr<const std::vector<uint8_t>>& cover) {
    if (path.empty() || !cover || cover->size() < kMinCachedCoverBytes ||
        cover->size() > kMaxCachedCoverBytes)
        return;
    try {
        std::error_code ec;
        const std::filesystem::path target(path);
        std::filesystem::create_directories(target.parent_path(), ec);
        const auto tmp = std::filesystem::path(path + L".tmp");
        {
            std::ofstream out(tmp, std::ios::binary | std::ios::trunc);
            if (!out)
                return;
            out.write(reinterpret_cast<const char*>(cover->data()),
                      static_cast<std::streamsize>(cover->size()));
            if (!out.good()) {
                out.close();
                std::filesystem::remove(tmp, ec);
                return;
            }
        }
        if (MoveFileExW(tmp.c_str(), target.c_str(),
                        MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
            pruneCoverCacheDir(target.parent_path(), target);
        } else {
            std::filesystem::remove(tmp, ec);
        }
    } catch (...) {
    }
}

std::shared_ptr<const std::vector<uint8_t>> downloadImage(CURL* curl, const std::string& url,
                                                           const char* referer) {
    std::string body;
    long code = 0;
    std::string contentType;
    std::vector<uint8_t> data;
    bool ok = false;
    if (lyric_detail::httpGet(curl, url, referer, body, nullptr, nullptr, nullptr, &g_shutdown,
                              10000L, kImageAcceptHeader, &code, &contentType) &&
        !body.empty()) {
        data.assign(reinterpret_cast<const uint8_t*>(body.data()),
                    reinterpret_cast<const uint8_t*>(body.data()) + body.size());
        ok = looksLikeImage(data) && isWicDecodableImage(data);
    }

    const size_t bodySize = data.empty() ? body.size() : data.size();
    char magic[9] = {};
    if (body.size() >= 4) {
        std::snprintf(magic, sizeof(magic), "%02X %02X %02X %02X",
                      static_cast<unsigned char>(body[0]), static_cast<unsigned char>(body[1]),
                      static_cast<unsigned char>(body[2]), static_cast<unsigned char>(body[3]));
    }
    if (!ok) {
        if (!g_shutdown.load()) {
            spdlog::warn("[Lyrics][Cover] Download failed: http={} size={} url={}", code, bodySize,
                         url);
        }
        runtime_log::writef(
            L"[cover] download failed: url=%S, http=%ld, type=%S, size=%zu, magic=%S",
            url.c_str(), code, contentType.empty() ? "(none)" : contentType.c_str(), bodySize,
            magic);
        return nullptr;
    }

    runtime_log::writef(L"[cover] download ok: url=%S, type=%S, size=%zu, magic=%S",
                        url.c_str(), contentType.empty() ? "(none)" : contentType.c_str(),
                        data.size(), magic);
    return std::make_shared<const std::vector<uint8_t>>(std::move(data));
}

std::string lucenePhrase(const std::wstring& text) {
    std::string phrase = "\"";
    for (char ch : toUtf8(text)) {
        if (ch == '\\' || ch == '"')
            phrase += '\\';
        phrase += ch;
    }
    return phrase + '"';
}

bool sameName(const std::string& utf8, const std::wstring& expected) {
    if (utf8.empty() || expected.empty())
        return false;
    const int length = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, utf8.data(),
                                           static_cast<int>(utf8.size()), nullptr, 0);
    if (length <= 0)
        return false;
    std::wstring name(length, L'\0');
    MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, utf8.data(),
                        static_cast<int>(utf8.size()), name.data(), length);
    return CompareStringOrdinal(name.data(), length, expected.data(),
                                static_cast<int>(expected.size()), TRUE) == CSTR_EQUAL;
}

std::string jsonText(const nlohmann::json& object, const char* key) {
    const auto it = object.find(key);
    return it != object.end() && it->is_string() ? it->get<std::string>() : std::string();
}

std::string musicBrainzReleaseGroup(CURL* curl, const std::wstring& album,
                                   const std::wstring& albumArtist) {
    const std::string query = "releasegroup:" + lucenePhrase(album) +
                              " AND artist:" + lucenePhrase(albumArtist);
    const std::unique_ptr<char, decltype(&curl_free)> escaped(
        curl_easy_escape(curl, query.c_str(), static_cast<int>(query.size())), curl_free);
    if (!escaped)
        return {};
    const std::string url = "https://musicbrainz.org/ws/2/release-group/?fmt=json&limit=10&query=" +
                            std::string(escaped.get());
    static const std::string userAgent = "QQMusicLyric/" + toUtf8(app_info::kVersion) +
        " (https://github.com/H0308/qq-music-lyrics-displayer)";
    std::string body;
    long code = 0;
    {
        // MusicBrainz 公共 API 要求同一客户端平均每秒至多一次请求。
        static std::mutex mutex;
        using Clock = std::chrono::steady_clock;
        static Clock::time_point nextRequest;
        std::lock_guard<std::mutex> lock(mutex);
        if (g_shutdown.load())
            return {};
        std::this_thread::sleep_until(nextRequest);
        if (g_shutdown.load())
            return {};
        nextRequest = Clock::now() + std::chrono::seconds(1);
        if (!lyric_detail::httpGet(curl, url, nullptr, body, nullptr, nullptr, userAgent.c_str(),
                                   &g_shutdown, 10000L, nullptr, &code)) {
            runtime_log::writef(L"[cover][MusicBrainz] search failed: http=%ld", code);
            return {};
        }
    }

    const auto root = nlohmann::json::parse(body, nullptr, false);
    const auto groups = root.find("release-groups");
    if (groups == root.end() || !groups->is_array())
        return {};
    std::string matchedId;
    for (const auto& group : *groups) {
        if (!sameName(jsonText(group, "title"), album))
            continue;
        const auto credits = group.find("artist-credit");
        if (credits == group.end() || !credits->is_array())
            continue;
        std::string artist;
        for (const auto& credit : *credits)
            artist += jsonText(credit, "name") + jsonText(credit, "joinphrase");
        if (!sameName(artist, albumArtist))
            continue;

        const auto id = jsonText(group, "id");
        if (id.size() != 36 || id.find_first_not_of("0123456789abcdef-") != std::string::npos)
            continue;
        // 同名同艺人的发行组可能对应不同专辑，例如单曲与录音室专辑。
        if (!matchedId.empty() && matchedId != id)
            return {};
        matchedId = id;
    }
    return matchedId;
}

} // namespace

struct CoverProvider::Impl {
    std::atomic<uint64_t> generation{0};
    std::atomic<uint64_t> cacheClearGeneration{0};
    mutable std::mutex mtx;
    std::wstring cacheDir;
    BackgroundThreads threads;

    using Fetch = std::function<std::shared_ptr<const std::vector<uint8_t>>()>;

    ~Impl() {
        // 先置退出标志：在途 curl 下载经进度回调立即中断
        g_shutdown.store(true);
        threads.stopAndJoin();
    }

    void request(const wchar_t* cachePrefix, std::wstring cacheKey, Fetch fetch, ReadyCallback cb) {
        const uint64_t gen = ++generation;
        const uint64_t clearGen = cacheClearGeneration.load(std::memory_order_acquire);
        std::wstring dir;
        {
            std::lock_guard<std::mutex> lk(mtx);
            dir = cacheDir;
        }
        const std::wstring cachePath = coverCachePath(dir, cachePrefix, cacheKey);
        Impl* impl = this;
        threads.start([impl, gen, clearGen, cachePath, cachePrefix, fetch = std::move(fetch),
                       cb = std::move(cb)](const std::atomic<bool>&) mutable {
            std::shared_ptr<const std::vector<uint8_t>> cover;
            bool fromCache = false;
            if (!cachePath.empty() &&
                impl->cacheClearGeneration.load(std::memory_order_acquire) == clearGen) {
                cover = loadCachedCover(cachePath);
                if (cover) {
                    fromCache = true;
                    runtime_log::writef(L"[cover][%ls] cache hit: size=%zu", cachePrefix,
                                        cover->size());
                }
            }
            if (!cover && fetch)
                cover = fetch();
            {
                std::lock_guard<std::mutex> lk(impl->mtx);
                // 被替换的请求已取消，不能把它当成下载失败继续查询下一来源。
                if (impl->generation != gen)
                    return;
            }
            if (cover && !fromCache && !cachePath.empty() && !g_shutdown.load() &&
                impl->cacheClearGeneration.load(std::memory_order_acquire) == clearGen) {
                saveCachedCover(cachePath, cover);
            }
            if (cb) cb(std::move(cover));
        });
    }
};

CoverProvider::CoverProvider() : impl_(std::make_unique<Impl>()) {
    g_shutdown.store(false); // 防御性复位：退出流程只会置位一次
    curl_global_init(CURL_GLOBAL_DEFAULT);
}

CoverProvider::~CoverProvider() = default;

void CoverProvider::setCacheDir(const std::wstring& dir) {
    std::lock_guard<std::mutex> lk(impl_->mtx);
    impl_->cacheDir = dir;
}

void CoverProvider::invalidateCacheWrites() {
    impl_->cacheClearGeneration.fetch_add(1, std::memory_order_acq_rel);
}

void CoverProvider::requestAsync(const std::wstring& albummid, ReadyCallback cb) {
    if (albummid.empty()) {
        if (cb) cb(nullptr);
        return;
    }

    const std::string url = "https://y.gtimg.cn/music/photo_new/T002R300x300M000" +
                            toUtf8(albummid) + ".jpg";
    impl_->request(L"qq", albummid, [url] {
        CURL* curl = curl_easy_init();
        if (!curl)
            return std::shared_ptr<const std::vector<uint8_t>>{};
        auto cover = downloadImage(curl, url, kQqReferer);
        curl_easy_cleanup(curl);
        return cover;
    }, std::move(cb));
}

void CoverProvider::requestNeteaseAsync(const std::wstring& songId, ReadyCallback cb) {
    if (songId.empty()) {
        if (cb) cb(nullptr);
        return;
    }

    const std::string id = toUtf8(songId);
    impl_->request(L"netease", songId, [id] {
        CURL* curl = curl_easy_init();
        if (!curl)
            return std::shared_ptr<const std::vector<uint8_t>>{};

        const std::string detailUrl =
            "https://music.163.com/api/song/detail/?ids=%5B" + id + "%5D";
        std::string detail;
        long code = 0;
        if (!lyric_detail::httpGet(curl, detailUrl, kNeteaseReferer, detail, nullptr, nullptr,
                                   nullptr, &g_shutdown, 10000L, nullptr, &code)) {
            runtime_log::writef(L"[cover][NetEase] detail failed: id=%S, http=%ld", id.c_str(),
                                code);
            curl_easy_cleanup(curl);
            return std::shared_ptr<const std::vector<uint8_t>>{};
        }

        const auto root = nlohmann::json::parse(detail, nullptr, false);
        std::string imageUrl;
        if (!root.is_discarded() && root.contains("songs") && root["songs"].is_array() &&
            !root["songs"].empty()) {
            const auto& song = root["songs"][0];
            const auto* album = song.contains("album") && song["album"].is_object()
                                    ? &song["album"]
                                : song.contains("al") && song["al"].is_object() ? &song["al"]
                                                                                  : nullptr;
            if (album)
                imageUrl = jsonText(*album, "picUrl");
        }
        if (imageUrl.starts_with("//"))
            imageUrl.insert(0, "https:");
        if (imageUrl.empty()) {
            runtime_log::writef(L"[cover][NetEase] no album picUrl: id=%S", id.c_str());
            curl_easy_cleanup(curl);
            return std::shared_ptr<const std::vector<uint8_t>>{};
        }
        imageUrl += imageUrl.find('?') == std::string::npos ? "?param=300y300" : "&param=300y300";

        auto cover = downloadImage(curl, imageUrl, kNeteaseReferer);
        curl_easy_cleanup(curl);
        return cover;
    }, std::move(cb));
}

void CoverProvider::requestNeteaseByMetadataAsync(const std::wstring& title,
                                                  const std::wstring& artist,
                                                  const std::wstring& album,
                                                  int64_t durationMs, ReadyCallback cb) {
    if (title.empty()) {
        if (cb) cb(nullptr);
        return;
    }

    const std::wstring cacheKey = lowerWide(title) + L"\n" + lowerWide(artist) + L"\n" +
                                  lowerWide(album);
    impl_->request(L"netease-meta", cacheKey, [title, artist, album, durationMs] {
        const std::unique_ptr<CURL, decltype(&curl_easy_cleanup)> curl(curl_easy_init(),
                                                                     curl_easy_cleanup);
        if (!curl || g_shutdown.load())
            return std::shared_ptr<const std::vector<uint8_t>>{};

        const lyric_detail::MatchQuery q{title, artist, durationMs,
                                         lyric_detail::extractVersionTags(title), album};
        const lyric_detail::PreparedMatchQuery prepared = lyric_detail::prepareMatchQuery(q);
        std::vector<std::wstring> triedQueries;
        for (const auto& variant : lyric_detail::buildSearchVariants(q)) {
            if (g_shutdown.load())
                return std::shared_ptr<const std::vector<uint8_t>>{};
            const std::wstring keyword = lyric_detail::makeSearchQuery(variant);
            if (keyword.empty() ||
                std::find(triedQueries.begin(), triedQueries.end(), keyword) != triedQueries.end())
                continue;
            triedQueries.push_back(keyword);
            if (triedQueries.size() > 3)
                break;

            std::vector<lyric_detail::NeteaseSong> songs;
            if (!lyric_detail::searchNeteaseSongs(curl.get(), keyword, 5, songs, nullptr,
                                                  &g_shutdown, 4500))
                continue;

            int bestScore = lyric_detail::kScoreThreshold - 1;
            std::string bestPicUrl;
            for (const auto& song : songs) {
                if (song.picUrl.empty())
                    continue;
                const int score = lyric_detail::scoreCandidate(
                    prepared, song.name, song.singer, song.durationMs, song.album);
                if (score > bestScore) {
                    bestScore = score;
                    bestPicUrl = song.picUrl;
                }
            }
            if (!bestPicUrl.empty()) {
                if (bestPicUrl.starts_with("//"))
                    bestPicUrl.insert(0, "https:");
                else if (bestPicUrl.starts_with("http://"))
                    bestPicUrl.replace(0, 7, "https://");
                bestPicUrl += bestPicUrl.find('?') == std::string::npos ? "?param=300y300"
                                                                        : "&param=300y300";
                auto cover = downloadImage(curl.get(), bestPicUrl, kNeteaseReferer);
                if (cover)
                    return cover;
            }
        }
        return std::shared_ptr<const std::vector<uint8_t>>{};
    }, std::move(cb));
}

void CoverProvider::requestMusicBrainzAsync(const std::wstring& album,
                                          const std::wstring& albumArtist,
                                          ReadyCallback cb) {
    if (album.empty() || albumArtist.empty())
        return;
    const std::wstring cacheKey = lowerWide(album) + L"\n" + lowerWide(albumArtist);
    impl_->request(L"mb", cacheKey, [album, albumArtist] {
        const std::unique_ptr<CURL, decltype(&curl_easy_cleanup)> curl(curl_easy_init(),
                                                                     curl_easy_cleanup);
        if (!curl)
            return std::shared_ptr<const std::vector<uint8_t>>{};
        const auto id = musicBrainzReleaseGroup(curl.get(), album, albumArtist);
        if (id.empty() || g_shutdown.load())
            return std::shared_ptr<const std::vector<uint8_t>>{};
        return downloadImage(curl.get(), "https://coverartarchive.org/release-group/" +
                                         id + "/front-250", nullptr);
    }, std::move(cb));
}

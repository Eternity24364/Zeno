#pragma once

#include "lyric/lyric_provider.h"
#include "media/smtc_monitor.h"
#include <windows.h>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

// 极简原生 Win32 手动搜索与实时试听弹窗：
// 复用后端 3 接口（流式并发搜索、异步拉取歌词、持久化应用选词），前端使用纯 Win32 控件。
class ManualSearchDialog {
public:
    struct Services {
        std::function<void(const std::wstring& title, const std::wstring& artist,
                           SmtcPlayerType player, LyricProvider::SearchBatchCallback cb)>
            searchStream;
        std::function<void()> cancelSearch;
        std::function<void(const SearchCandidate& cand, int64_t playbackDurationMs,
                           LyricProvider::FetchCallback cb)>
            fetchLyric;
        std::function<SmtcSnapshot()> getSnapshot;
        std::function<void(LyricResult result, const SmtcSnapshot& snap)> onApply;
    };

    ManualSearchDialog();
    ~ManualSearchDialog();

    void show(HINSTANCE inst, HWND owner, const SmtcSnapshot& snap, Services services);
    void close();
    HWND hwnd() const;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

#include "ui/manual_search_dialog.h"
#include "lyric/word_timing.h"
#include "model/display_types.h"
#include "ui/app_icon.h"

#include <commctrl.h>
#include <dwmapi.h>
#include <algorithm>
#include <atomic>
#include <cstdio>
#include <memory>
#include <string>
#include <utility>
#include <vector>

namespace {

constexpr wchar_t kSearchClassName[] = L"TaskbarLyricsLiteManualSearchWnd";
constexpr UINT kMsgSearchBatch = WM_APP + 21;
constexpr UINT kMsgPreviewReady = WM_APP + 22;
constexpr UINT_PTR kTimerLivePreview = 1;

enum ControlId : int {
    kEditTitle = 2001,
    kEditArtist,
    kBtnSearch,
    kListResults,
    kLblStatus,
    kLblPreviewPrev,
    kLblPreviewCurr,
    kLblPreviewNext,
    kBtnOffMinus500,
    kBtnOffMinus100,
    kLblOffset,
    kBtnOffPlus100,
    kBtnOffPlus500,
    kBtnOffReset,
    kBtnApply,
    kBtnClose,
};

struct SearchBatchPayload {
    uint64_t token = 0;
    std::vector<SearchCandidate> batch;
    bool done = false;
};

struct PreviewPayload {
    uint64_t token = 0;
    bool ok = false;
    std::vector<LyricLine> lines;
    SongInfo info;
};

const wchar_t* sourceLabel(LyricSource src) {
    switch (src) {
    case LyricSource::Krc:
        return L"酷狗逐字";
    case LyricSource::Qrc:
        return L"QQ 逐字";
    case LyricSource::Yrc:
        return L"网易云";
    case LyricSource::Soda:
        return L"汽水音乐";
    case LyricSource::Lrc:
        return L"QQ 逐行";
    case LyricSource::Lrclib:
        return L"LRCLIB";
    }
    return L"未知";
}

std::wstring formatDuration(int64_t ms) {
    if (ms <= 0)
        return L"--:--";
    const int totalSec = static_cast<int>(ms / 1000);
    wchar_t buf[16]{};
    std::swprintf(buf, 16, L"%02d:%02d", totalSec / 60, totalSec % 60);
    return buf;
}

HFONT makeFont(UINT dpi, int pt, bool bold) {
    LOGFONTW lf{};
    lf.lfHeight = -MulDiv(pt, static_cast<int>(dpi), 72);
    lf.lfWeight = bold ? FW_SEMIBOLD : FW_NORMAL;
    wcscpy_s(lf.lfFaceName, L"Microsoft YaHei UI");
    return CreateFontIndirectW(&lf);
}

} // namespace

struct ManualSearchDialog::Impl {
    HWND hwnd = nullptr;
    HFONT uiFont = nullptr;
    HFONT boldFont = nullptr;
    UINT dpi = 96;
    std::shared_ptr<std::atomic_bool> alive = std::make_shared<std::atomic_bool>(false);
    Services services;
    SmtcSnapshot targetSnap;

    uint64_t searchToken = 0;
    uint64_t previewToken = 0;
    std::vector<SearchCandidate> candidates;
    std::vector<LyricLine> previewLines;
    SongInfo previewInfo;
    bool previewReady = false;
    int64_t offsetMs = 0;

    int s(int dip) const { return MulDiv(dip, static_cast<int>(dpi), 96); }

    HWND addCtrl(const wchar_t* cls, const wchar_t* text, DWORD style, DWORD exStyle, int x, int y,
                 int w, int h, int id = 0, HFONT font = nullptr) const {
        HWND ctrl = CreateWindowExW(exStyle, cls, text, WS_CHILD | WS_VISIBLE | style, s(x), s(y),
                                    s(w), s(h), hwnd,
                                    reinterpret_cast<HMENU>(static_cast<INT_PTR>(id)),
                                    GetModuleHandleW(nullptr), nullptr);
        if (ctrl)
            SendMessageW(ctrl, WM_SETFONT, reinterpret_cast<WPARAM>(font ? font : uiFont), TRUE);
        return ctrl;
    }

    void buildControls() {
        addCtrl(L"STATIC", L"歌名：", SS_CENTERIMAGE, 0, 14, 14, 42, 24);
        addCtrl(L"EDIT", targetSnap.title.c_str(), ES_AUTOHSCROLL | WS_TABSTOP, WS_EX_CLIENTEDGE, 58,
                14, 210, 24, kEditTitle);
        addCtrl(L"STATIC", L"歌手：", SS_CENTERIMAGE, 0, 278, 14, 42, 24);
        addCtrl(L"EDIT", targetSnap.artist.c_str(), ES_AUTOHSCROLL | WS_TABSTOP, WS_EX_CLIENTEDGE,
                322, 14, 150, 24, kEditArtist);
        addCtrl(L"BUTTON", L"搜索", BS_DEFPUSHBUTTON | WS_TABSTOP, 0, 480, 13, 72, 26, kBtnSearch);

        HWND lv = addCtrl(WC_LISTVIEWW, L"",
                          LVS_REPORT | LVS_SINGLESEL | LVS_SHOWSELALWAYS | WS_TABSTOP,
                          WS_EX_CLIENTEDGE, 14, 48, 538, 224, kListResults);
        ListView_SetExtendedListViewStyle(lv, LVS_EX_FULLROWSELECT | LVS_EX_GRIDLINES);

        auto addCol = [&](int idx, const wchar_t* text, int widthDip) {
            LVCOLUMNW col{};
            col.mask = LVCF_TEXT | LVCF_WIDTH | LVCF_SUBITEM;
            col.iSubItem = idx;
            col.cx = s(widthDip);
            col.pszText = const_cast<wchar_t*>(text);
            ListView_InsertColumn(lv, idx, &col);
        };
        addCol(0, L"来源", 84);
        addCol(1, L"歌名", 210);
        addCol(2, L"歌手", 160);
        addCol(3, L"时长", 62);

        addCtrl(L"STATIC", L"点击任意候选可实时同步试听当前播放进度...", SS_CENTERIMAGE, 0, 14,
                278, 538, 20, kLblStatus);

        // 实时试听预览框
        addCtrl(L"BUTTON", L"实时试听预览（跟随当前播放进度）", BS_GROUPBOX, 0, 14, 302, 538, 108);
        addCtrl(L"STATIC", L"", SS_CENTER | SS_NOPREFIX | SS_ENDELLIPSIS, 0, 26, 326, 514, 22,
                kLblPreviewPrev);
        addCtrl(L"STATIC", L"（请选择上方歌词候选）", SS_CENTER | SS_NOPREFIX | SS_ENDELLIPSIS, 0, 26,
                350, 514, 26, kLblPreviewCurr, boldFont);
        addCtrl(L"STATIC", L"", SS_CENTER | SS_NOPREFIX | SS_ENDELLIPSIS, 0, 26, 378, 514, 22,
                kLblPreviewNext);

        // 时间轴微调 + 应用按钮
        addCtrl(L"BUTTON", L"-0.5s", BS_PUSHBUTTON | WS_TABSTOP, 0, 14, 422, 52, 28,
                kBtnOffMinus500);
        addCtrl(L"BUTTON", L"-0.1s", BS_PUSHBUTTON | WS_TABSTOP, 0, 70, 422, 52, 28,
                kBtnOffMinus100);
        addCtrl(L"STATIC", L"偏移: 0.0s", SS_CENTER | SS_CENTERIMAGE, 0, 126, 422, 86, 28,
                kLblOffset);
        addCtrl(L"BUTTON", L"+0.1s", BS_PUSHBUTTON | WS_TABSTOP, 0, 216, 422, 52, 28,
                kBtnOffPlus100);
        addCtrl(L"BUTTON", L"+0.5s", BS_PUSHBUTTON | WS_TABSTOP, 0, 272, 422, 52, 28,
                kBtnOffPlus500);
        addCtrl(L"BUTTON", L"归零", BS_PUSHBUTTON | WS_TABSTOP, 0, 328, 422, 48, 28, kBtnOffReset);

        HWND btnApply = addCtrl(L"BUTTON", L"应用并保存", BS_PUSHBUTTON | WS_TABSTOP, 0, 386, 422,
                                94, 28, kBtnApply);
        EnableWindow(btnApply, FALSE);
        addCtrl(L"BUTTON", L"关闭", BS_PUSHBUTTON | WS_TABSTOP, 0, 486, 422, 66, 28, kBtnClose);
    }

    std::wstring getEditText(int id) const {
        HWND edit = GetDlgItem(hwnd, id);
        const int len = GetWindowTextLengthW(edit);
        if (len <= 0)
            return {};
        std::wstring text(static_cast<size_t>(len) + 1, L'\0');
        GetWindowTextW(edit, text.data(), len + 1);
        text.resize(static_cast<size_t>(len));
        return text;
    }

    void updateOffsetLabel() {
        wchar_t buf[32]{};
        std::swprintf(buf, 32, L"偏移: %+.1fs", static_cast<double>(offsetMs) / 1000.0);
        SetDlgItemTextW(hwnd, kLblOffset, buf);
    }

    void startSearch() {
        if (!services.searchStream)
            return;
        const std::wstring title = getEditText(kEditTitle);
        const std::wstring artist = getEditText(kEditArtist);
        if (title.empty() && artist.empty())
            return;
        if (services.cancelSearch)
            services.cancelSearch();
        ++searchToken;
        candidates.clear();
        previewLines.clear();
        previewReady = false;
        offsetMs = 0;
        updateOffsetLabel();
        EnableWindow(GetDlgItem(hwnd, kBtnApply), FALSE);
        ListView_DeleteAllItems(GetDlgItem(hwnd, kListResults));
        SetDlgItemTextW(hwnd, kLblStatus, L"正在并发检索五个在线歌词源...");
        SetDlgItemTextW(hwnd, kLblPreviewPrev, L"");
        SetDlgItemTextW(hwnd, kLblPreviewCurr, L"（请选择上方歌词候选）");
        SetDlgItemTextW(hwnd, kLblPreviewNext, L"");

        const uint64_t token = searchToken;
        HWND targetHwnd = hwnd;
        auto aliveFlag = alive;
        services.searchStream(
            title, artist, targetSnap.player,
            [targetHwnd, aliveFlag, token](const std::vector<SearchCandidate>& batch, bool done) {
                if (!aliveFlag->load(std::memory_order_acquire))
                    return;
                auto* payload = new SearchBatchPayload{token, batch, done};
                if (!PostMessageW(targetHwnd, kMsgSearchBatch, 0,
                                  reinterpret_cast<LPARAM>(payload)))
                    delete payload;
            });
    }

    void onSearchBatch(std::unique_ptr<SearchBatchPayload> payload) {
        if (!payload || payload->token != searchToken)
            return;
        HWND lv = GetDlgItem(hwnd, kListResults);
        for (auto& cand : payload->batch) {
            const int row = static_cast<int>(candidates.size());
            candidates.push_back(std::move(cand));
            const auto& c = candidates.back();
            LVITEMW item{};
            item.mask = LVIF_TEXT;
            item.iItem = row;
            item.pszText = const_cast<wchar_t*>(sourceLabel(c.source));
            ListView_InsertItem(lv, &item);
            ListView_SetItemText(lv, row, 1, const_cast<wchar_t*>(c.name.c_str()));
            ListView_SetItemText(lv, row, 2, const_cast<wchar_t*>(c.singer.c_str()));
            std::wstring dur = formatDuration(c.durationMs);
            ListView_SetItemText(lv, row, 3, dur.data());
        }
        if (payload->done) {
            const std::wstring msg = candidates.empty()
                                         ? L"未找到匹配候选，可尝试简化歌名或清空歌手重试。"
                                         : (L"检索完成，共找到 " +
                                            std::to_wstring(candidates.size()) +
                                            L" 条候选（点击条目实时试听）");
            SetDlgItemTextW(hwnd, kLblStatus, msg.c_str());
        } else {
            const std::wstring msg =
                L"已返回 " + std::to_wstring(candidates.size()) + L" 条候选，继续加载中...";
            SetDlgItemTextW(hwnd, kLblStatus, msg.c_str());
        }
    }

    void requestPreview(int index) {
        if (index < 0 || index >= static_cast<int>(candidates.size()) || !services.fetchLyric)
            return;
        ++previewToken;
        previewReady = false;
        previewLines.clear();
        offsetMs = 0;
        updateOffsetLabel();
        EnableWindow(GetDlgItem(hwnd, kBtnApply), FALSE);
        SetDlgItemTextW(hwnd, kLblPreviewPrev, L"");
        SetDlgItemTextW(hwnd, kLblPreviewCurr, L"正在拉取歌词预览...");
        SetDlgItemTextW(hwnd, kLblPreviewNext, L"");

        const uint64_t token = previewToken;
        HWND targetHwnd = hwnd;
        auto aliveFlag = alive;
        services.fetchLyric(
            candidates[index], targetSnap.durationMs,
            [targetHwnd, aliveFlag, token](bool ok, const std::vector<LyricLine>& lines,
                                           const SongInfo& info) {
                if (!aliveFlag->load(std::memory_order_acquire))
                    return;
                auto* payload = new PreviewPayload{token, ok, lines, info};
                if (!PostMessageW(targetHwnd, kMsgPreviewReady, 0,
                                  reinterpret_cast<LPARAM>(payload)))
                    delete payload;
            });
    }

    void onPreviewReady(std::unique_ptr<PreviewPayload> payload) {
        if (!payload || payload->token != previewToken)
            return;
        if (!payload->ok || payload->lines.empty()) {
            SetDlgItemTextW(hwnd, kLblPreviewCurr, L"该候选暂无可用时间轴歌词");
            return;
        }
        lyric_timing::repairWordTimings(payload->lines);
        previewLines = std::move(payload->lines);
        previewInfo = std::move(payload->info);
        previewReady = true;
        EnableWindow(GetDlgItem(hwnd, kBtnApply), TRUE);
        refreshLivePreview();
    }

    void refreshLivePreview() {
        if (!previewReady || previewLines.empty() || !services.getSnapshot)
            return;
        const SmtcSnapshot snap = services.getSnapshot();
        const int64_t pos = std::max<int64_t>(0, snap.positionMs + offsetMs);
        const int idx = LyricProvider::findLine(previewLines, pos);
        const std::wstring prev =
            (idx > 0) ? previewLines[idx - 1].text : std::wstring{};
        const std::wstring curr =
            (idx >= 0 && idx < static_cast<int>(previewLines.size()))
                ? (L"▶  " + previewLines[idx].text)
                : (L"（前奏 / 等待第一句）" + previewLines.front().text);
        const std::wstring next =
            (idx + 1 >= 0 && idx + 1 < static_cast<int>(previewLines.size()))
                ? previewLines[idx + 1].text
                : std::wstring{};
        SetDlgItemTextW(hwnd, kLblPreviewPrev, prev.c_str());
        SetDlgItemTextW(hwnd, kLblPreviewCurr, curr.c_str());
        SetDlgItemTextW(hwnd, kLblPreviewNext, next.c_str());
    }

    void applySelected() {
        if (!previewReady || previewLines.empty() || !services.onApply)
            return;
        std::vector<LyricLine> shifted = previewLines;
        if (offsetMs != 0) {
            for (auto& line : shifted) {
                line.ms = std::max<int64_t>(0, line.ms - offsetMs);
                for (auto& ch : line.chars) {
                    ch.startMs = std::max<int64_t>(0, ch.startMs - offsetMs);
                    ch.endMs = std::max<int64_t>(ch.startMs, ch.endMs - offsetMs);
                }
            }
        }
        LyricResult res;
        res.ok = true;
        res.lines = std::move(shifted);
        res.info = previewInfo;
        res.fromManual = true;
        const SmtcSnapshot snap = services.getSnapshot ? services.getSnapshot() : targetSnap;
        services.onApply(std::move(res), snap);
        DestroyWindow(hwnd);
    }

    LRESULT handleMessage(UINT msg, WPARAM wp, LPARAM lp) {
        switch (msg) {
        case kMsgSearchBatch:
            onSearchBatch(
                std::unique_ptr<SearchBatchPayload>(reinterpret_cast<SearchBatchPayload*>(lp)));
            return 0;
        case kMsgPreviewReady:
            onPreviewReady(std::unique_ptr<PreviewPayload>(reinterpret_cast<PreviewPayload*>(lp)));
            return 0;
        case WM_TIMER:
            if (wp == kTimerLivePreview) {
                refreshLivePreview();
                return 0;
            }
            break;
        case WM_NOTIFY: {
            auto* hdr = reinterpret_cast<NMHDR*>(lp);
            if (hdr && hdr->idFrom == kListResults && hdr->code == LVN_ITEMCHANGED) {
                auto* lv = reinterpret_cast<NMLISTVIEW*>(lp);
                if ((lv->uChanged & LVIF_STATE) && (lv->uNewState & LVIS_SELECTED))
                    requestPreview(lv->iItem);
            } else if (hdr && hdr->idFrom == kListResults && hdr->code == NM_DBLCLK) {
                if (previewReady)
                    applySelected();
            }
            break;
        }
        case WM_COMMAND: {
            switch (LOWORD(wp)) {
            case kBtnSearch:
            case IDOK:
                startSearch();
                return 0;
            case kBtnOffMinus500:
                offsetMs -= 500;
                updateOffsetLabel();
                refreshLivePreview();
                return 0;
            case kBtnOffMinus100:
                offsetMs -= 100;
                updateOffsetLabel();
                refreshLivePreview();
                return 0;
            case kBtnOffPlus100:
                offsetMs += 100;
                updateOffsetLabel();
                refreshLivePreview();
                return 0;
            case kBtnOffPlus500:
                offsetMs += 500;
                updateOffsetLabel();
                refreshLivePreview();
                return 0;
            case kBtnOffReset:
                offsetMs = 0;
                updateOffsetLabel();
                refreshLivePreview();
                return 0;
            case kBtnApply:
                applySelected();
                return 0;
            case kBtnClose:
            case IDCANCEL:
                DestroyWindow(hwnd);
                return 0;
            default:
                break;
            }
            break;
        }
        case WM_CLOSE:
            DestroyWindow(hwnd);
            return 0;
        case WM_DESTROY:
            alive->store(false, std::memory_order_release);
            KillTimer(hwnd, kTimerLivePreview);
            if (services.cancelSearch)
                services.cancelSearch();
            if (uiFont) {
                DeleteObject(uiFont);
                uiFont = nullptr;
            }
            if (boldFont) {
                DeleteObject(boldFont);
                boldFont = nullptr;
            }
            return 0;
        default:
            break;
        }
        return DefWindowProcW(hwnd, msg, wp, lp);
    }

    static LRESULT CALLBACK wndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
        auto* self = reinterpret_cast<Impl*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
        if (msg == WM_NCCREATE) {
            self = static_cast<Impl*>(reinterpret_cast<CREATESTRUCTW*>(lp)->lpCreateParams);
            self->hwnd = hwnd;
            SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
        }
        if (msg == WM_NCDESTROY) {
            SetWindowLongPtrW(hwnd, GWLP_USERDATA, 0);
            if (self)
                self->hwnd = nullptr;
            return DefWindowProcW(hwnd, msg, wp, lp);
        }
        if (self)
            return self->handleMessage(msg, wp, lp);
        return DefWindowProcW(hwnd, msg, wp, lp);
    }
};

ManualSearchDialog::ManualSearchDialog() : impl_(std::make_unique<Impl>()) {}
ManualSearchDialog::~ManualSearchDialog() { close(); }

void ManualSearchDialog::show(HINSTANCE inst, HWND owner, const SmtcSnapshot& snap,
                              Services services) {
    impl_->targetSnap = snap;
    impl_->services = std::move(services);
    if (impl_->hwnd && IsWindow(impl_->hwnd)) {
        SetDlgItemTextW(impl_->hwnd, kEditTitle, snap.title.c_str());
        SetDlgItemTextW(impl_->hwnd, kEditArtist, snap.artist.c_str());
        ShowWindow(impl_->hwnd, SW_SHOW);
        SetForegroundWindow(impl_->hwnd);
        impl_->startSearch();
        return;
    }

    INITCOMMONCONTROLSEX icc{sizeof(icc), ICC_LISTVIEW_CLASSES};
    InitCommonControlsEx(&icc);

    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = Impl::wndProc;
    wc.hInstance = inst;
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.hbrBackground = reinterpret_cast<HBRUSH>(COLOR_BTNFACE + 1);
    wc.lpszClassName = kSearchClassName;
    RegisterClassExW(&wc);

    POINT cursor{};
    GetCursorPos(&cursor);
    HMONITOR mon = MonitorFromPoint(cursor, MONITOR_DEFAULTTOPRIMARY);
    MONITORINFO mi{};
    mi.cbSize = sizeof(mi);
    GetMonitorInfoW(mon, &mi);
    impl_->dpi = GetDpiForSystem();
    if (impl_->dpi < 96)
        impl_->dpi = 96;

    RECT rc{0, 0, impl_->s(566), impl_->s(464)};
    const DWORD style = WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX;
    AdjustWindowRectExForDpi(&rc, style, FALSE, 0, impl_->dpi);
    const int winW = rc.right - rc.left;
    const int winH = rc.bottom - rc.top;
    const int x = mi.rcWork.left + (mi.rcWork.right - mi.rcWork.left - winW) / 2;
    const int y = mi.rcWork.top + (mi.rcWork.bottom - mi.rcWork.top - winH) / 2;

    impl_->alive->store(true, std::memory_order_release);
    impl_->hwnd = CreateWindowExW(0, kSearchClassName, L"Zeno - 手动搜索歌词", style, x, y,
                                  winW, winH, owner, nullptr, inst, impl_.get());
    if (!impl_->hwnd)
        return;
    app_icon::applyWindowIcon(impl_->hwnd);
    const BOOL darkTitle = querySystemAppDark() ? TRUE : FALSE;
    DwmSetWindowAttribute(impl_->hwnd, 20 /* DWMWA_USE_IMMERSIVE_DARK_MODE */, &darkTitle,
                          sizeof(darkTitle));
    impl_->uiFont = makeFont(impl_->dpi, 9, false);
    impl_->boldFont = makeFont(impl_->dpi, 11, true);
    impl_->buildControls();
    SetTimer(impl_->hwnd, kTimerLivePreview, 120, nullptr);
    ShowWindow(impl_->hwnd, SW_SHOW);
    SetForegroundWindow(impl_->hwnd);
    if (!snap.title.empty())
        impl_->startSearch();
}

void ManualSearchDialog::close() {
    if (impl_->hwnd && IsWindow(impl_->hwnd))
        DestroyWindow(impl_->hwnd);
}

HWND ManualSearchDialog::hwnd() const { return impl_->hwnd; }

#include "ui/settings_dialog.h"
#include "app_info.h"
#include "ui/app_icon.h"

#include <commctrl.h>
#include <commdlg.h>
#include <dwmapi.h>
#include <algorithm>
#include <cmath>
#include <string>

namespace {

constexpr wchar_t kSettingsClassName[] = L"TaskbarLyricsLiteSettingsWnd";

enum ControlId : int {
    kChkQQ = 1001,
    kChkNetEase,
    kChkSoda,
    kChkSpotify,
    kChkSalt,
    kChkKuGou,
    kChkKuGouPlugin,
    kChkGeneric,

    kChkShowCover = 1101,
    kChkDoubleLine,
    kChkPauseCollapse,
    kChkSpectrum,
    kChkFollowAlbum,
    kChkAllowOverlap,
    kChkAutoStart,

    kComboTheme = 1201,
    kComboWidthPct,
    kBtnFont,
    kBtnColor,
    kBtnResetColor,
    kBtnManualSearch,
    kBtnClose,
    kLblFontPreview,
};

HFONT createUiFont(UINT dpi) {
    LOGFONTW lf{};
    lf.lfHeight = -MulDiv(9, static_cast<int>(dpi), 72);
    lf.lfWeight = FW_NORMAL;
    wcscpy_s(lf.lfFaceName, L"Microsoft YaHei UI");
    return CreateFontIndirectW(&lf);
}

int scaleDip(int dip, UINT dpi) { return MulDiv(dip, static_cast<int>(dpi), 96); }

} // namespace

struct SettingsDialog::Impl {
    HWND hwnd = nullptr;
    HFONT uiFont = nullptr;
    UINT dpi = 96;
    AppSettings settings;
    Callbacks callbacks;
    bool syncing = false;
    COLORREF customPalette[16]{};

    int s(int dip) const { return scaleDip(dip, dpi); }

    HWND addCtrl(const wchar_t* cls, const wchar_t* text, DWORD style, int x, int y, int w, int h,
                 int id = 0) const {
        HWND ctrl = CreateWindowExW(0, cls, text, WS_CHILD | WS_VISIBLE | style, s(x), s(y), s(w),
                                    s(h), hwnd,
                                    reinterpret_cast<HMENU>(static_cast<INT_PTR>(id)),
                                    GetModuleHandleW(nullptr), nullptr);
        if (ctrl && uiFont)
            SendMessageW(ctrl, WM_SETFONT, reinterpret_cast<WPARAM>(uiFont), TRUE);
        return ctrl;
    }

    void buildControls() {
        // 分组 1：监听播放器
        addCtrl(L"BUTTON", L"监听的播放器（关闭即不监听）", BS_GROUPBOX, 14, 10, 404, 134);
        addCtrl(L"BUTTON", L"QQ 音乐（默认）", BS_AUTOCHECKBOX | WS_TABSTOP, 28, 34, 180, 20, kChkQQ);
        addCtrl(L"BUTTON", L"网易云音乐 (InfLink-rs)", BS_AUTOCHECKBOX | WS_TABSTOP, 218, 34, 188, 20,
                kChkNetEase);
        addCtrl(L"BUTTON", L"汽水音乐", BS_AUTOCHECKBOX | WS_TABSTOP, 28, 60, 180, 20, kChkSoda);
        addCtrl(L"BUTTON", L"Spotify", BS_AUTOCHECKBOX | WS_TABSTOP, 218, 60, 180, 20, kChkSpotify);
        addCtrl(L"BUTTON", L"椒盐音乐 (Salt Player)", BS_AUTOCHECKBOX | WS_TABSTOP, 28, 86, 180, 20,
                kChkSalt);
        addCtrl(L"BUTTON", L"酷狗音乐", BS_AUTOCHECKBOX | WS_TABSTOP, 218, 86, 86, 20, kChkKuGou);
        addCtrl(L"BUTTON", L"进度插件", BS_AUTOCHECKBOX | WS_TABSTOP, 310, 86, 94, 20,
                kChkKuGouPlugin);
        addCtrl(L"BUTTON", L"通用 SMTC 应用（浏览器等其他媒体）", BS_AUTOCHECKBOX | WS_TABSTOP, 28,
                112, 360, 20, kChkGeneric);

        // 分组 2：任务栏内嵌与视觉
        addCtrl(L"BUTTON", L"任务栏内嵌显示与外观", BS_GROUPBOX, 14, 154, 404, 232);
        addCtrl(L"BUTTON", L"圆形呼吸光晕封面", BS_AUTOCHECKBOX | WS_TABSTOP, 28, 178, 180, 20,
                kChkShowCover);
        addCtrl(L"BUTTON", L"底缘频谱带（固化样式）", BS_AUTOCHECKBOX | WS_TABSTOP, 218, 178, 186, 20,
                kChkSpectrum);
        addCtrl(L"BUTTON", L"双行歌词（预览下一句）", BS_AUTOCHECKBOX | WS_TABSTOP, 28, 204, 180, 20,
                kChkDoubleLine);
        addCtrl(L"BUTTON", L"歌词与频谱跟随专辑主色", BS_AUTOCHECKBOX | WS_TABSTOP, 218, 204, 186, 20,
                kChkFollowAlbum);
        addCtrl(L"BUTTON", L"暂停 1.5s 收起歌词（保留圆形封面装饰并停绘）",
                BS_AUTOCHECKBOX | WS_TABSTOP, 28, 230, 376, 20, kChkPauseCollapse);
        addCtrl(L"BUTTON", L"允许重叠任务栏图标", BS_AUTOCHECKBOX | WS_TABSTOP, 28, 256, 186, 20,
                kChkAllowOverlap);
        addCtrl(L"BUTTON", L"开机自启动", BS_AUTOCHECKBOX | WS_TABSTOP, 218, 256, 186, 20,
                kChkAutoStart);

        addCtrl(L"STATIC", L"主题：", SS_CENTERIMAGE, 28, 286, 44, 22);
        HWND combo = addCtrl(L"COMBOBOX", L"", CBS_DROPDOWNLIST | WS_TABSTOP, 74, 286, 148, 120,
                             kComboTheme);
        SendMessageW(combo, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(L"自动适应 Windows 深浅色"));
        SendMessageW(combo, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(L"浅色任务栏（深字）"));
        SendMessageW(combo, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(L"深色任务栏（浅字）"));

        addCtrl(L"STATIC", L"最大长度：", SS_CENTERIMAGE, 232, 286, 68, 22);
        HWND widthCombo = addCtrl(L"COMBOBOX", L"", CBS_DROPDOWNLIST | WS_TABSTOP, 302, 286, 102,
                                  160, kComboWidthPct);
        for (int pct : {80, 100, 120, 150, 180, 200}) {
            std::wstring label = std::to_wstring(pct) + L"%";
            SendMessageW(widthCombo, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(label.c_str()));
        }

        addCtrl(L"BUTTON", L"选择字体...", BS_PUSHBUTTON | WS_TABSTOP, 28, 320, 96, 26, kBtnFont);
        addCtrl(L"BUTTON", L"歌词颜色...", BS_PUSHBUTTON | WS_TABSTOP, 132, 320, 96, 26, kBtnColor);
        addCtrl(L"BUTTON", L"恢复自适应色", BS_PUSHBUTTON | WS_TABSTOP, 236, 320, 108, 26,
                kBtnResetColor);
        addCtrl(L"STATIC", L"", SS_CENTERIMAGE, 28, 354, 376, 20, kLblFontPreview);

        // 底部按钮
        addCtrl(L"BUTTON", L"手动搜索歌词...", BS_PUSHBUTTON | WS_TABSTOP, 14, 398, 130, 30,
                kBtnManualSearch);
        addCtrl(L"BUTTON", L"关闭", BS_DEFPUSHBUTTON | WS_TABSTOP, 328, 398, 90, 30, kBtnClose);
    }

    void syncControlsFromState() {
        if (!hwnd)
            return;
        syncing = true;
        auto setChk = [&](int id, bool on) {
            CheckDlgButton(hwnd, id, on ? BST_CHECKED : BST_UNCHECKED);
        };
        setChk(kChkQQ, settings.enableQQMusic);
        setChk(kChkNetEase, settings.enableNetEase);
        setChk(kChkSoda, settings.enableSoda);
        setChk(kChkSpotify, settings.enableSpotify);
        setChk(kChkSalt, settings.enableSaltPlayer);
        setChk(kChkKuGou, settings.enableKuGou);
        setChk(kChkKuGouPlugin, settings.kugouTimelinePluginEnabled);
        EnableWindow(GetDlgItem(hwnd, kChkKuGouPlugin), settings.enableKuGou);
        setChk(kChkGeneric, settings.enableGenericSmtc);

        setChk(kChkShowCover, settings.showCover);
        setChk(kChkDoubleLine, settings.doubleLineLyrics);
        setChk(kChkPauseCollapse, settings.pauseCollapseLyrics);
        setChk(kChkSpectrum, settings.spectrumEnabled);
        setChk(kChkFollowAlbum, settings.followAlbumColor);
        setChk(kChkAllowOverlap, settings.allowOverlap);
        if (callbacks.getAutoStart)
            setChk(kChkAutoStart, callbacks.getAutoStart());

        SendDlgItemMessageW(hwnd, kComboTheme, CB_SETCURSEL,
                            static_cast<WPARAM>(settings.themeMode), 0);
        constexpr int kWidthPresets[] = {80, 100, 120, 150, 180, 200};
        int widthSel = 1; // 默认 100%
        int bestDiff = 9999;
        for (int i = 0; i < 6; ++i) {
            const int d = std::abs(settings.embeddedWidthPercent - kWidthPresets[i]);
            if (d < bestDiff) {
                bestDiff = d;
                widthSel = i;
            }
        }
        SendDlgItemMessageW(hwnd, kComboWidthPct, CB_SETCURSEL, static_cast<WPARAM>(widthSel), 0);

        const std::wstring info = L"当前字体：" + settings.fontFamily + L"  " +
                                  std::to_wstring(static_cast<int>(std::round(settings.fontSize))) +
                                  L"pt" + (settings.fontBold ? L" 粗体" : L" 常规") +
                                  (settings.useCustomColor ? L"  [自定义颜色]" : L"  [自适应对比度]");
        SetDlgItemTextW(hwnd, kLblFontPreview, info.c_str());
        syncing = false;
    }

    void readAndNotify() {
        if (syncing || !hwnd)
            return;
        auto getChk = [&](int id) { return IsDlgButtonChecked(hwnd, id) == BST_CHECKED; };
        settings.enableQQMusic = getChk(kChkQQ);
        settings.enableNetEase = getChk(kChkNetEase);
        settings.enableSoda = getChk(kChkSoda);
        settings.enableSpotify = getChk(kChkSpotify);
        settings.enableSaltPlayer = getChk(kChkSalt);
        settings.enableKuGou = getChk(kChkKuGou);
        settings.kugouTimelinePluginEnabled = getChk(kChkKuGouPlugin);
        EnableWindow(GetDlgItem(hwnd, kChkKuGouPlugin), settings.enableKuGou);
        settings.enableGenericSmtc = getChk(kChkGeneric);

        settings.showCover = getChk(kChkShowCover);
        settings.doubleLineLyrics = getChk(kChkDoubleLine);
        settings.pauseCollapseLyrics = getChk(kChkPauseCollapse);
        settings.spectrumEnabled = getChk(kChkSpectrum);
        settings.followAlbumColor = getChk(kChkFollowAlbum);
        settings.allowOverlap = getChk(kChkAllowOverlap);

        const int themeIdx =
            static_cast<int>(SendDlgItemMessageW(hwnd, kComboTheme, CB_GETCURSEL, 0, 0));
        if (themeIdx >= 0 && themeIdx <= 2)
            settings.themeMode = static_cast<ThemePreference>(themeIdx);
        constexpr int kWidthPresets[] = {80, 100, 120, 150, 180, 200};
        const int widthIdx =
            static_cast<int>(SendDlgItemMessageW(hwnd, kComboWidthPct, CB_GETCURSEL, 0, 0));
        if (widthIdx >= 0 && widthIdx < 6)
            settings.embeddedWidthPercent = kWidthPresets[widthIdx];

        if (callbacks.onChanged)
            callbacks.onChanged(settings);
    }

    void pickFont() {
        LOGFONTW lf{};
        lf.lfHeight = -MulDiv(static_cast<int>(std::round(settings.fontSize)), 96, 72);
        lf.lfWeight = settings.fontBold ? FW_BOLD : FW_NORMAL;
        wcsncpy_s(lf.lfFaceName, settings.fontFamily.c_str(), LF_FACESIZE - 1);

        CHOOSEFONTW cf{};
        cf.lStructSize = sizeof(cf);
        cf.hwndOwner = hwnd;
        cf.lpLogFont = &lf;
        cf.Flags = CF_SCREENFONTS | CF_INITTOLOGFONTSTRUCT | CF_FORCEFONTEXIST | CF_LIMITSIZE;
        cf.nSizeMin = 10;
        cf.nSizeMax = 26;
        if (ChooseFontW(&cf)) {
            settings.fontFamily = lf.lfFaceName;
            settings.fontSize = std::clamp(static_cast<float>(cf.iPointSize) / 10.0f, 10.0f, 26.0f);
            settings.fontBold = lf.lfWeight >= FW_SEMIBOLD;
            syncControlsFromState();
            if (callbacks.onChanged)
                callbacks.onChanged(settings);
        }
    }

    void pickColor() {
        CHOOSECOLORW cc{};
        cc.lStructSize = sizeof(cc);
        cc.hwndOwner = hwnd;
        cc.lpCustColors = customPalette;
        cc.rgbResult = settings.customColor;
        cc.Flags = CC_FULLOPEN | CC_RGBINIT;
        if (ChooseColorW(&cc)) {
            settings.customColor = cc.rgbResult;
            settings.useCustomColor = true;
            settings.followAlbumColor = false;
            syncControlsFromState();
            if (callbacks.onChanged)
                callbacks.onChanged(settings);
        }
    }

    LRESULT handleMessage(UINT msg, WPARAM wp, LPARAM lp) {
        switch (msg) {
        case WM_COMMAND: {
            const int id = LOWORD(wp);
            const int code = HIWORD(wp);
            if (id == kBtnClose || id == IDCANCEL) {
                DestroyWindow(hwnd);
                return 0;
            }
            if (id == kBtnManualSearch) {
                if (callbacks.onOpenManualSearch)
                    callbacks.onOpenManualSearch();
                return 0;
            }
            if (id == kBtnFont) {
                pickFont();
                return 0;
            }
            if (id == kBtnColor) {
                pickColor();
                return 0;
            }
            if (id == kBtnResetColor) {
                settings.useCustomColor = false;
                settings.followAlbumColor = false;
                syncControlsFromState();
                if (callbacks.onChanged)
                    callbacks.onChanged(settings);
                return 0;
            }
            if (id == kChkAutoStart && code == BN_CLICKED && !syncing) {
                if (callbacks.setAutoStart)
                    callbacks.setAutoStart(IsDlgButtonChecked(hwnd, kChkAutoStart) == BST_CHECKED);
                return 0;
            }
            if ((id >= kChkQQ && id <= kChkAllowOverlap && code == BN_CLICKED) ||
                ((id == kComboTheme || id == kComboWidthPct) && code == CBN_SELCHANGE)) {
                readAndNotify();
                return 0;
            }
            break;
        }
        case WM_CLOSE:
            DestroyWindow(hwnd);
            return 0;
        case WM_DESTROY:
            if (uiFont) {
                DeleteObject(uiFont);
                uiFont = nullptr;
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

SettingsDialog::SettingsDialog() : impl_(std::make_unique<Impl>()) {}
SettingsDialog::~SettingsDialog() { close(); }

void SettingsDialog::show(HINSTANCE inst, HWND owner, const AppSettings& current,
                          Callbacks callbacks) {
    impl_->settings = current;
    impl_->callbacks = std::move(callbacks);
    if (impl_->hwnd && IsWindow(impl_->hwnd)) {
        impl_->syncControlsFromState();
        ShowWindow(impl_->hwnd, SW_SHOW);
        SetForegroundWindow(impl_->hwnd);
        return;
    }

    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = Impl::wndProc;
    wc.hInstance = inst;
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.hbrBackground = reinterpret_cast<HBRUSH>(COLOR_BTNFACE + 1);
    wc.lpszClassName = kSettingsClassName;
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

    RECT rc{0, 0, impl_->s(432), impl_->s(442)};
    const DWORD style = WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX;
    AdjustWindowRectExForDpi(&rc, style, FALSE, 0, impl_->dpi);
    const int winW = rc.right - rc.left;
    const int winH = rc.bottom - rc.top;
    const int x = mi.rcWork.left + (mi.rcWork.right - mi.rcWork.left - winW) / 2;
    const int y = mi.rcWork.top + (mi.rcWork.bottom - mi.rcWork.top - winH) / 2;

    const std::wstring title = std::wstring(app_info::kName) + L" - 设置";
    impl_->hwnd = CreateWindowExW(0, kSettingsClassName, title.c_str(), style, x, y, winW, winH,
                                  owner, nullptr, inst, impl_.get());
    if (!impl_->hwnd)
        return;
    app_icon::applyWindowIcon(impl_->hwnd);
    const BOOL darkTitle = querySystemAppDark() ? TRUE : FALSE;
    DwmSetWindowAttribute(impl_->hwnd, 20 /* DWMWA_USE_IMMERSIVE_DARK_MODE */, &darkTitle,
                          sizeof(darkTitle));
    impl_->uiFont = createUiFont(impl_->dpi);
    impl_->buildControls();
    impl_->syncControlsFromState();
    ShowWindow(impl_->hwnd, SW_SHOW);
    SetForegroundWindow(impl_->hwnd);
}

void SettingsDialog::sync(const AppSettings& current) {
    impl_->settings = current;
    impl_->syncControlsFromState();
}

void SettingsDialog::close() {
    if (impl_->hwnd && IsWindow(impl_->hwnd))
        DestroyWindow(impl_->hwnd);
}

HWND SettingsDialog::hwnd() const { return impl_->hwnd; }

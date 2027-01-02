#include "ui/taskbar_host.h"
#include "shared/taskbar_layout_coordinator.hpp"

#include "graphics/bitmap_renderer.h"
#include "graphics/color_contrast.h"
#include "logging/ui_timing.h"
#include "lyric/lyric_provider.h"
#include "lyric/simulated_karaoke.h"
#include "ui/taskbar/color_transition.h"
#include "ui/taskbar/cover_image.h"
#include "ui/taskbar/frame_scheduler.h"
#include "ui/taskbar/karaoke_tracker.h"
#include "ui/taskbar/marquee.h"
#include "ui/taskbar/paused_content.h"
#include "ui/taskbar/placement.h"
#include "ui/taskbar/placement_probe.h"
#include "ui/taskbar/platform.h"
#include "ui/taskbar/text_scroll.h"
#include "ui/taskbar/window_attachment.h"

#include <d2d1.h>
#include <dwrite.h>
#include <windowsx.h>
#include <wrl/client.h>

#include <algorithm>
#include <cmath>
#include <utility>

namespace {

constexpr wchar_t kHostClassName[] = L"TaskbarLyricsLiteHostWnd";
constexpr UINT kMsgScheduledFrame = WM_APP + 10;
constexpr UINT_PTR kTimerPauseCollapse = 1;
constexpr UINT_PTR kTimerProbePoll = 2;
constexpr UINT_PTR kTimerReattach = 3;
constexpr int kMaxReattachAttempts = 50;

constexpr double kFrameInterval60FpsMs = 1000.0 / 60.0;
constexpr float kPi = 3.14159265358979323846f;
constexpr float kGlowPeriodMs = 3200.0f;
constexpr int kGlowLayers = 4;
constexpr ULONGLONG kLineTransitionMs = 260;
constexpr ULONGLONG kSizeTransitionMs = 260;
constexpr float kCoverPadDip = 6.0f;
constexpr float kTextPadDip = 8.0f;
constexpr float kEdgeFadeDip = 14.0f;
constexpr float kMinWidthDip = 160.0f;
constexpr float kMaxWidthDip = 280.0f;
constexpr float kCompressedMinWidthRatio = 0.5f;

float easeOutCubic(float t) {
    const float u = 1.0f - std::clamp(t, 0.0f, 1.0f);
    return 1.0f - u * u * u;
}

D2D1_COLOR_F liftGlowColor(COLORREF color, bool lightTheme) {
    D2D1_COLOR_F tint = graphics::colorFromRef(color);
    const float minPeak = lightTheme ? 0.35f : 0.62f;
    const float peak = std::max({tint.r, tint.g, tint.b});
    if (peak < minPeak) {
        const float lift = (minPeak - peak) / std::max(0.001f, 1.0f - peak);
        tint.r += (1.0f - tint.r) * lift;
        tint.g += (1.0f - tint.g) * lift;
        tint.b += (1.0f - tint.b) * lift;
    }
    return tint;
}

UINT dpiForWindow(HWND hwnd) {
    if (hwnd) {
        if (UINT dpi = GetDpiForWindow(hwnd); dpi >= 96)
            return dpi;
    }
    return 96;
}

} // namespace

struct TaskbarHost::Impl {
    HINSTANCE inst = nullptr;
    UiThread* ownerThread = nullptr;
    std::weak_ptr<Impl> selfWeak;
    HWND hwnd = nullptr;
    HWND taskbarWnd = nullptr;
    HWND deadTaskbarWnd = nullptr;
    HMONITOR monitor = nullptr;
    UINT dpi = 96;
    bool destroying = false;
    bool displayed = false;
    bool displaySuspended = false;
    int reattachAttempts = 0;

    AppSettings settings;
    TaskbarFrame frame;
    std::vector<LyricLine> displayLines;

    // 极致低内存纯 CPU Direct2D + UpdateLayeredWindow 渲染器（零 D3D11/DXGI/DComp/显卡驱动）
    BitmapRenderer renderer;
    uint64_t targetGen = 0;
    CoverImage coverImage;
    std::weak_ptr<const std::vector<uint8_t>> decodedCoverOwner;
    UINT decodedCoverPx = 0;
    Microsoft::WRL::ComPtr<ID2D1BitmapBrush> coverBrush;
    ID2D1Bitmap* coverBrushSource = nullptr;

    // 文本格式与画刷（仅保留歌词，无歌名/歌手冗余排版）
    Microsoft::WRL::ComPtr<IDWriteTextFormat> lyricFmt;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> subLyricFmt;
    Microsoft::WRL::ComPtr<ID2D1SolidColorBrush> brushPlayed;
    Microsoft::WRL::ComPtr<ID2D1SolidColorBrush> brushUnplayed;
    Microsoft::WRL::ComPtr<ID2D1SolidColorBrush> brushShadow;
    Microsoft::WRL::ComPtr<ID2D1SolidColorBrush> brushSecondary;
    Microsoft::WRL::ComPtr<ID2D1SolidColorBrush> brushGlow;
    Microsoft::WRL::ComPtr<ID2D1SolidColorBrush> brushSpectrum;
    Microsoft::WRL::ComPtr<ID2D1LinearGradientBrush> liquidMaskBrush;
    Microsoft::WRL::ComPtr<ID2D1LinearGradientBrush> leftFadeBrush;
    Microsoft::WRL::ComPtr<ID2D1LinearGradientBrush> rightFadeBrush;
    Microsoft::WRL::ComPtr<ID2D1Layer> liquidLayer;
    Microsoft::WRL::ComPtr<ID2D1Layer> leftFadeLayer;
    Microsoft::WRL::ComPtr<ID2D1Layer> rightFadeLayer;

    // 排版缓存
    int currentLine = -1;
    int outgoingLine = -1;
    ULONGLONG lineTransStartMs = 0;
    bool lineTransRunning = false;
    std::wstring cachedLyricText;
    std::wstring cachedNextText;
    Microsoft::WRL::ComPtr<IDWriteTextLayout> lyricLayout;
    Microsoft::WRL::ComPtr<IDWriteTextLayout> nextLayout;
    Microsoft::WRL::ComPtr<IDWriteTextLayout> outgoingLayout;
    float lyricW = 0.0f, lyricH = 0.0f;
    float nextW = 0.0f, nextH = 0.0f;
    float outgoingW = 0.0f, outgoingH = 0.0f;

    // 动效状态
    KaraokeTracker karaoke;
    TextScroll textScroll;
    taskbar_detail::ColorTransition colorTransition;
    taskbar_detail::PausedContent pausedContent;
    float glowPhase = 0.0f;
    ULONGLONG glowTickMs = 0;
    float liquidPhase = 0.0f;
    ULONGLONG liquidTickMs = 0;

    // 暂停收起尺寸动画
    bool collapsed = false;
    bool sizeAnimActive = false;
    ULONGLONG sizeAnimStartMs = 0;
    taskbar_detail::WindowPlacement sizeAnimFrom{};
    taskbar_detail::WindowPlacement sizeAnimTo{};

    // 频谱
    std::function<std::array<float, kSpectrumBands>()> spectrumReader;
    std::array<float, kSpectrumBands> spectrumBands{};

    // 任务栏嵌入、定位与拖动换位
    TaskbarWindowAttachment attachment;
    PlacementProbe probe;
    bool probeReady = false;
    RECT rcTrafficMonitor{};
    std::vector<RECT> uiaButtons;
    std::vector<RECT> kugouWindows;
    taskbar_detail::WindowPlacement currentPlacement{};
    taskbar_detail::WindowPlacement targetPlacement{};
    TaskbarPlacementStatus placementStatus = TaskbarPlacementStatus::Unavailable;

    bool dragging = false;
    bool pointerDown = false;
    POINT pointerDownScreen{};
    D2D1_RECT_F coverHitRect{};
    std::vector<taskbar_detail::TaskbarAnchorSlot> dragAnchors;
    int dragAnchorIndex = -1;

    // 帧调度
    taskbar_detail::FrameScheduler scheduler;
    bool schedulerRunning = false;
    bool darkTheme = true;

    // 回调（已包装回主线程）
    std::function<void()> onCoverClick;
    std::function<void(POINT)> onContextMenu;
    std::function<void(TaskbarAnchorSpec)> onAnchorChanged;

    ~Impl() {
        destroying = true;
        stopScheduler();
        probe.stop();
        releaseVisualResources();
        renderer.releaseAll();
        if (hwnd) {
            ShowWindow(hwnd, SW_HIDE);
            if (GetParent(hwnd) != nullptr) {
                SetParent(hwnd, nullptr);
            }
            DestroyWindow(hwnd);
            hwnd = nullptr;
        }
    }

    float dipScale() const { return static_cast<float>(dpi) / 96.0f; }

    bool resolveDarkTheme() const {
        if (settings.themeMode == ThemePreference::Light)
            return false;
        if (settings.themeMode == ThemePreference::Dark)
            return true;
        return querySystemTaskbarDark();
    }

    int64_t currentPositionMs() const {
        if (!frame.sessionAlive)
            return 0;
        int64_t pos = frame.positionMs;
        if (frame.status == PlaybackStatus::Playing && frame.sampledAtMs > 0) {
            const uint64_t now = runtime_log::uiTimeMs();
            if (now > frame.sampledAtMs)
                pos += static_cast<int64_t>(now - frame.sampledAtMs);
        }
        if (frame.durationMs > 0)
            pos = std::clamp<int64_t>(pos, 0, frame.durationMs);
        return std::max<int64_t>(0, pos);
    }

    COLORREF targetAccentColor() const {
        const float bgY = darkTheme ? 0.045f : 0.90f;
        graphics::BackdropContrastContext ctx;
        ctx.luminance = bgY;
        ctx.spread = 0.25f;
        ctx.hasTextOutline = true;
        ctx.preferDarkText = !darkTheme;
        ctx.lockPolarity = true;

        if (settings.followAlbumColor && frame.hasAlbumColor)
            return graphics::adaptColorRefForBackdrop(frame.albumColor, ctx,
                                                      graphics::ColorContrastRole::LyricPrimary);
        if (settings.useCustomColor)
            return graphics::adaptColorRefForBackdrop(settings.customColor, ctx,
                                                      graphics::ColorContrastRole::LyricPrimary);
        return darkTheme ? RGB(248, 250, 252) : RGB(20, 24, 30);
    }

    void updateTargetColor(bool animate) {
        colorTransition.setTarget(targetAccentColor(), animate, GetTickCount64());
    }

    void startScheduler() {
        if (schedulerRunning || !hwnd || destroying || displaySuspended)
            return;
        schedulerRunning =
            scheduler.start(hwnd, kMsgScheduledFrame, kFrameInterval60FpsMs, false);
    }

    void stopScheduler() {
        if (!schedulerRunning)
            return;
        scheduler.stop();
        schedulerRunning = false;
    }

    void releaseVisualResources() {
        coverBrush.Reset();
        coverBrushSource = nullptr;
        coverImage.discardDeviceResources();
        decodedCoverOwner.reset();
        decodedCoverPx = 0;
        brushPlayed.Reset();
        brushUnplayed.Reset();
        brushShadow.Reset();
        brushSecondary.Reset();
        brushGlow.Reset();
        brushSpectrum.Reset();
        liquidMaskBrush.Reset();
        leftFadeBrush.Reset();
        rightFadeBrush.Reset();
        liquidLayer.Reset();
        leftFadeLayer.Reset();
        rightFadeLayer.Reset();
    }

    void clearTextLayouts() {
        lyricLayout.Reset();
        nextLayout.Reset();
        outgoingLayout.Reset();
        cachedLyricText.clear();
        cachedNextText.clear();
        karaoke.clearGeometry();
    }

    void resetTaskbarBindingState() {
        stopScheduler();
        probe.stop();
        probe.clearResult();
        attachment.reset();
        taskbarWnd = nullptr;
        displayed = false;
        probeReady = false;
        currentPlacement = {};
        targetPlacement = {};
        sizeAnimActive = false;
        dragging = false;
        pointerDown = false;
    }

    bool ensureHostWindow() {
        if (destroying)
            return false;
        if (hwnd && IsWindow(hwnd))
            return true;
        hwnd = nullptr;
        displayed = false;
        attachment.reset();
        HWND created = CreateWindowExW(WS_EX_LAYERED | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE,
                                       kHostClassName, L"", WS_POPUP, 0, 0, 1, 1, nullptr, nullptr,
                                       inst, this);
        if (!created)
            return false;
        hwnd = created;
        return true;
    }

    void enterStandbyHidden() {
        stopScheduler();
        if (hwnd) {
            KillTimer(hwnd, kTimerPauseCollapse);
            KillTimer(hwnd, kTimerProbePoll);
            KillTimer(hwnd, kTimerReattach);
        }
        probe.stop();
        if (displayed && hwnd && IsWindow(hwnd)) {
            ShowWindow(hwnd, SW_HIDE);
            displayed = false;
        }
        sizeAnimActive = false;
        lineTransRunning = false;
        collapsed = false;
        reattachAttempts = 0;
        spectrumBands.fill(0.0f);
        releaseVisualResources();
        clearTextLayouts();
        renderer.releaseAll();
        currentPlacement = {};
    }

    bool ensureTaskbarAttached() {
        if (!ensureHostWindow())
            return false;
        HWND tb = FindWindowW(L"Shell_TrayWnd", nullptr);
        if (!tb || !IsWindow(tb) || tb == deadTaskbarWnd)
            return false;
        RECT tbRect{};
        if (!GetWindowRect(tb, &tbRect) || tbRect.right <= tbRect.left ||
            tbRect.bottom <= tbRect.top)
            return false;
        if (tb == taskbarWnd && attachment.embedded() && GetParent(hwnd) == tb)
            return true;

        attachment.reset();
        probe.stop();
        probe.clearResult();
        taskbarWnd = tb;
        monitor = MonitorFromWindow(tb, MONITOR_DEFAULTTONEAREST);
        dpi = dpiForWindow(tb);
        renderer.setDpi(dpi, monitor);
        if (!attachment.attach(hwnd, tb)) {
            taskbarWnd = nullptr;
            return false;
        }
        SetWindowPos(hwnd, HWND_TOP, 0, 0, 0, 0,
                     SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_FRAMECHANGED);
        probe.setTaskbar(tb);
        probe.setFast(true);
        probeReady = false;
        currentPlacement = {};
        targetPlacement = {};
        displayed = false;
        return true;
    }

    void scheduleReattachRetry() {
        if (destroying || displaySuspended || !settings.enabled || !frame.sessionAlive)
            return;
        if (!ensureHostWindow())
            return;
        if (reattachAttempts < kMaxReattachAttempts)
            SetTimer(hwnd, kTimerReattach, 300, nullptr);
    }

    void recoverAfterTaskbarRestart(bool fromTaskbarCreated) {
        if (destroying)
            return;
        if (fromTaskbarCreated) {
            deadTaskbarWnd = nullptr;
            reattachAttempts = 0;
        }
        resetTaskbarBindingState();
        if (!settings.enabled || !frame.sessionAlive || displaySuspended) {
            enterStandbyHidden();
            return;
        }
        if (!ensureHostWindow())
            return;
        if (ensureTaskbarAttached()) {
            KillTimer(hwnd, kTimerReattach);
            reattachAttempts = 0;
            probe.start();
            SetTimer(hwnd, kTimerProbePoll, 200, nullptr);
            pollProbeResult();
            updatePauseCollapseState();
            renderFrame();
        } else {
            scheduleReattachRetry();
        }
    }

    void rebuildTextFormats() {
        auto* dw = renderer.dwrite();
        if (!dw)
            return;
        lyricFmt.Reset();
        subLyricFmt.Reset();
        const DWRITE_FONT_WEIGHT weight =
            settings.fontBold ? DWRITE_FONT_WEIGHT_SEMI_BOLD : DWRITE_FONT_WEIGHT_REGULAR;
        const float mainSize = std::clamp(settings.fontSize, 11.0f, 24.0f);
        const float subSize = std::max(10.0f, mainSize * 0.76f);

        auto makeFmt = [&](float size, DWRITE_FONT_WEIGHT w,
                           Microsoft::WRL::ComPtr<IDWriteTextFormat>& out) {
            dw->CreateTextFormat(settings.fontFamily.c_str(), nullptr, w, DWRITE_FONT_STYLE_NORMAL,
                                 DWRITE_FONT_STRETCH_NORMAL, size, L"zh-CN", out.GetAddressOf());
            if (out) {
                out->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
                out->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_NEAR);
            }
        };
        makeFmt(mainSize, weight, lyricFmt);
        makeFmt(subSize, DWRITE_FONT_WEIGHT_REGULAR, subLyricFmt);
        clearTextLayouts();
    }

    void ensureDeviceResources(ID2D1RenderTarget* rt) {
        if (!rt)
            return;
        if (targetGen == renderer.targetGeneration() && brushPlayed)
            return;
        releaseVisualResources();
        targetGen = renderer.targetGeneration();
        rebuildTextFormats();

        const D2D1_COLOR_F played = colorTransition.currentColor();
        rt->CreateSolidColorBrush(played, brushPlayed.GetAddressOf());
        rt->CreateSolidColorBrush(D2D1::ColorF(played.r, played.g, played.b, 0.42f),
                                  brushUnplayed.GetAddressOf());
        rt->CreateSolidColorBrush(darkTheme ? D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.56f)
                                            : D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.55f),
                                  brushShadow.GetAddressOf());
        rt->CreateSolidColorBrush(D2D1::ColorF(played.r, played.g, played.b, 0.70f),
                                  brushSecondary.GetAddressOf());
        rt->CreateSolidColorBrush(D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.25f), brushGlow.GetAddressOf());
        rt->CreateSolidColorBrush(D2D1::ColorF(played.r, played.g, played.b, 0.65f),
                                  brushSpectrum.GetAddressOf());

        // 逐字液态填充 5 停靠点 S 曲线渐变遮罩
        {
            const D2D1_GRADIENT_STOP stops[5] = {
                {0.00f, D2D1::ColorF(1.0f, 1.0f, 1.0f, 1.0f)},
                {0.25f, D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.84f)},
                {0.50f, D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.50f)},
                {0.75f, D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.16f)},
                {1.00f, D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.0f)},
            };
            Microsoft::WRL::ComPtr<ID2D1GradientStopCollection> col;
            if (SUCCEEDED(rt->CreateGradientStopCollection(stops, 5, col.GetAddressOf()))) {
                rt->CreateLinearGradientBrush(
                    D2D1::LinearGradientBrushProperties(D2D1::Point2F(0, 0), D2D1::Point2F(1, 0)),
                    col.Get(), liquidMaskBrush.GetAddressOf());
            }
        }
        // 左右边缘羽化遮罩
        {
            const D2D1_GRADIENT_STOP leftStops[2] = {
                {0.0f, D2D1::ColorF(1, 1, 1, 0.0f)},
                {1.0f, D2D1::ColorF(1, 1, 1, 1.0f)},
            };
            const D2D1_GRADIENT_STOP rightStops[2] = {
                {0.0f, D2D1::ColorF(1, 1, 1, 1.0f)},
                {1.0f, D2D1::ColorF(1, 1, 1, 0.0f)},
            };
            Microsoft::WRL::ComPtr<ID2D1GradientStopCollection> c1, c2;
            if (SUCCEEDED(rt->CreateGradientStopCollection(leftStops, 2, c1.GetAddressOf()))) {
                rt->CreateLinearGradientBrush(
                    D2D1::LinearGradientBrushProperties(D2D1::Point2F(0, 0), D2D1::Point2F(1, 0)),
                    c1.Get(), leftFadeBrush.GetAddressOf());
            }
            if (SUCCEEDED(rt->CreateGradientStopCollection(rightStops, 2, c2.GetAddressOf()))) {
                rt->CreateLinearGradientBrush(
                    D2D1::LinearGradientBrushProperties(D2D1::Point2F(0, 0), D2D1::Point2F(1, 0)),
                    c2.Get(), rightFadeBrush.GetAddressOf());
            }
        }
        rt->CreateLayer(nullptr, liquidLayer.GetAddressOf());
        rt->CreateLayer(nullptr, leftFadeLayer.GetAddressOf());
        rt->CreateLayer(nullptr, rightFadeLayer.GetAddressOf());
    }

    void syncBrushes() {
        if (!brushPlayed)
            return;
        const D2D1_COLOR_F c = colorTransition.currentColor();
        brushPlayed->SetColor(c);
        brushUnplayed->SetColor(D2D1::ColorF(c.r, c.g, c.b, darkTheme ? 0.42f : 0.40f));
        brushSecondary->SetColor(D2D1::ColorF(c.r, c.g, c.b, 0.68f));
        brushShadow->SetColor(darkTheme ? D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.56f)
                                        : D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.55f));
        brushSpectrum->SetColor(D2D1::ColorF(c.r, c.g, c.b, 0.62f));
    }

    void buildDisplayLines() {
        displayLines = frame.lyrics;
        for (size_t i = 0; i < displayLines.size(); ++i) {
            if (displayLines[i].chars.empty() && !displayLines[i].text.empty()) {
                displayLines[i].chars =
                    lyric_timing::synthesizeSimulatedKaraokeChars(displayLines, i, frame.durationMs);
            }
        }
    }

    void createLayout(const std::wstring& text, IDWriteTextFormat* fmt,
                      Microsoft::WRL::ComPtr<IDWriteTextLayout>& out, float& w, float& h) {
        out.Reset();
        w = h = 0.0f;
        auto* dw = renderer.dwrite();
        if (!dw || !fmt || text.empty())
            return;
        if (SUCCEEDED(dw->CreateTextLayout(text.c_str(), static_cast<UINT32>(text.size()), fmt,
                                           4096.0f, 128.0f, out.GetAddressOf())) &&
            out) {
            DWRITE_TEXT_METRICS m{};
            if (SUCCEEDED(out->GetMetrics(&m))) {
                w = m.widthIncludingTrailingWhitespace;
                h = m.height;
            }
        }
    }

    bool shouldShowLyrics() const { return !collapsed; }
    bool shouldShowCover() const { return settings.showCover; }

    int desiredWidthPx() const {
        const float scale = dipScale();
        RECT tbRect{};
        if (taskbarWnd)
            GetWindowRect(taskbarWnd, &tbRect);
        const int tbH = std::max(32, static_cast<int>(tbRect.bottom - tbRect.top));
        const float hDip = static_cast<float>(tbH) / scale;
        const float coverSize = shouldShowCover() ? std::max(24.0f, hDip - kCoverPadDip * 2.0f) : 0.0f;
        const float coverSlot = shouldShowCover() ? (coverSize + kCoverPadDip * 2.0f) : 0.0f;

        if (collapsed) {
            // 暂停收起态：仅保留极简圆形封面装饰
            const float badgeDip = std::max(44.0f, coverSlot);
            return static_cast<int>(std::ceil(badgeDip * scale));
        }

        // 原版基准：默认 100% 对应 280 DIP 最大长度，按当前歌词宽度在 [160, max] 自动调整
        const float baseMaxDip =
            kMaxWidthDip * static_cast<float>(std::clamp(settings.embeddedWidthPercent, 60, 200)) /
            100.0f;
        const float minDip = std::min(kMinWidthDip, baseMaxDip);
        const float activeTextW = std::max(lyricW, settings.doubleLineLyrics ? nextW : 0.0f);
        float desiredDip = baseMaxDip;
        if (activeTextW > 1.0f) {
            const float contentDip = coverSlot + activeTextW + kTextPadDip * 2.5f;
            desiredDip = std::clamp(contentDip, minDip, baseMaxDip);
        }
        return static_cast<int>(std::ceil(desiredDip * scale));
    }

    taskbar_detail::PlacementInput buildPlacementInput(int desiredMajorPx) const {
        taskbar_detail::PlacementInput in;
        if (!taskbarWnd)
            return in;
        GetWindowRect(taskbarWnd, &in.taskbar);
        in.edge = taskbar_detail::queryTaskbarEdge(taskbarWnd, in.taskbar);
        in.vertical = taskbar_detail::isVerticalTaskbarEdge(in.edge);
        in.allowOverlap = settings.allowOverlap;
        in.positionMode = settings.taskbarAnchor.mode;
        in.anchorRatio = settings.taskbarAnchor.ratio;
        in.anchorEdge = settings.taskbarAnchor.edge;
        const float scale = dipScale();
        const float baseMaxDip =
            kMaxWidthDip * static_cast<float>(std::clamp(settings.embeddedWidthPercent, 60, 200)) /
            100.0f;
        const float minDip = std::min(kMinWidthDip, baseMaxDip);
        in.gap = static_cast<int>(std::round(8.0f * scale));
        in.minMajor = collapsed ? desiredMajorPx : static_cast<int>(std::round(minDip * scale));
        in.compressedMinMajor =
            collapsed ? desiredMajorPx
                      : static_cast<int>(std::round(minDip * kCompressedMinWidthRatio * scale));
        in.maxMajor = desiredMajorPx;
        in.crossPixels = taskbar_detail::taskbarCrossPixels(in.taskbar, in.edge);
        in.crossMargin = 0;

        taskbar_detail::OccupiedRegions occ;
        occ.vertical = in.vertical;
        if (HWND notify = FindWindowExW(taskbarWnd, nullptr, L"TrayNotifyWnd", nullptr)) {
            if (IsWindowVisible(notify) && GetWindowRect(notify, &occ.notifyRect))
                occ.hasNotify = true;
        }
        if (HWND start = FindWindowExW(taskbarWnd, nullptr, L"Start", nullptr)) {
            if (IsWindowVisible(start) && GetWindowRect(start, &occ.startRect))
                occ.hasStart = true;
        }
        RECT liveMonitorRect{};
        if (zeno::shared::TaskbarLayoutCoordinator::Instance().GetMonitorRect(liveMonitorRect))
            occ.trafficMonitor = liveMonitorRect;
        else
            occ.trafficMonitor = rcTrafficMonitor;
        occ.buttons = uiaButtons;
        occ.kugouWindows = kugouWindows;
        in.occupied = taskbar_detail::occupiedIntervals(occ);
        return in;
    }

    void applyWindowRect(const taskbar_detail::WindowPlacement& wp) {
        if (!hwnd || !taskbarWnd || wp.width <= 0 || wp.height <= 0)
            return;
        if (taskbar_detail::sameWindowGeometry(wp, currentPlacement))
            return;
        RECT tbRect{};
        GetWindowRect(taskbarWnd, &tbRect);
        const int localX = wp.x - tbRect.left;
        const int localY = wp.y - tbRect.top;
        SetWindowPos(hwnd, HWND_TOP, localX, localY, wp.width, wp.height,
                     SWP_NOACTIVATE | SWP_NOOWNERZORDER);
        currentPlacement = wp;
    }

    void updatePlacement(bool animateSize) {
        if (!ensureTaskbarAttached() || !probeReady)
            return;
        const int desiredPx = desiredWidthPx();
        auto input = buildPlacementInput(desiredPx);
        taskbar_detail::WindowPlacement next{};
        placementStatus = taskbar_detail::calculatePlacement(input, next);
        if (placementStatus == TaskbarPlacementStatus::NoSpace ||
            placementStatus == TaskbarPlacementStatus::Unavailable) {
            if (displayed) {
                ShowWindow(hwnd, SW_HIDE);
                displayed = false;
            }
            probe.setFast(true);
            return;
        }
        probe.setFast(false);
        targetPlacement = next;
        if (animateSize && displayed && currentPlacement.width > 0 &&
            !taskbar_detail::sameWindowGeometry(currentPlacement, next)) {
            sizeAnimActive = true;
            sizeAnimStartMs = GetTickCount64();
            sizeAnimFrom = currentPlacement;
            sizeAnimTo = next;
            startScheduler();
        } else {
            sizeAnimActive = false;
            applyWindowRect(next);
        }
        if (!displayed && settings.enabled && frame.sessionAlive && !displaySuspended) {
            ShowWindow(hwnd, SW_SHOWNOACTIVATE);
            displayed = true;
        }
    }

    void pollProbeResult() {
        if (auto res = probe.take()) {
            rcTrafficMonitor = res->rcTm;
            uiaButtons = std::move(res->buttons);
            kugouWindows = std::move(res->kugouWindows);
            const bool firstReady = !probeReady;
            probeReady = true;
            if (firstReady && hwnd)
                SetTimer(hwnd, kTimerProbePoll, 3000, nullptr);
            if (!dragging) {
                const auto prevPlacement = currentPlacement;
                const bool wasDisplayed = displayed;
                updatePlacement(false);
                if (firstReady || !wasDisplayed ||
                    !taskbar_detail::sameWindowGeometry(prevPlacement, currentPlacement)) {
                    renderFrame();
                }
            }
        }
    }

    void updatePauseCollapseState() {
        if (!hwnd)
            return;
        const bool eligible = settings.enabled && frame.sessionAlive && settings.pauseCollapseLyrics &&
                              settings.showCover;
        const bool playing = frame.status == PlaybackStatus::Playing;
        const ULONGLONG now = GetTickCount64();
        pausedContent.setHiddenContent({eligible, false, false});
        pausedContent.update({eligible, playing, dragging}, now);
        const bool wantCollapsed = pausedContent.hidesLyrics();
        if (wantCollapsed != collapsed) {
            collapsed = wantCollapsed;
            KillTimer(hwnd, kTimerPauseCollapse);
            updatePlacement(true);
            renderFrame();
        } else if (eligible && !playing && !collapsed) {
            SetTimer(hwnd, kTimerPauseCollapse,
                     static_cast<UINT>(taskbar_detail::PausedContent::kCollapseDelayMs), nullptr);
        } else if (playing) {
            KillTimer(hwnd, kTimerPauseCollapse);
        }
    }

    void updateActiveLine(int64_t posMs, ULONGLONG now, bool allowTransition) {
        int nextIdx = -1;
        if (!displayLines.empty())
            nextIdx = LyricProvider::findLine(displayLines, posMs);

        std::wstring mainText;
        std::wstring nextText;
        if (nextIdx >= 0 && nextIdx < static_cast<int>(displayLines.size())) {
            mainText = displayLines[nextIdx].text;
            if (settings.doubleLineLyrics && nextIdx + 1 < static_cast<int>(displayLines.size()))
                nextText = displayLines[nextIdx + 1].text;
        } else if (frame.lyricLoading) {
            mainText = L"搜索歌词中...";
        } else if (!displayLines.empty()) {
            // 前奏期：提前展示第一句未唱歌词，保持极简纯歌词观感
            mainText = displayLines.front().text;
        } else if (!frame.title.empty()) {
            // 纯音乐或暂未匹配到歌词时才兜底展示曲名
            mainText = frame.title;
        }

        if (nextIdx != currentLine) {
            if (allowTransition && lyricLayout && !cachedLyricText.empty() &&
                cachedLyricText != mainText) {
                outgoingLine = currentLine;
                outgoingLayout = lyricLayout;
                outgoingW = lyricW;
                outgoingH = lyricH;
                lineTransStartMs = now;
                lineTransRunning = true;
            } else {
                lineTransRunning = false;
                outgoingLayout.Reset();
            }
            currentLine = nextIdx;
            cachedLyricText = mainText;
            createLayout(cachedLyricText, lyricFmt.Get(), lyricLayout, lyricW, lyricH);
            karaoke.clearGeometry();
            if (currentLine >= 0 && lyricLayout)
                karaoke.build(displayLines, currentLine, lyricLayout.Get());
            textScroll.resetLyric();
            if (currentLine >= 0)
                textScroll.setLineTiming(displayLines, currentLine, lyricW, 24.0f);
            if (!dragging && !collapsed && probeReady) {
                const int wantedPx = desiredWidthPx();
                if (std::abs(wantedPx - targetPlacement.width) >=
                    static_cast<int>(std::round(14.0f * dipScale()))) {
                    updatePlacement(true);
                }
            }
        } else if (cachedLyricText != mainText) {
            cachedLyricText = mainText;
            createLayout(cachedLyricText, lyricFmt.Get(), lyricLayout, lyricW, lyricH);
            karaoke.clearGeometry();
            if (currentLine >= 0 && lyricLayout)
                karaoke.build(displayLines, currentLine, lyricLayout.Get());
            textScroll.resetLyric();
        }

        if (cachedNextText != nextText) {
            cachedNextText = nextText;
            createLayout(cachedNextText, subLyricFmt.Get(), nextLayout, nextW, nextH);
            textScroll.resetSecondary();
        }
    }

    void ensureCoverDecoded(ID2D1RenderTarget* rt, float size) {
        if (!rt || size <= 2.0f)
            return;
        const UINT targetPx =
            std::max<UINT>(32, static_cast<UINT>(std::ceil(size * dipScale() * 1.5f)));
        const auto currentOwner = decodedCoverOwner.lock();
        const bool sameBytes = (currentOwner == frame.coverBytes);
        if (!sameBytes || decodedCoverPx != targetPx) {
            decodedCoverOwner = frame.coverBytes;
            decodedCoverPx = targetPx;
            coverBrush.Reset();
            coverBrushSource = nullptr;
            coverImage.decode(rt, frame.coverBytes.get(), dpi, targetPx);
        }
        if (ID2D1Bitmap* bmp = coverImage.bitmap()) {
            if (!coverBrush || coverBrushSource != bmp) {
                coverBrush.Reset();
                rt->CreateBitmapBrush(bmp, D2D1::BitmapBrushProperties(
                                               D2D1_EXTEND_MODE_CLAMP, D2D1_EXTEND_MODE_CLAMP,
                                               D2D1_BITMAP_INTERPOLATION_MODE_LINEAR),
                                      coverBrush.GetAddressOf());
                coverBrushSource = bmp;
            }
        }
    }

    // 圆形呼吸光晕专辑封面
    void drawCircularGlowingCover(ID2D1RenderTarget* rt, float x, float y, float size,
                                  bool playing) {
        if (!rt || size <= 2.0f)
            return;
        const float r = size * 0.5f;
        const D2D1_POINT_2F center = D2D1::Point2F(x + r, y + r);
        coverHitRect = D2D1::RectF(x, y, x + size, y + size);

        if (brushGlow) {
            const float strength = playing ? (0.5f - 0.5f * std::cos(glowPhase * 2.0f * kPi)) : 0.25f;
            const float maxSpread = std::min(4.2f, size * 0.14f) * (0.58f + 0.42f * strength);
            const float peakAlpha = (darkTheme ? 0.40f : 0.28f) + 0.34f * strength;
            const COLORREF glowSeed =
                frame.hasAlbumColor ? frame.albumColor : colorTransition.currentColorRef();
            D2D1_COLOR_F tint = liftGlowColor(glowSeed, !darkTheme);
            tint.a = peakAlpha / static_cast<float>(kGlowLayers);
            brushGlow->SetColor(tint);
            for (int i = kGlowLayers; i >= 1; --i) {
                const float inflate = maxSpread * static_cast<float>(i) / static_cast<float>(kGlowLayers);
                rt->FillEllipse(D2D1::Ellipse(center, r + inflate, r + inflate), brushGlow.Get());
            }
        }

        if (ID2D1Bitmap* bmp = coverImage.bitmap(); bmp && coverBrush) {
            const D2D1_SIZE_F bmpSize = bmp->GetSize();
            if (bmpSize.width > 0.0f && bmpSize.height > 0.0f) {
                const float sx = size / bmpSize.width;
                const float sy = size / bmpSize.height;
                coverBrush->SetTransform(D2D1::Matrix3x2F::Scale(sx, sy) *
                                         D2D1::Matrix3x2F::Translation(x, y));
                rt->FillEllipse(D2D1::Ellipse(center, r, r), coverBrush.Get());
            }
        } else if (brushGlow) {
            brushGlow->SetColor(darkTheme ? D2D1::ColorF(1, 1, 1, 0.14f)
                                          : D2D1::ColorF(0, 0, 0, 0.10f));
            rt->FillEllipse(D2D1::Ellipse(center, r, r), brushGlow.Get());
        }

        if (brushGlow) {
            brushGlow->SetColor(darkTheme ? D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.24f)
                                          : D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.16f));
            rt->DrawEllipse(D2D1::Ellipse(center, r - 0.35f, r - 0.35f), brushGlow.Get(), 0.75f);
        }
    }

    // 固化底缘频谱带（BottomBand）
    void drawBottomSpectrumBand(ID2D1RenderTarget* rt, float x, float h, float width) {
        if (!rt || !brushSpectrum || width <= 8.0f)
            return;
        const D2D1_COLOR_F base = brushSpectrum->GetColor();
        const int count = std::max(1, static_cast<int>(width / 4.2f));
        const float pitch = width / static_cast<float>(count);
        const float maxH = std::min(5.2f, h * 0.13f);
        const float baseY = h - 0.6f;

        auto visualLevel = [&](int idx) {
            if (count <= 1)
                return std::clamp(spectrumBands[0], 0.0f, 1.0f);
            const float pos = static_cast<float>(idx) / static_cast<float>(count - 1) *
                              static_cast<float>(kSpectrumBands - 1);
            const int left = std::min(kSpectrumBands - 2, static_cast<int>(pos));
            const float t = pos - static_cast<float>(left);
            const float s = t * t * (3.0f - 2.0f * t);
            return std::clamp(spectrumBands[left] + (spectrumBands[left + 1] - spectrumBands[left]) * s,
                              0.0f, 1.0f);
        };

        for (int i = 0; i < count; ++i) {
            const float level = visualLevel(i);
            const float t = (static_cast<float>(i) + 0.5f) / static_cast<float>(count);
            const float edge = std::min(1.0f, std::min(t, 1.0f - t) * 14.0f);
            const float lift = level * 0.28f;
            brushSpectrum->SetColor(D2D1::ColorF(
                base.r + (1.0f - base.r) * lift, base.g + (1.0f - base.g) * lift,
                base.b + (1.0f - base.b) * lift, base.a * edge * (0.45f + 0.55f * level)));
            const float barH = 0.8f + level * maxH;
            rt->FillRectangle(
                D2D1::RectF(x + i * pitch, baseY - barH, x + i * pitch + pitch * 0.58f, baseY),
                brushSpectrum.Get());
        }
        brushSpectrum->SetColor(base);
    }

    // 居中对齐 + 水平跑马灯 + 边缘羽化 + 极简阴影 + 逐字液态填充
    void drawLyricLine(ID2D1RenderTarget* rt, IDWriteTextLayout* layout, float textW, float textH,
                       float areaX, float areaY, float areaW, float offset, bool dualCopy,
                       bool useKaraoke, float karaokeX, float opacity, bool primaryStyle) {
        if (!rt || !layout || areaW <= 2.0f || opacity <= 0.01f)
            return;

        const auto edgeFade = taskbar_detail::computeMarqueeEdgeFade(
            textW, areaW, offset, dualCopy, kEdgeFadeDip, kEdgeFadeDip, 0.0f);

        const D2D1_RECT_F clip = D2D1::RectF(areaX, areaY - 2.0f, areaX + areaW, areaY + textH + 2.0f);
        const bool pushLeft = edgeFade.startBand > 0.5f && leftFadeBrush && leftFadeLayer;
        const bool pushRight = edgeFade.endBand > 0.5f && rightFadeBrush && rightFadeLayer;

        if (pushRight) {
            rightFadeBrush->SetStartPoint(D2D1::Point2F(areaX + areaW - edgeFade.endBand, 0.0f));
            rightFadeBrush->SetEndPoint(D2D1::Point2F(areaX + areaW, 0.0f));
            rt->PushLayer(D2D1::LayerParameters(clip, nullptr, D2D1_ANTIALIAS_MODE_PER_PRIMITIVE,
                                                D2D1::Matrix3x2F::Identity(), 1.0f,
                                                rightFadeBrush.Get()),
                          rightFadeLayer.Get());
        }
        if (pushLeft) {
            leftFadeBrush->SetStartPoint(D2D1::Point2F(areaX, 0.0f));
            leftFadeBrush->SetEndPoint(D2D1::Point2F(areaX + edgeFade.startBand, 0.0f));
            rt->PushLayer(D2D1::LayerParameters(clip, nullptr, D2D1_ANTIALIAS_MODE_PER_PRIMITIVE,
                                                D2D1::Matrix3x2F::Identity(), 1.0f,
                                                leftFadeBrush.Get()),
                          leftFadeLayer.Get());
        } else {
            rt->PushAxisAlignedClip(clip, D2D1_ANTIALIAS_MODE_ALIASED);
        }

        float bases[2]{};
        int count = 0;
        if (!dualCopy) {
            bases[count++] =
                (textW <= areaW) ? (areaX + (areaW - textW) * 0.5f) : (areaX - offset);
        } else {
            bases[count++] = areaX - offset;
            bases[count++] = areaX - offset + textW + kTextPadDip * 2.0f;
        }

        auto drawShadowed = [&](ID2D1Brush* fillBrush, float xPos) {
            if (brushShadow) {
                const float oldA = brushShadow->GetOpacity();
                brushShadow->SetOpacity(oldA * opacity);
                rt->DrawTextLayout(D2D1::Point2F(xPos, areaY + 1.0f), layout, brushShadow.Get(),
                                   D2D1_DRAW_TEXT_OPTIONS_NO_SNAP);
                brushShadow->SetOpacity(oldA);
            }
            const float oldA = fillBrush->GetOpacity();
            fillBrush->SetOpacity(oldA * opacity);
            rt->DrawTextLayout(D2D1::Point2F(xPos, areaY), layout, fillBrush,
                               D2D1_DRAW_TEXT_OPTIONS_NO_SNAP);
            fillBrush->SetOpacity(oldA);
        };

        ID2D1Brush* baseBrush = primaryStyle
                                    ? (useKaraoke ? static_cast<ID2D1Brush*>(brushUnplayed.Get())
                                                  : static_cast<ID2D1Brush*>(brushPlayed.Get()))
                                    : static_cast<ID2D1Brush*>(brushSecondary.Get());

        for (int i = 0; i < count; ++i)
            drawShadowed(baseBrush, bases[i]);

        // 逐字液态填充（5 停靠点 S 曲线微倾羽化遮罩）
        if (primaryStyle && useKaraoke && karaokeX > 0.0f && brushPlayed) {
            const float progress = textW > 0.0f ? std::clamp(karaokeX / textW, 0.0f, 1.0f) : 0.0f;
            const float oldPlayedOp = brushPlayed->GetOpacity();
            brushPlayed->SetOpacity(oldPlayedOp * opacity);

            if (progress >= 0.999f || !liquidMaskBrush || !liquidLayer) {
                rt->DrawTextLayout(D2D1::Point2F(bases[0], areaY), layout, brushPlayed.Get(),
                                   D2D1_DRAW_TEXT_OPTIONS_NO_SNAP);
            } else {
                const float feather = std::clamp(settings.fontSize * 0.55f, 7.0f, 16.0f);
                const float center = bases[0] - feather * 0.5f + progress * (textW + feather);
                const float cy = areaY + textH * 0.5f;
                const float tilt = std::clamp(textH * 0.22f, 2.5f, 6.0f) +
                                   std::sin(liquidPhase * 3.2f) * 1.2f;
                liquidMaskBrush->SetStartPoint(D2D1::Point2F(center - feather * 0.5f, cy + tilt));
                liquidMaskBrush->SetEndPoint(D2D1::Point2F(center + feather * 0.5f, cy - tilt));
                const float maxRight =
                    std::min(bases[0] + textW + 2.0f, center + feather * 0.5f + std::abs(tilt) + 4.0f);
                const D2D1_RECT_F liquidBounds =
                    D2D1::RectF(bases[0] - 1.0f, areaY - 2.0f, std::max(bases[0], maxRight),
                                areaY + textH + 2.0f);
                rt->PushLayer(D2D1::LayerParameters(liquidBounds, nullptr,
                                                    D2D1_ANTIALIAS_MODE_PER_PRIMITIVE,
                                                    D2D1::Matrix3x2F::Identity(), 1.0f,
                                                    liquidMaskBrush.Get()),
                              liquidLayer.Get());
                rt->DrawTextLayout(D2D1::Point2F(bases[0], areaY), layout, brushPlayed.Get(),
                                   D2D1_DRAW_TEXT_OPTIONS_NO_SNAP);
                rt->PopLayer();
            }
            brushPlayed->SetOpacity(oldPlayedOp);
        }

        if (pushLeft)
            rt->PopLayer();
        else
            rt->PopAxisAlignedClip();
        if (pushRight)
            rt->PopLayer();
    }

    bool shouldKeepAnimating(bool playing, bool hasSpectrumEnergy, bool karaokeMoving) const {
        if (displaySuspended || !displayed || !settings.enabled || !frame.sessionAlive)
            return false;
        if (playing)
            return true;
        if (sizeAnimActive || lineTransRunning || colorTransition.active() || hasSpectrumEnergy ||
            karaokeMoving || textScroll.animating())
            return true;
        return false;
    }

    void renderFrame() {
        if (destroying || displaySuspended || !settings.enabled || !frame.sessionAlive) {
            enterStandbyHidden();
            return;
        }
        if (!ensureTaskbarAttached() || !probeReady)
            return;

        const ULONGLONG now = GetTickCount64();
        const bool playing = frame.status == PlaybackStatus::Playing;

        if (sizeAnimActive) {
            const float t = static_cast<float>(now - sizeAnimStartMs) /
                            static_cast<float>(kSizeTransitionMs);
            if (t >= 1.0f) {
                sizeAnimActive = false;
                applyWindowRect(sizeAnimTo);
            } else {
                applyWindowRect(taskbar_detail::interpolateWindowPlacement(sizeAnimFrom, sizeAnimTo,
                                                                           easeOutCubic(t)));
            }
        }
        if (currentPlacement.width <= 0 || currentPlacement.height <= 0) {
            updatePlacement(false);
            if (currentPlacement.width <= 0 || currentPlacement.height <= 0)
                return;
        }
        if (!displayed) {
            ShowWindow(hwnd, SW_SHOWNOACTIVATE);
            displayed = true;
        }

        if (!renderer.bind(currentPlacement.width, currentPlacement.height)) {
            renderer.releaseAll();
            return;
        }
        ID2D1RenderTarget* rt = renderer.renderTarget();
        if (!rt)
            return;
        ensureDeviceResources(rt);

        colorTransition.advance(now);
        syncBrushes();

        if (playing) {
            if (glowTickMs == 0 || now < glowTickMs)
                glowTickMs = now;
            const ULONGLONG dtGlow = std::min<ULONGLONG>(now - glowTickMs, 100);
            glowTickMs = now;
            glowPhase = std::fmod(glowPhase + static_cast<float>(dtGlow) / kGlowPeriodMs, 1.0f);

            if (liquidTickMs == 0 || now < liquidTickMs)
                liquidTickMs = now;
            const ULONGLONG dtLiq = std::min<ULONGLONG>(now - liquidTickMs, 100);
            liquidTickMs = now;
            liquidPhase += static_cast<float>(dtLiq) / 1000.0f;
        } else {
            glowTickMs = now;
            liquidTickMs = now;
        }

        bool spectrumEnergy = false;
        if (settings.spectrumEnabled && shouldShowLyrics() && spectrumReader) {
            const auto raw = spectrumReader();
            for (int i = 0; i < kSpectrumBands; ++i) {
                const float v = playing ? raw[i] : (spectrumBands[i] * 0.75f);
                spectrumBands[i] = v < 0.004f ? 0.0f : v;
                if (spectrumBands[i] > 0.004f)
                    spectrumEnergy = true;
            }
        } else {
            spectrumBands.fill(0.0f);
        }

        const float scale = dipScale();
        const float wDip = static_cast<float>(currentPlacement.width) / scale;
        const float hDip = static_cast<float>(currentPlacement.height) / scale;
        const int64_t posMs = currentPositionMs();

        if (shouldShowLyrics())
            updateActiveLine(posMs, now, playing);

        const bool showCover = shouldShowCover();
        const float coverSize = showCover ? std::max(22.0f, hDip - kCoverPadDip * 2.0f) : 0.0f;
        const float coverX = collapsed ? (wDip - coverSize) * 0.5f : kCoverPadDip;
        const float coverY = (hDip - coverSize) * 0.5f;
        const float lyricAreaX = showCover ? (coverX + coverSize + kCoverPadDip + 2.0f) : kTextPadDip;
        const float lyricAreaW = std::max(0.0f, wDip - lyricAreaX - kTextPadDip);

        float karaokeX = 0.0f;
        bool useKaraoke = false;
        if (shouldShowLyrics() && currentLine >= 0 && lyricLayout &&
            !displayLines[currentLine].chars.empty()) {
            useKaraoke = true;
            karaokeX = karaoke.advance(currentLine, lyricLayout.Get(), posMs, true,
                                       lineTransRunning, now);
        }

        TextScrollInput scrollIn{};
        scrollIn.now = now;
        scrollIn.animations = playing;
        scrollIn.wasTransitioning = lineTransRunning;
        scrollIn.playing = playing;
        scrollIn.karaoke = useKaraoke;
        scrollIn.songInfoVisible = false;
        scrollIn.areaValid = lyricAreaW > 8.0f;
        scrollIn.area = lyricAreaW;
        scrollIn.lyricWidth = lyricW;
        scrollIn.secondaryWidth = nextW;
        scrollIn.karaokeProgress = karaokeX;
        textScroll.advance(scrollIn);

        if (showCover)
            ensureCoverDecoded(rt, coverSize);

        rt->BeginDraw();
        rt->Clear(D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.0f));

        if (dragging && brushGlow) {
            brushGlow->SetColor(darkTheme ? D2D1::ColorF(1, 1, 1, 0.10f)
                                          : D2D1::ColorF(0, 0, 0, 0.08f));
            rt->FillRoundedRectangle(
                D2D1::RoundedRect(D2D1::RectF(1.0f, 1.0f, wDip - 1.0f, hDip - 1.0f), 6.0f, 6.0f),
                brushGlow.Get());
        }

        if (showCover)
            drawCircularGlowingCover(rt, coverX, coverY, coverSize, playing);
        else
            coverHitRect = {};

        if (shouldShowLyrics() && lyricAreaW > 12.0f) {
            const float spectrumReserve = settings.spectrumEnabled ? 4.5f : 0.0f;
            const float availH = std::max(14.0f, hDip - spectrumReserve);
            const bool twoLines = settings.doubleLineLyrics && nextLayout && !cachedNextText.empty();

            float mainTargetY = (availH - lyricH) * 0.5f;
            float nextTargetY = mainTargetY + lyricH + 1.0f;
            if (twoLines) {
                const float totalH = lyricH + nextH + 1.0f;
                mainTargetY = std::max(1.0f, (availH - totalH) * 0.5f);
                nextTargetY = mainTargetY + lyricH + 1.0f;
            }

            if (lineTransRunning) {
                const float rawT = static_cast<float>(now - lineTransStartMs) /
                                   static_cast<float>(kLineTransitionMs);
                if (rawT >= 1.0f) {
                    lineTransRunning = false;
                    outgoingLayout.Reset();
                } else {
                    const float eased = easeOutCubic(rawT);
                    const float shift = std::min(12.0f, availH * 0.34f);
                    if (outgoingLayout) {
                        drawLyricLine(rt, outgoingLayout.Get(), outgoingW, outgoingH, lyricAreaX,
                                      mainTargetY - shift * eased, lyricAreaW, 0.0f, false, false,
                                      0.0f, 1.0f - eased, true);
                    }
                    if (lyricLayout) {
                        drawLyricLine(rt, lyricLayout.Get(), lyricW, lyricH, lyricAreaX,
                                      mainTargetY + shift * (1.0f - eased), lyricAreaW,
                                      textScroll.lyric(), textScroll.lyricDualCopy(), useKaraoke,
                                      karaokeX, eased, true);
                    }
                    if (twoLines) {
                        drawLyricLine(rt, nextLayout.Get(), nextW, nextH, lyricAreaX,
                                      nextTargetY + shift * 0.5f * (1.0f - eased), lyricAreaW,
                                      textScroll.secondary(), textScroll.secondaryDualCopy(), false,
                                      0.0f, eased * 0.72f, false);
                    }
                }
            }

            if (!lineTransRunning) {
                if (lyricLayout) {
                    drawLyricLine(rt, lyricLayout.Get(), lyricW, lyricH, lyricAreaX, mainTargetY,
                                  lyricAreaW, textScroll.lyric(), textScroll.lyricDualCopy(),
                                  useKaraoke, karaokeX, 1.0f, true);
                }
                if (twoLines) {
                    drawLyricLine(rt, nextLayout.Get(), nextW, nextH, lyricAreaX, nextTargetY,
                                  lyricAreaW, textScroll.secondary(), textScroll.secondaryDualCopy(),
                                  false, 0.0f, 0.72f, false);
                }
            }

            if (settings.spectrumEnabled)
                drawBottomSpectrumBand(rt, lyricAreaX, hDip, lyricAreaW);
        }

        const HRESULT hr = rt->EndDraw();
        if (hr == D2DERR_RECREATE_TARGET) {
            releaseVisualResources();
            renderer.releaseAll();
            return;
        }
        renderer.present(hwnd, 255);

        const bool karaokeMoving = useKaraoke && !karaoke.settled() && playing;
        if (shouldKeepAnimating(playing, spectrumEnergy, karaokeMoving)) {
            startScheduler();
        } else {
            stopScheduler();
            // Paused & completely settled: final static frame is already held by DWM via
            // UpdateLayeredWindow, so release ID2D1DCRenderTarget (D3D10Warp) & GDI DIB
            // while keeping the collapsed circular cover visible and interactive.
            const bool collapseDone = !settings.pauseCollapseLyrics || !settings.showCover || collapsed;
            if (!playing && !dragging && collapseDone) {
                releaseVisualResources();
                renderer.releaseAll();
            }
        }
    }

    void beginDrag(POINT screenPt) {
        if (!taskbarWnd)
            return;
        dragging = true;
        SetCapture(hwnd);
        auto input = buildPlacementInput(desiredWidthPx());
        dragAnchors = taskbar_detail::collectAvailableAnchors(input, desiredWidthPx());
        dragAnchorIndex = taskbar_detail::findActiveAnchorIndex(
            dragAnchors, settings.taskbarAnchor, currentPlacement, input.vertical);
        updateDragPreview(screenPt);
    }

    void updateDragPreview(POINT screenPt) {
        if (!dragging || dragAnchors.empty())
            return;
        RECT tbRect{};
        GetWindowRect(taskbarWnd, &tbRect);
        const bool vertical =
            taskbar_detail::isVerticalTaskbarEdge(taskbar_detail::queryTaskbarEdge(taskbarWnd, tbRect));
        const int major = vertical ? screenPt.y : screenPt.x;
        const int nextIdx =
            taskbar_detail::selectDragAnchorIndex(dragAnchors, major, vertical, dragAnchorIndex, 16);
        if (nextIdx >= 0 && nextIdx != dragAnchorIndex &&
            nextIdx < static_cast<int>(dragAnchors.size())) {
            dragAnchorIndex = nextIdx;
            applyWindowRect(dragAnchors[dragAnchorIndex].previewPlacement);
            renderFrame();
        }
    }

    void endDrag(bool commit) {
        if (!dragging)
            return;
        dragging = false;
        if (GetCapture() == hwnd)
            ReleaseCapture();
        if (commit && dragAnchorIndex >= 0 &&
            dragAnchorIndex < static_cast<int>(dragAnchors.size())) {
            const auto newAnchor = dragAnchors[dragAnchorIndex].spec;
            if (!(newAnchor == settings.taskbarAnchor)) {
                settings.taskbarAnchor = newAnchor;
                if (onAnchorChanged)
                    onAnchorChanged(newAnchor);
            }
        }
        dragAnchors.clear();
        dragAnchorIndex = -1;
        updatePlacement(false);
        renderFrame();
    }

    LRESULT handleMessage(UINT msg, WPARAM wp, LPARAM lp) {
        if (destroying && msg != WM_NCDESTROY)
            return DefWindowProcW(hwnd, msg, wp, lp);

        switch (msg) {
        case kMsgScheduledFrame:
            scheduler.acknowledge();
            renderFrame();
            return 0;

        case WM_TIMER:
            if (wp == kTimerPauseCollapse) {
                KillTimer(hwnd, kTimerPauseCollapse);
                updatePauseCollapseState();
                return 0;
            }
            if (wp == kTimerProbePoll) {
                pollProbeResult();
                return 0;
            }
            if (wp == kTimerReattach) {
                KillTimer(hwnd, kTimerReattach);
                if (!settings.enabled || !frame.sessionAlive || displaySuspended) {
                    reattachAttempts = 0;
                    return 0;
                }
                ++reattachAttempts;
                if (ensureTaskbarAttached()) {
                    reattachAttempts = 0;
                    probe.start();
                    SetTimer(hwnd, kTimerProbePoll, 200, nullptr);
                    pollProbeResult();
                    updatePauseCollapseState();
                    renderFrame();
                } else if (reattachAttempts < kMaxReattachAttempts) {
                    SetTimer(hwnd, kTimerReattach, 300, nullptr);
                }
                return 0;
            }
            break;

        case WM_LBUTTONDOWN:
            pointerDown = true;
            GetCursorPos(&pointerDownScreen);
            return 0;

        case WM_MOUSEMOVE:
            if (!(wp & MK_LBUTTON)) {
                pointerDown = false;
                if (dragging)
                    endDrag(false);
                return 0;
            }
            if (pointerDown && !dragging) {
                POINT pt{};
                GetCursorPos(&pt);
                if (std::abs(pt.x - pointerDownScreen.x) >= 6 ||
                    std::abs(pt.y - pointerDownScreen.y) >= 6)
                    beginDrag(pt);
            } else if (dragging) {
                POINT pt{};
                GetCursorPos(&pt);
                updateDragPreview(pt);
            }
            return 0;

        case WM_LBUTTONUP: {
            const bool wasDragging = dragging;
            pointerDown = false;
            if (wasDragging) {
                endDrag(true);
            } else {
                const float xDip = static_cast<float>(GET_X_LPARAM(lp)) / dipScale();
                const float yDip = static_cast<float>(GET_Y_LPARAM(lp)) / dipScale();
                if (xDip >= coverHitRect.left && xDip <= coverHitRect.right &&
                    yDip >= coverHitRect.top && yDip <= coverHitRect.bottom) {
                    if (onCoverClick)
                        onCoverClick();
                }
            }
            return 0;
        }
        case WM_CAPTURECHANGED:
            pointerDown = false;
            if (dragging)
                endDrag(false);
            return 0;

        case WM_RBUTTONUP: {
            POINT pt{};
            GetCursorPos(&pt);
            if (onContextMenu)
                onContextMenu(pt);
            return 0;
        }

        case WM_DPICHANGED:
            dpi = HIWORD(wp);
            renderer.setDpi(dpi, monitor);
            rebuildTextFormats();
            updatePlacement(false);
            renderFrame();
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
            if (self) {
                const bool unexpectedDestroy = !self->destroying;
                const HWND oldTaskbar = self->taskbarWnd;
                self->hwnd = nullptr;
                self->resetTaskbarBindingState();
                if (unexpectedDestroy) {
                    // Explorer 重启导致旧 Shell_TrayWnd 连带销毁子窗口：
                    // 异步重建宿主窗口并启动有界重连，避免在 WM_NCDESTROY 内部重入。
                    self->deadTaskbarWnd = oldTaskbar;
                    self->reattachAttempts = 0;
                    if (self->ownerThread) {
                        self->ownerThread->post([weak = self->selfWeak] {
                            if (auto s = weak.lock(); s && !s->destroying)
                                s->recoverAfterTaskbarRestart(false);
                        });
                    }
                }
            }
            return DefWindowProcW(hwnd, msg, wp, lp);
        }
        if (self)
            return self->handleMessage(msg, wp, lp);
        return DefWindowProcW(hwnd, msg, wp, lp);
    }
};

TaskbarHost::TaskbarHost()
    : callbacks_(std::make_unique<UiDispatcher>()),
      thread_(std::make_unique<UiThread>(L"taskbar")),
      impl_(std::make_shared<Impl>()) {}

TaskbarHost::~TaskbarHost() { destroy(); }

void TaskbarHost::destroy() {
    if (callbacks_)
        callbacks_->close();
    if (thread_ && impl_) {
        auto impl = std::move(impl_);
        thread_->invoke([impl = std::move(impl)]() mutable { impl.reset(); });
    }
    thread_.reset();
    callbacks_.reset();
}

bool TaskbarHost::create(HINSTANCE inst) {
    return thread_->invoke([impl = impl_, inst, owner = thread_.get()]() -> bool {
        WNDCLASSEXW wc{};
        wc.cbSize = sizeof(wc);
        wc.lpfnWndProc = Impl::wndProc;
        wc.hInstance = inst;
        wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
        wc.lpszClassName = kHostClassName;
        RegisterClassExW(&wc);

        impl->inst = inst;
        impl->ownerThread = owner;
        impl->selfWeak = impl;
        if (!impl->ensureHostWindow())
            return false;
        impl->renderer.initialize();
        impl->darkTheme = impl->resolveDarkTheme();
        impl->updateTargetColor(false);
        return true;
    });
}

void TaskbarHost::applySettings(const AppSettings& settings) {
    if (!thread_ || !impl_)
        return;
    thread_->post([impl = impl_, settings] {
        const bool fontChanged = impl->settings.fontFamily != settings.fontFamily ||
                                 impl->settings.fontSize != settings.fontSize ||
                                 impl->settings.fontBold != settings.fontBold;
        impl->settings = settings;
        impl->darkTheme = impl->resolveDarkTheme();
        impl->updateTargetColor(true);
        if (fontChanged)
            impl->rebuildTextFormats();
        if (!settings.enabled || !impl->frame.sessionAlive) {
            impl->enterStandbyHidden();
            return;
        }
        if (impl->ensureTaskbarAttached()) {
            impl->probe.start();
            SetTimer(impl->hwnd, kTimerProbePoll, impl->probeReady ? 3000 : 200, nullptr);
            impl->updatePauseCollapseState();
            impl->updatePlacement(true);
            impl->renderFrame();
        } else {
            impl->scheduleReattachRetry();
        }
    });
}

void TaskbarHost::applyFrame(TaskbarFrame frame) {
    if (!thread_ || !impl_)
        return;
    thread_->post([impl = impl_, frame = std::move(frame)]() mutable {
        const bool wasAlive = impl->frame.sessionAlive;
        const bool trackChanged = impl->frame.title != frame.title ||
                                  impl->frame.artist != frame.artist ||
                                  impl->frame.player != frame.player;
        impl->frame = std::move(frame);
        impl->buildDisplayLines();
        impl->updateTargetColor(wasAlive);

        if (!impl->settings.enabled || !impl->frame.sessionAlive) {
            impl->enterStandbyHidden();
            return;
        }
        if (trackChanged) {
            impl->currentLine = -1;
            impl->lineTransRunning = false;
            impl->karaoke.reset();
            impl->textScroll.resetLyric();
        }
        if (impl->ensureTaskbarAttached()) {
            impl->probe.start();
            SetTimer(impl->hwnd, kTimerProbePoll, impl->probeReady ? 3000 : 200, nullptr);
            impl->pollProbeResult();
            impl->updatePauseCollapseState();
            if (!impl->displayed && impl->probeReady)
                impl->updatePlacement(false);
            impl->renderFrame();
        } else {
            impl->scheduleReattachRetry();
        }
    });
}

void TaskbarHost::applyPlaybackPatch(const TaskbarPlaybackPatch& patch) {
    if (!thread_ || !impl_)
        return;
    thread_->post([impl = impl_, patch] {
        if (!impl->frame.sessionAlive)
            return;
        const bool statusChanged = impl->frame.status != patch.status;
        impl->frame.status = patch.status;
        impl->frame.durationMs = patch.durationMs;
        impl->frame.positionMs = patch.positionMs;
        impl->frame.sampledAtMs = patch.sampledAtMs;
        if (impl->settings.enabled && !impl->displaySuspended &&
            (!impl->hwnd || !IsWindow(impl->hwnd) || !impl->attachment.embedded())) {
            impl->recoverAfterTaskbarRestart(false);
            return;
        }
        if (statusChanged) {
            impl->updatePauseCollapseState();
            impl->renderFrame();
        } else if (impl->frame.status == PlaybackStatus::Playing && !impl->schedulerRunning) {
            impl->startScheduler();
        }
    });
}

void TaskbarHost::setSpectrumReader(std::function<std::array<float, kSpectrumBands>()> reader) {
    if (!thread_ || !impl_)
        return;
    thread_->post([impl = impl_, reader = std::move(reader)]() mutable {
        impl->spectrumReader = std::move(reader);
    });
}

void TaskbarHost::setCoverClickCallback(std::function<void()> cb) {
    if (!thread_ || !impl_ || !callbacks_)
        return;
    auto wrapped = callbacks_->callback(std::move(cb));
    thread_->post([impl = impl_, wrapped = std::move(wrapped)]() mutable {
        impl->onCoverClick = std::move(wrapped);
    });
}

void TaskbarHost::setContextMenuCallback(std::function<void(POINT)> cb) {
    if (!thread_ || !impl_ || !callbacks_)
        return;
    auto wrapped = callbacks_->callback(std::move(cb));
    thread_->post([impl = impl_, wrapped = std::move(wrapped)]() mutable {
        impl->onContextMenu = std::move(wrapped);
    });
}

void TaskbarHost::setAnchorChangedCallback(std::function<void(TaskbarAnchorSpec)> cb) {
    if (!thread_ || !impl_ || !callbacks_)
        return;
    auto wrapped = callbacks_->callback(std::move(cb));
    thread_->post([impl = impl_, wrapped = std::move(wrapped)]() mutable {
        impl->onAnchorChanged = std::move(wrapped);
    });
}

void TaskbarHost::onTaskbarCreated() {
    if (!thread_ || !impl_)
        return;
    thread_->post([impl = impl_] { impl->recoverAfterTaskbarRestart(true); });
}

void TaskbarHost::onMonitorRectChanged() {
    if (!thread_ || !impl_)
        return;
    thread_->post([impl = impl_] {
        RECT liveMonitorRect{};
        if (zeno::shared::TaskbarLayoutCoordinator::Instance().GetMonitorRect(liveMonitorRect))
            impl->rcTrafficMonitor = liveMonitorRect;
        else
            impl->rcTrafficMonitor = {};
        if (impl->settings.enabled && impl->frame.sessionAlive && !impl->displaySuspended && impl->probeReady) {
            impl->updatePlacement(false);
            if (impl->displayed)
                impl->renderFrame();
        }
    });
}

void TaskbarHost::refreshTheme() {
    if (!thread_ || !impl_)
        return;
    thread_->post([impl = impl_] {
        impl->darkTheme = impl->resolveDarkTheme();
        impl->updateTargetColor(true);
        if (impl->displayed)
            impl->renderFrame();
    });
}

void TaskbarHost::setDisplaySuspended(bool suspended) {
    if (!thread_ || !impl_)
        return;
    thread_->post([impl = impl_, suspended] {
        if (impl->displaySuspended == suspended)
            return;
        impl->displaySuspended = suspended;
        if (suspended) {
            impl->stopScheduler();
            impl->probe.stop();
        } else if (impl->settings.enabled && impl->frame.sessionAlive) {
            if (impl->ensureTaskbarAttached()) {
                impl->probe.start();
                SetTimer(impl->hwnd, kTimerProbePoll, impl->probeReady ? 3000 : 200, nullptr);
                impl->renderFrame();
            } else {
                impl->scheduleReattachRetry();
            }
        }
    });
}

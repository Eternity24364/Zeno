#include "d2d_renderer.hpp"
#include "shared/shared_graphics.hpp"

#include <algorithm>
#include <array>
#include <cmath>

#include "config.hpp"
#include "format.hpp"

#pragma comment(lib, "dwrite.lib")
#pragma comment(lib, "gdi32.lib")

namespace tm_lite
{
    namespace
    {
        // Precomputed gamma LUT (gamma ~1.7) so white antialiased glyphs on dark transparent taskbars
        // have the same crisp perceived stroke weight as native Windows D2D/DirectWrite taskbar text.
        const std::array<uint8_t, 256>& GetDarkThemeAlphaLut() noexcept
        {
            static const std::array<uint8_t, 256> lut = []() {
                std::array<uint8_t, 256> table{};
                table[0] = 0;
                for (int i = 1; i < 256; ++i)
                {
                    double norm = static_cast<double>(i) / 255.0;
                    double boosted = std::pow(norm, 1.0 / 1.7);
                    int v = static_cast<int>(std::round(boosted * 255.0));
                    table[static_cast<size_t>(i)] = static_cast<uint8_t>(std::clamp(v, 1, 255));
                }
                return table;
            }();
            return lut;
        }

        // Stack-allocated IDWriteTextRenderer that rasterizes glyph runs into a 32-bit premultiplied BGRA DIB.
        class AlphaDibTextRenderer final : public IDWriteTextRenderer
        {
        public:
            AlphaDibTextRenderer(
                IDWriteFactory* factory,
                uint32_t* pixels,
                int width,
                int height,
                RECT clipRect,
                bool lightTheme,
                std::vector<BYTE>& scratch) noexcept
                : m_factory(factory)
                , m_pixels(pixels)
                , m_width(width)
                , m_height(height)
                , m_clip(clipRect)
                , m_lightTheme(lightTheme)
                , m_scratch(scratch)
            {
            }

            HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppvObject) override
            {
                if (!ppvObject)
                    return E_POINTER;
                if (riid == __uuidof(IUnknown) || riid == __uuidof(IDWritePixelSnapping) || riid == __uuidof(IDWriteTextRenderer))
                {
                    *ppvObject = static_cast<IDWriteTextRenderer*>(this);
                    return S_OK;
                }
                *ppvObject = nullptr;
                return E_NOINTERFACE;
            }

            ULONG STDMETHODCALLTYPE AddRef() override { return 1; }
            ULONG STDMETHODCALLTYPE Release() override { return 1; }

            HRESULT STDMETHODCALLTYPE IsPixelSnappingDisabled(void*, BOOL* isDisabled) override
            {
                *isDisabled = FALSE;
                return S_OK;
            }

            HRESULT STDMETHODCALLTYPE GetCurrentTransform(void*, DWRITE_MATRIX* transform) override
            {
                *transform = { 1.0f, 0.0f, 0.0f, 1.0f, 0.0f, 0.0f };
                return S_OK;
            }

            HRESULT STDMETHODCALLTYPE GetPixelsPerDip(void*, FLOAT* pixelsPerDip) override
            {
                *pixelsPerDip = 1.0f;
                return S_OK;
            }

            HRESULT STDMETHODCALLTYPE DrawGlyphRun(
                void*,
                FLOAT baselineOriginX,
                FLOAT baselineOriginY,
                DWRITE_MEASURING_MODE measuringMode,
                DWRITE_GLYPH_RUN const* glyphRun,
                DWRITE_GLYPH_RUN_DESCRIPTION const*,
                IUnknown*) override
            {
                if (!glyphRun || glyphRun->glyphCount == 0)
                    return S_OK;

                Microsoft::WRL::ComPtr<IDWriteGlyphRunAnalysis> analysis;
                HRESULT hr = m_factory->CreateGlyphRunAnalysis(
                    glyphRun,
                    1.0f,
                    nullptr,
                    DWRITE_RENDERING_MODE_CLEARTYPE_GDI_NATURAL,
                    measuringMode,
                    baselineOriginX,
                    baselineOriginY,
                    analysis.GetAddressOf());
                if (FAILED(hr) || !analysis)
                    return S_OK;

                RECT bounds{};
                hr = analysis->GetAlphaTextureBounds(DWRITE_TEXTURE_CLEARTYPE_3x1, &bounds);
                if (FAILED(hr))
                    return S_OK;

                const int bw = bounds.right - bounds.left;
                const int bh = bounds.bottom - bounds.top;
                if (bw <= 0 || bh <= 0)
                    return S_OK;

                const size_t needed = static_cast<size_t>(bw) * static_cast<size_t>(bh) * 3u;
                if (m_scratch.size() < needed)
                    m_scratch.resize(needed);

                hr = analysis->CreateAlphaTexture(
                    DWRITE_TEXTURE_CLEARTYPE_3x1,
                    &bounds,
                    m_scratch.data(),
                    static_cast<UINT32>(needed));
                if (FAILED(hr))
                    return S_OK;

                const int clipLeft = std::max<int>(0, m_clip.left);
                const int clipTop = std::max<int>(0, m_clip.top);
                const int clipRight = std::min<int>(m_width, m_clip.right);
                const int clipBottom = std::min<int>(m_height, m_clip.bottom);

                const int yStart = std::max<int>(bounds.top, clipTop);
                const int yEnd = std::min<int>(bounds.bottom, clipBottom);
                const int xStart = std::max<int>(bounds.left, clipLeft);
                const int xEnd = std::min<int>(bounds.right, clipRight);
                if (xStart >= xEnd || yStart >= yEnd)
                    return S_OK;

                const auto& darkLut = GetDarkThemeAlphaLut();

                for (int y = yStart; y < yEnd; ++y)
                {
                    const int srcRow = y - bounds.top;
                    uint32_t* dstRow = m_pixels + static_cast<size_t>(y) * static_cast<size_t>(m_width);

                    for (int x = xStart; x < xEnd; ++x)
                    {
                        const int srcCol = x - bounds.left;
                        const BYTE* rgb = &m_scratch[(static_cast<size_t>(srcRow) * static_cast<size_t>(bw) + static_cast<size_t>(srcCol)) * 3u];
                        uint32_t cov = (static_cast<uint32_t>(rgb[0]) + rgb[1] + rgb[2] + 1u) / 3u;
                        if (cov == 0)
                            continue;

                        const uint32_t srcA = m_lightTheme ? cov : darkLut[cov];
                        const uint32_t dstPx = dstRow[x];
                        const uint32_t dstA = (dstPx >> 24) & 0xFFu;
                        const uint32_t invA = 255u - srcA;

                        // Porter-Duff SRC_OVER in premultiplied BGRA
                        uint32_t outA = srcA + (dstA * invA) / 255u;
                        if (outA < 1u) outA = 1u;
                        if (outA > 255u) outA = 255u;

                        if (m_lightTheme)
                        {
                            // Foreground black (premultiplied 0,0,0)
                            const uint32_t dstC = ((dstPx & 0xFFu) * invA) / 255u;
                            dstRow[x] = (outA << 24) | (dstC << 16) | (dstC << 8) | dstC;
                        }
                        else
                        {
                            // Foreground white (premultiplied srcA, srcA, srcA)
                            uint32_t outC = srcA + ((dstPx & 0xFFu) * invA) / 255u;
                            if (outC > outA) outC = outA;
                            dstRow[x] = (outA << 24) | (outC << 16) | (outC << 8) | outC;
                        }
                    }
                }
                return S_OK;
            }

            HRESULT STDMETHODCALLTYPE DrawUnderline(void*, FLOAT, FLOAT, DWRITE_UNDERLINE const*, IUnknown*) override { return S_OK; }
            HRESULT STDMETHODCALLTYPE DrawStrikethrough(void*, FLOAT, FLOAT, DWRITE_STRIKETHROUGH const*, IUnknown*) override { return S_OK; }
            HRESULT STDMETHODCALLTYPE DrawInlineObject(void*, FLOAT, FLOAT, IDWriteInlineObject*, BOOL, BOOL, IUnknown*) override { return S_OK; }

        private:
            IDWriteFactory* m_factory;
            uint32_t* m_pixels;
            int m_width;
            int m_height;
            RECT m_clip;
            bool m_lightTheme;
            std::vector<BYTE>& m_scratch;
        };
    }

    D2DTaskbarRenderer::~D2DTaskbarRenderer()
    {
        Shutdown();
    }

    bool D2DTaskbarRenderer::Initialize(HWND hwnd, UINT dpi)
    {
        m_hwnd = hwnd;
        m_dpi = (dpi > 0) ? dpi : 96;

        if (!m_dwriteFactory)
        {
            if (IDWriteFactory* shared = zeno::shared::GetSharedDWriteFactory())
            {
                shared->AddRef();
                m_dwriteFactory.Attach(shared);
            }
            else
            {
                return false;
            }
        }

        if (!RecreateTextFormats(m_dpi))
            return false;

        UpdateDpiAndMeasure(m_dpi);
        return RecreateDib(m_layout.window_width, m_layout.window_height);
    }

    void D2DTaskbarRenderer::Shutdown()
    {
        ReleaseDib();
        m_glyphAlphaScratch.clear();
        m_glyphAlphaScratch.shrink_to_fit();
        m_textFormatLeft.Reset();
        m_textFormatRight.Reset();
        m_dwriteFactory.Reset();
        m_hwnd = nullptr;
    }

    bool D2DTaskbarRenderer::RecreateTextFormats(UINT dpi)
    {
        if (!m_dwriteFactory)
            return false;

        const float fontSizePx = FixedConfig::kFontSizePt * static_cast<float>(dpi) / 72.0f;

        auto makeFormat = [&](DWRITE_TEXT_ALIGNMENT align, Microsoft::WRL::ComPtr<IDWriteTextFormat>& out) -> bool
        {
            out.Reset();
            HRESULT hr = m_dwriteFactory->CreateTextFormat(
                FixedConfig::kFontFamily,
                nullptr,
                DWRITE_FONT_WEIGHT_BOLD,
                DWRITE_FONT_STYLE_NORMAL,
                DWRITE_FONT_STRETCH_NORMAL,
                fontSizePx,
                L"zh-CN",
                out.GetAddressOf());
            if (FAILED(hr))
                return false;

            out->SetTextAlignment(align);
            out->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
            out->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
            return true;
        };

        return makeFormat(DWRITE_TEXT_ALIGNMENT_LEADING, m_textFormatLeft) &&
               makeFormat(DWRITE_TEXT_ALIGNMENT_TRAILING, m_textFormatRight);
    }

    float D2DTaskbarRenderer::MeasureTextWidth(const wchar_t* text) const
    {
        if (!m_dwriteFactory || !m_textFormatLeft || !text)
            return 0.0f;

        const UINT32 len = static_cast<UINT32>(wcslen(text));
        Microsoft::WRL::ComPtr<IDWriteTextLayout> layout;
        HRESULT hr = m_dwriteFactory->CreateTextLayout(
            text,
            len,
            m_textFormatLeft.Get(),
            1000.0f,
            100.0f,
            layout.GetAddressOf());
        if (FAILED(hr))
            return 0.0f;

        DWRITE_TEXT_METRICS metrics{};
        if (FAILED(layout->GetMetrics(&metrics)))
            return 0.0f;

        return std::ceil(metrics.widthIncludingTrailingWhitespace);
    }

    TaskbarLayoutMetrics D2DTaskbarRenderer::UpdateDpiAndMeasure(UINT dpi)
    {
        if (dpi == 0)
            dpi = 96;
        m_dpi = dpi;
        RecreateTextFormats(m_dpi);

        const std::wstring speedSample = std::wstring(FixedConfig::kNetSpeedDigits, L'8') + L".M/s ";
        const wchar_t* usageSample = L"100 %";

        const int upLabelW = static_cast<int>(MeasureTextWidth(FixedConfig::kLabelUp));
        const int downLabelW = static_cast<int>(MeasureTextWidth(FixedConfig::kLabelDown));
        const int speedValW = static_cast<int>(MeasureTextWidth(speedSample.c_str()));

        const int cpuLabelW = static_cast<int>(MeasureTextWidth(FixedConfig::kLabelCpu));
        const int ramLabelW = static_cast<int>(MeasureTextWidth(FixedConfig::kLabelRam));
        const int usageValW = static_cast<int>(MeasureTextWidth(usageSample));

        const int itemSpace = ScaleDpi(FixedConfig::kItemSpace, m_dpi);
        const int vMargin = ScaleDpi(FixedConfig::kVerticalMargin, m_dpi);

        TaskbarLayoutMetrics m{};
        m.window_height = ScaleDpi(FixedConfig::kWidgetHeight, m_dpi);
        m.row_h = m.window_height / 2;
        m.row1_y = -vMargin / 2;
        m.row2_y = m.row1_y + m.row_h + vMargin;

        m.col1_label_w = std::max(upLabelW, downLabelW);
        m.col1_w = m.col1_label_w + speedValW;

        m.col2_label_w = std::max(cpuLabelW, ramLabelW);
        m.col2_w = m.col2_label_w + usageValW;

        m.col1_x = itemSpace;
        m.col2_x = m.col1_x + m.col1_w + itemSpace;
        m.window_width = m.col2_x + m.col2_w + itemSpace;

        m_layout = m;
        return m_layout;
    }

    void D2DTaskbarRenderer::ReleaseDib()
    {
        if (m_memDC)
        {
            if (m_oldBitmap)
            {
                SelectObject(m_memDC, m_oldBitmap);
                m_oldBitmap = nullptr;
            }
            DeleteDC(m_memDC);
            m_memDC = nullptr;
        }
        if (m_dib)
        {
            DeleteObject(m_dib);
            m_dib = nullptr;
        }
        m_dibPixels = nullptr;
        m_width = 0;
        m_height = 0;
    }

    bool D2DTaskbarRenderer::RecreateDib(int width, int height)
    {
        if (width <= 0 || height <= 0)
            return false;
        if (width == m_width && height == m_height && m_memDC && m_dib && m_dibPixels)
            return true;

        ReleaseDib();

        m_memDC = CreateCompatibleDC(nullptr);
        if (!m_memDC)
            return false;

        BITMAPINFO bmi{};
        bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
        bmi.bmiHeader.biWidth = width;
        bmi.bmiHeader.biHeight = -height; // top-down DIB
        bmi.bmiHeader.biPlanes = 1;
        bmi.bmiHeader.biBitCount = 32;
        bmi.bmiHeader.biCompression = BI_RGB;

        void* bits = nullptr;
        m_dib = CreateDIBSection(m_memDC, &bmi, DIB_RGB_COLORS, &bits, nullptr, 0);
        if (!m_dib || !bits)
        {
            ReleaseDib();
            return false;
        }

        m_oldBitmap = SelectObject(m_memDC, m_dib);
        m_dibPixels = static_cast<uint32_t*>(bits);
        m_width = width;
        m_height = height;
        return true;
    }

    bool D2DTaskbarRenderer::Resize(int width, int height)
    {
        return RecreateDib(width, height);
    }

    void D2DTaskbarRenderer::DrawTextToDib(
        const wchar_t* text,
        UINT32 length,
        IDWriteTextFormat* format,
        float x,
        float y,
        float w,
        float h,
        bool lightTheme)
    {
        if (!m_dwriteFactory || !format || !text || length == 0 || !m_dibPixels)
            return;

        Microsoft::WRL::ComPtr<IDWriteTextLayout> layout;
        HRESULT hr = m_dwriteFactory->CreateTextLayout(
            text,
            length,
            format,
            w,
            h,
            layout.GetAddressOf());
        if (FAILED(hr) || !layout)
            return;

        RECT clipRect{
            static_cast<LONG>(std::floor(x)),
            static_cast<LONG>(std::floor(y)),
            static_cast<LONG>(std::ceil(x + w)),
            static_cast<LONG>(std::ceil(y + h))
        };

        AlphaDibTextRenderer renderer(
            m_dwriteFactory.Get(),
            m_dibPixels,
            m_width,
            m_height,
            clipRect,
            lightTheme,
            m_glyphAlphaScratch);

        layout->Draw(nullptr, &renderer, x, y);
    }

    bool D2DTaskbarRenderer::Render(const MonitorSnapshot& snap, bool lightTheme)
    {
        if (!m_hwnd || m_layout.window_width <= 0 || m_layout.window_height <= 0)
            return false;

        if (!RecreateDib(m_layout.window_width, m_layout.window_height))
            return false;

        // Fill with alpha = 1/255 (B=0, G=0, R=0, A=1):
        // Visually 100% transparent over TranslucentTB, yet solid for mouse hover/double-click/right-click.
        const size_t totalPixels = static_cast<size_t>(m_width) * static_cast<size_t>(m_height);
        std::fill_n(m_dibPixels, totalPixels, 0x01000000u);

        const std::wstring upText = FormatNetSpeedShort(snap.up_speed);
        const std::wstring downText = FormatNetSpeedShort(snap.down_speed);
        const std::wstring cpuText = FormatPercent(snap.cpu_usage);
        const std::wstring ramText = FormatPercent(snap.memory_usage);

        auto drawCell = [&](const wchar_t* label, const std::wstring& value, int x, int y, int labelW, int totalW, int h)
        {
            DrawTextToDib(
                label, static_cast<UINT32>(wcslen(label)),
                m_textFormatLeft.Get(),
                static_cast<float>(x), static_cast<float>(y),
                static_cast<float>(labelW), static_cast<float>(h),
                lightTheme);

            DrawTextToDib(
                value.c_str(), static_cast<UINT32>(value.size()),
                m_textFormatRight.Get(),
                static_cast<float>(x + labelW), static_cast<float>(y),
                static_cast<float>(totalW - labelW), static_cast<float>(h),
                lightTheme);
        };

        drawCell(FixedConfig::kLabelUp, upText, m_layout.col1_x, m_layout.row1_y, m_layout.col1_label_w, m_layout.col1_w, m_layout.row_h);
        drawCell(FixedConfig::kLabelDown, downText, m_layout.col1_x, m_layout.row2_y, m_layout.col1_label_w, m_layout.col1_w, m_layout.row_h);
        drawCell(FixedConfig::kLabelCpu, cpuText, m_layout.col2_x, m_layout.row1_y, m_layout.col2_label_w, m_layout.col2_w, m_layout.row_h);
        drawCell(FixedConfig::kLabelRam, ramText, m_layout.col2_x, m_layout.row2_y, m_layout.col2_label_w, m_layout.col2_w, m_layout.row_h);

        SIZE wndSize{ m_width, m_height };
        POINT ptSrc{ 0, 0 };
        BLENDFUNCTION blend{};
        blend.BlendOp = AC_SRC_OVER;
        blend.BlendFlags = 0;
        blend.SourceConstantAlpha = 255;
        blend.AlphaFormat = AC_SRC_ALPHA;

        UPDATELAYEREDWINDOWINFO ulwi{};
        ulwi.cbSize = sizeof(ulwi);
        ulwi.hdcDst = nullptr;
        ulwi.pptDst = nullptr; // keep current child window position
        ulwi.psize = &wndSize;
        ulwi.hdcSrc = m_memDC;
        ulwi.pptSrc = &ptSrc;
        ulwi.pblend = &blend;
        ulwi.dwFlags = ULW_ALPHA;

        return UpdateLayeredWindowIndirect(m_hwnd, &ulwi) != FALSE;
    }
}

#pragma once

#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif

#include <Windows.h>
#include <dwrite.h>
#include <wrl/client.h>

#include <cstdint>
#include <string>
#include <vector>

#include "monitor_engine.hpp"

namespace tm_lite
{
    struct TaskbarLayoutMetrics
    {
        int window_width{};
        int window_height{};

        int col1_x{};
        int col1_label_w{};
        int col1_w{};

        int col2_x{};
        int col2_label_w{};
        int col2_w{};

        int row1_y{};
        int row2_y{};
        int row_h{};
    };

    // Ultra-low-memory pure DirectWrite software alpha renderer + UpdateLayeredWindowIndirect.
    // Zero D3D11 / D2D1 / DXGI / DirectComposition / GPU driver DLLs loaded (~35 MB RAM saved!),
    // while delivering crisp 256-level antialiased premultiplied-alpha text over transparent/acrylic taskbars.
    class D2DTaskbarRenderer
    {
    public:
        D2DTaskbarRenderer() = default;
        ~D2DTaskbarRenderer();

        D2DTaskbarRenderer(const D2DTaskbarRenderer&) = delete;
        D2DTaskbarRenderer& operator=(const D2DTaskbarRenderer&) = delete;

        bool Initialize(HWND hwnd, UINT dpi);
        void Shutdown();

        // Updates DPI, recreates DirectWrite text format, and recomputes exact pixel layout.
        TaskbarLayoutMetrics UpdateDpiAndMeasure(UINT dpi);

        // Resizes 32-bit premultiplied BGRA DIB surface.
        bool Resize(int width, int height);

        // Renders current snapshot with dark/light theme text color via UpdateLayeredWindowIndirect.
        bool Render(const MonitorSnapshot& snap, bool lightTheme);

        const TaskbarLayoutMetrics& GetLayout() const noexcept { return m_layout; }

    private:
        bool RecreateTextFormats(UINT dpi);
        bool RecreateDib(int width, int height);
        void ReleaseDib();
        float MeasureTextWidth(const wchar_t* text) const;
        void DrawTextToDib(
            const wchar_t* text,
            UINT32 length,
            IDWriteTextFormat* format,
            float x,
            float y,
            float w,
            float h,
            bool lightTheme);

        HWND m_hwnd{ nullptr };
        UINT m_dpi{ 96 };
        int m_width{ 0 };
        int m_height{ 0 };
        TaskbarLayoutMetrics m_layout{};

        Microsoft::WRL::ComPtr<IDWriteFactory> m_dwriteFactory;
        Microsoft::WRL::ComPtr<IDWriteTextFormat> m_textFormatLeft;
        Microsoft::WRL::ComPtr<IDWriteTextFormat> m_textFormatRight;

        HDC m_memDC{ nullptr };
        HBITMAP m_dib{ nullptr };
        HGDIOBJ m_oldBitmap{ nullptr };
        uint32_t* m_dibPixels{ nullptr };
        std::vector<BYTE> m_glyphAlphaScratch;
    };
}

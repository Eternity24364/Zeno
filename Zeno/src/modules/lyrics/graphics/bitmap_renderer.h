#pragma once

#include <windows.h>
#include <d2d1.h>
#include <dwrite.h>
#include <cstdint>

// 极致低内存纯 CPU Direct2D + DIBSection + UpdateLayeredWindow 渲染器：
// 不加载 d3d11/dxgi/dcomp 及显卡驱动，单帧离屏缓冲仅几十 KB。
class BitmapRenderer {
public:
    BitmapRenderer() = default;
    ~BitmapRenderer();

    BitmapRenderer(const BitmapRenderer&) = delete;
    BitmapRenderer& operator=(const BitmapRenderer&) = delete;

    bool initialize();
    void setDpi(UINT dpi, HMONITOR monitor = nullptr);
    bool bind(int width, int height);
    bool present(HWND hwnd, BYTE alpha = 255);

    ID2D1RenderTarget* renderTarget() const { return rt_; }
    ID2D1Factory* d2d() const { return d2d_; }
    IDWriteFactory* dwrite() const { return dwrite_; }
    uint64_t targetGeneration() const { return targetGen_; }

    void releaseSurface();
    void releaseAll();

private:
    bool ensureRenderTarget();

    ID2D1Factory* d2d_ = nullptr;
    IDWriteFactory* dwrite_ = nullptr;
    ID2D1DCRenderTarget* rt_ = nullptr;
    HDC memdc_ = nullptr;
    HBITMAP dib_ = nullptr;
    HGDIOBJ oldBmp_ = nullptr;
    int width_ = 0;
    int height_ = 0;
    UINT dpi_ = 96;
    HMONITOR textMonitor_ = nullptr;
    bool bound_ = false;
    uint64_t targetGen_ = 0;
};

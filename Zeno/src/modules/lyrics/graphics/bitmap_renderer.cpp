#include "graphics/bitmap_renderer.h"
#include "graphics/text_rendering.h"
#include "shared/shared_graphics.hpp"

BitmapRenderer::~BitmapRenderer() { releaseAll(); }

bool BitmapRenderer::initialize() {
    dwrite_ = zeno::shared::GetSharedDWriteFactory();
    return dwrite_ != nullptr;
}

void BitmapRenderer::setDpi(UINT dpi, HMONITOR monitor) {
    dpi_ = dpi >= 96 ? dpi : 96;
    if (rt_)
        rt_->SetDpi(static_cast<float>(dpi_), static_cast<float>(dpi_));
    if (monitor && monitor != textMonitor_) {
        textMonitor_ = monitor;
        if (rt_ && dwrite_)
            graphics::configureTextRendering(rt_, dwrite_, monitor);
    }
}

bool BitmapRenderer::ensureRenderTarget() {
    if (rt_)
        return true;
    if (!dwrite_ && !initialize())
        return false;
    if (!d2d_) {
        static ID2D1Factory* sharedD2d = []() -> ID2D1Factory* {
            D2D1_FACTORY_OPTIONS opts{};
            ID2D1Factory* f = nullptr;
            if (FAILED(D2D1CreateFactory(D2D1_FACTORY_TYPE_MULTI_THREADED, __uuidof(ID2D1Factory),
                                         &opts, reinterpret_cast<void**>(&f))))
                return nullptr;
            return f;
        }();
        d2d_ = sharedD2d;
        if (!d2d_)
            return false;
    }
    const auto props = D2D1::RenderTargetProperties(
        D2D1_RENDER_TARGET_TYPE_SOFTWARE,
        D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED));
    if (FAILED(d2d_->CreateDCRenderTarget(&props, &rt_)) || !rt_) {
        rt_ = nullptr;
        return false;
    }
    ++targetGen_;
    rt_->SetDpi(static_cast<float>(dpi_), static_cast<float>(dpi_));
    rt_->SetTextAntialiasMode(D2D1_TEXT_ANTIALIAS_MODE_GRAYSCALE);
    if (textMonitor_ && dwrite_)
        graphics::configureTextRendering(rt_, dwrite_, textMonitor_);
    bound_ = false;
    return true;
}

bool BitmapRenderer::bind(int width, int height) {
    if (width <= 0 || height <= 0)
        return false;
    if (!ensureRenderTarget())
        return false;

    if (width == width_ && height == height_ && memdc_) {
        if (!bound_) {
            RECT rc{0, 0, width, height};
            if (FAILED(rt_->BindDC(memdc_, &rc))) {
                releaseAll();
                return false;
            }
            bound_ = true;
        }
        return true;
    }

    releaseSurface();

    HDC screen = GetDC(nullptr);
    memdc_ = CreateCompatibleDC(screen);
    BITMAPINFO bmi{};
    bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bmi.bmiHeader.biWidth = width;
    bmi.bmiHeader.biHeight = -height;
    bmi.bmiHeader.biPlanes = 1;
    bmi.bmiHeader.biBitCount = 32;
    bmi.bmiHeader.biCompression = BI_RGB;
    dib_ = CreateDIBSection(screen, &bmi, DIB_RGB_COLORS, nullptr, nullptr, 0);
    ReleaseDC(nullptr, screen);
    if (!memdc_ || !dib_) {
        releaseSurface();
        return false;
    }
    oldBmp_ = SelectObject(memdc_, dib_);
    width_ = width;
    height_ = height;

    RECT rc{0, 0, width, height};
    if (FAILED(rt_->BindDC(memdc_, &rc))) {
        releaseAll();
        return false;
    }
    bound_ = true;
    return true;
}

bool BitmapRenderer::present(HWND hwnd, BYTE alpha) {
    if (!hwnd || !memdc_ || width_ <= 0 || height_ <= 0)
        return false;
    POINT ptSrc{0, 0};
    SIZE sz{width_, height_};
    BLENDFUNCTION blend{AC_SRC_OVER, 0, alpha, AC_SRC_ALPHA};
    return UpdateLayeredWindow(hwnd, nullptr, nullptr, &sz, memdc_, &ptSrc, 0, &blend, ULW_ALPHA) !=
           FALSE;
}

void BitmapRenderer::releaseSurface() {
    bound_ = false;
    if (memdc_) {
        if (oldBmp_)
            SelectObject(memdc_, oldBmp_);
        if (dib_)
            DeleteObject(dib_);
        DeleteDC(memdc_);
        memdc_ = nullptr;
        dib_ = nullptr;
        oldBmp_ = nullptr;
    }
    width_ = 0;
    height_ = 0;
}

void BitmapRenderer::releaseAll() {
    releaseSurface();
    if (rt_) {
        rt_->Release();
        rt_ = nullptr;
    }
}

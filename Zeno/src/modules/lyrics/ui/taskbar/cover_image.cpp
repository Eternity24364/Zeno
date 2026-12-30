#include "ui/taskbar/cover_image.h"

#include <spdlog/spdlog.h>
#include <wincodec.h>
#include <wrl/client.h>
#include <algorithm>
#include <cstdio>
#include <vector>

namespace {

void logDecodeFailure(const char* stage, HRESULT hr, const std::vector<uint8_t>* bytes) {
    char magic[32] = "(empty)";
    size_t sz = 0;
    if (bytes && !bytes->empty()) {
        sz = bytes->size();
        const size_t n = std::min<size_t>(bytes->size(), 8);
        size_t pos = 0;
        for (size_t i = 0; i < n && pos + 3 < sizeof(magic); ++i) {
            pos += static_cast<size_t>(std::snprintf(magic + pos, sizeof(magic) - pos,
                                                     i == 0 ? "%02X" : " %02X", (*bytes)[i]));
        }
    }
    spdlog::warn("[Lyrics][Cover] CoverImage::decode failed (stage={}, hr=0x{:08X}, size={}, magic={})",
                 stage, static_cast<unsigned int>(hr), sz, magic);
}

} // namespace

void CoverImage::decode(ID2D1RenderTarget* rt, const std::vector<uint8_t>* bytes, UINT dpi,
                        UINT targetPx) {
    bitmap_.Reset();
    if (!rt || !bytes || bytes->empty() || targetPx == 0)
        return;

    HRESULT hr = S_OK;
    Microsoft::WRL::ComPtr<IWICImagingFactory> wic;
    hr = CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER,
                          IID_PPV_ARGS(wic.GetAddressOf()));
    if (FAILED(hr) || !wic) {
        logDecodeFailure("wic-factory", hr, bytes);
        return;
    }

    Microsoft::WRL::ComPtr<IWICStream> stream;
    hr = wic->CreateStream(stream.GetAddressOf());
    if (FAILED(hr) || !stream) {
        logDecodeFailure("wic-stream", hr, bytes);
        return;
    }
    hr = stream->InitializeFromMemory(const_cast<BYTE*>(bytes->data()),
                                      static_cast<DWORD>(bytes->size()));
    if (FAILED(hr)) {
        logDecodeFailure("wic-stream-init", hr, bytes);
        return;
    }

    Microsoft::WRL::ComPtr<IWICBitmapDecoder> decoder;
    hr = wic->CreateDecoderFromStream(stream.Get(), nullptr, WICDecodeMetadataCacheOnDemand,
                                      decoder.GetAddressOf());
    if (FAILED(hr) || !decoder) {
        logDecodeFailure("wic-decoder", hr, bytes);
        return;
    }

    Microsoft::WRL::ComPtr<IWICBitmapFrameDecode> frame;
    hr = decoder->GetFrame(0, frame.GetAddressOf());
    if (FAILED(hr) || !frame) {
        logDecodeFailure("wic-frame", hr, bytes);
        return;
    }

    UINT w = 0, h = 0;
    hr = frame->GetSize(&w, &h);
    if (FAILED(hr) || w == 0 || h == 0) {
        logDecodeFailure("wic-size", hr, bytes);
        return;
    }

    Microsoft::WRL::ComPtr<IWICBitmapSource> source = frame;
    if (w > targetPx || h > targetPx) {
        Microsoft::WRL::ComPtr<IWICBitmapScaler> scaler;
        if (SUCCEEDED(wic->CreateBitmapScaler(scaler.GetAddressOf())) && scaler &&
            SUCCEEDED(scaler->Initialize(frame.Get(), targetPx, targetPx,
                                         WICBitmapInterpolationModeFant))) {
            source = scaler;
            w = targetPx;
            h = targetPx;
        }
    }

    Microsoft::WRL::ComPtr<IWICFormatConverter> converter;
    hr = wic->CreateFormatConverter(converter.GetAddressOf());
    if (FAILED(hr) || !converter) {
        logDecodeFailure("wic-converter", hr, bytes);
        return;
    }
    hr = converter->Initialize(source.Get(), GUID_WICPixelFormat32bppPBGRA,
                               WICBitmapDitherTypeNone, nullptr, 0.0,
                               WICBitmapPaletteTypeCustom);
    if (FAILED(hr)) {
        logDecodeFailure("wic-convert-init", hr, bytes);
        return;
    }

    const UINT stride = w * 4;
    std::vector<BYTE> pixels(static_cast<size_t>(stride) * h);
    hr = converter->CopyPixels(nullptr, stride, static_cast<UINT>(pixels.size()), pixels.data());
    if (FAILED(hr)) {
        logDecodeFailure("wic-copy-pixels", hr, bytes);
        return;
    }

    const D2D1_BITMAP_PROPERTIES props = D2D1::BitmapProperties(
        D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED),
        static_cast<float>(dpi), static_cast<float>(dpi));
    hr = rt->CreateBitmap(D2D1::SizeU(w, h), pixels.data(), stride, &props, bitmap_.GetAddressOf());
    if (FAILED(hr) || !bitmap_) {
        logDecodeFailure("d2d-create-bitmap", hr, bytes);
    }
}

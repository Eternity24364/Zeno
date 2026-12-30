#pragma once
#include <d2d1.h>
#include <wrl/client.h>
#include <cstdint>
#include <vector>

// 使用系统原生 WIC 解码并缩放专辑封面为 D2D 位图，免除 GDI+ 依赖与显存浪费。
class CoverImage {
public:
    ID2D1Bitmap* bitmap() const { return bitmap_.Get(); }
    void decode(ID2D1RenderTarget* target, const std::vector<uint8_t>* bytes, UINT dpi,
                UINT targetPixels);
    void discardDeviceResources() { bitmap_.Reset(); }

private:
    Microsoft::WRL::ComPtr<ID2D1Bitmap> bitmap_;
};

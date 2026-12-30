#include "util/dominant_color.h"
#include "graphics/color_contrast.h"

#include <wincodec.h>
#include <wrl/client.h>

#include <algorithm>
#include <cmath>
#include <iterator>
#include <vector>

namespace {

constexpr int kBucketCount = 4096;
constexpr float kPi = 3.14159265358979323846f;
constexpr float kGlowMinOklchL = 0.48f;
constexpr float kGlowMaxOklchL = 0.72f;
constexpr float kGlowChromaticC = 0.035f;
constexpr float kGlowMinChromaticC = 0.11f;
constexpr float kGlowMaxChromaticC = 0.21f;
constexpr int kPaletteMinDistanceSq = 56 * 56;
constexpr int kChromaticChroma = 24;

COLORREF bucketColor(int index) {
    return RGB((((index >> 8) & 0xF) << 4) + 8, (((index >> 4) & 0xF) << 4) + 8,
               ((index & 0xF) << 4) + 8);
}

int colorChroma(COLORREF color) {
    const int r = GetRValue(color), g = GetGValue(color), b = GetBValue(color);
    return std::max({r, g, b}) - std::min({r, g, b});
}

int colorDistanceSq(COLORREF a, COLORREF b) {
    const int dr = GetRValue(a) - GetRValue(b);
    const int dg = GetGValue(a) - GetGValue(b);
    const int db = GetBValue(a) - GetBValue(b);
    return dr * dr + dg * dg + db * db;
}

COLORREF glowTone(COLORREF color, size_t step) {
    constexpr float kHueShiftDeg[] = {0.0f, 22.0f, -22.0f, 40.0f};
    constexpr float kLightnessShift[] = {0.0f, -0.05f, 0.05f, 0.0f};
    graphics::Oklch lch = graphics::oklabToOklch(graphics::srgbToOklab(graphics::colorFromRef(color)));
    const size_t slot = step % std::size(kHueShiftDeg);
    lch.h += kHueShiftDeg[slot] * (kPi / 180.0f);
    if (lch.c >= kGlowChromaticC)
        lch.c = std::clamp(lch.c, kGlowMinChromaticC, kGlowMaxChromaticC);
    else
        lch.c = 0.0f;
    lch.l = std::clamp(lch.l + kLightnessShift[slot], kGlowMinOklchL, kGlowMaxOklchL);
    return graphics::colorToRef(graphics::oklabToSrgbGamutMapped(graphics::oklchToOklab(lch)));
}

AlbumPalette buildGlowPalette(const uint32_t* buckets, int bucketCount, COLORREF fallback) {
    std::vector<int> order;
    uint32_t total = 0;
    for (int i = 0; i < bucketCount; ++i) {
        if (buckets[i] == 0)
            continue;
        order.push_back(i);
        total += buckets[i];
    }
    std::sort(order.begin(), order.end(),
              [buckets](int a, int b) { return buckets[a] > buckets[b]; });

    AlbumPalette palette{};
    size_t picked = 0;
    auto pick = [&](bool chromaticOnly, uint32_t minCount) {
        for (int index : order) {
            if (picked >= palette.size() || buckets[index] < minCount)
                return;
            const COLORREF color = bucketColor(index);
            if (chromaticOnly && colorChroma(color) < kChromaticChroma)
                continue;
            const auto pickedEnd = palette.begin() + static_cast<std::ptrdiff_t>(picked);
            const bool distinct =
                std::all_of(palette.begin(), pickedEnd, [color](COLORREF chosen) {
                    return colorDistanceSq(chosen, color) >= kPaletteMinDistanceSq;
                });
            if (distinct)
                palette[picked++] = color;
        }
    };
    pick(true, std::max(1u, total / 100));
    pick(false, std::max(1u, total / 50));
    if (picked == 0)
        return deriveAlbumPalette(fallback);

    const size_t sourceCount = picked;
    for (size_t i = 0; i < sourceCount; ++i)
        palette[i] = glowTone(palette[i], 0);
    for (size_t i = sourceCount; i < palette.size(); ++i)
        palette[i] = glowTone(palette[i % sourceCount], i);
    return palette;
}

} // namespace

AlbumPalette deriveAlbumPalette(COLORREF base) {
    AlbumPalette palette{};
    for (size_t i = 0; i < palette.size(); ++i)
        palette[i] = glowTone(base, i);
    return palette;
}

std::optional<AlbumColors> extractAlbumColors(const std::vector<uint8_t>& imageBytes) {
    if (imageBytes.empty())
        return std::nullopt;

    Microsoft::WRL::ComPtr<IWICImagingFactory> wic;
    if (FAILED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER,
                                IID_PPV_ARGS(wic.GetAddressOf()))) ||
        !wic)
        return std::nullopt;

    Microsoft::WRL::ComPtr<IWICStream> stream;
    if (FAILED(wic->CreateStream(stream.GetAddressOf())) || !stream)
        return std::nullopt;
    if (FAILED(stream->InitializeFromMemory(const_cast<BYTE*>(imageBytes.data()),
                                            static_cast<DWORD>(imageBytes.size()))))
        return std::nullopt;

    Microsoft::WRL::ComPtr<IWICBitmapDecoder> decoder;
    if (FAILED(wic->CreateDecoderFromStream(stream.Get(), nullptr, WICDecodeMetadataCacheOnDemand,
                                            decoder.GetAddressOf())) ||
        !decoder)
        return std::nullopt;

    Microsoft::WRL::ComPtr<IWICBitmapFrameDecode> frame;
    if (FAILED(decoder->GetFrame(0, frame.GetAddressOf())) || !frame)
        return std::nullopt;

    constexpr UINT kSampleSize = 48;
    Microsoft::WRL::ComPtr<IWICBitmapScaler> scaler;
    if (FAILED(wic->CreateBitmapScaler(scaler.GetAddressOf())) || !scaler)
        return std::nullopt;
    if (FAILED(scaler->Initialize(frame.Get(), kSampleSize, kSampleSize,
                                  WICBitmapInterpolationModeFant)))
        return std::nullopt;

    Microsoft::WRL::ComPtr<IWICFormatConverter> converter;
    if (FAILED(wic->CreateFormatConverter(converter.GetAddressOf())) || !converter)
        return std::nullopt;
    if (FAILED(converter->Initialize(scaler.Get(), GUID_WICPixelFormat32bppBGRA,
                                     WICBitmapDitherTypeNone, nullptr, 0.0,
                                     WICBitmapPaletteTypeCustom)))
        return std::nullopt;

    std::vector<BYTE> pixels(kSampleSize * kSampleSize * 4);
    if (FAILED(converter->CopyPixels(nullptr, kSampleSize * 4,
                                     static_cast<UINT>(pixels.size()), pixels.data())))
        return std::nullopt;

    std::vector<uint32_t> buckets(kBucketCount, 0);
    std::vector<uint32_t> chromatic(kBucketCount, 0);
    for (UINT i = 0; i < kSampleSize * kSampleSize; ++i) {
        const BYTE b = pixels[i * 4 + 0];
        const BYTE g = pixels[i * 4 + 1];
        const BYTE r = pixels[i * 4 + 2];
        const BYTE a = pixels[i * 4 + 3];
        if (a < 128)
            continue;
        const int idx = ((r >> 4) << 8) | ((g >> 4) << 4) | (b >> 4);
        ++buckets[idx];
        const int maxC = std::max({r, g, b});
        const int minC = std::min({r, g, b});
        if (maxC - minC >= kChromaticChroma && maxC >= 36 && minC <= 235)
            ++chromatic[idx];
    }

    int bestIdx = -1;
    uint32_t bestCount = 0;
    for (int i = 0; i < kBucketCount; ++i) {
        if (chromatic[i] > bestCount) {
            bestCount = chromatic[i];
            bestIdx = i;
        }
    }
    if (bestIdx < 0) {
        for (int i = 0; i < kBucketCount; ++i) {
            if (buckets[i] > bestCount) {
                bestCount = buckets[i];
                bestIdx = i;
            }
        }
    }
    if (bestIdx < 0)
        return std::nullopt;

    AlbumColors out;
    out.dominant = bucketColor(bestIdx);
    out.palette = buildGlowPalette(buckets.data(), kBucketCount, out.dominant);
    return out;
}

std::optional<COLORREF> extractDominantColor(const std::vector<uint8_t>& imageBytes) {
    if (auto colors = extractAlbumColors(imageBytes))
        return colors->dominant;
    return std::nullopt;
}

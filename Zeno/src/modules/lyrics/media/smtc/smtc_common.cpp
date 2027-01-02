#include "media/smtc/smtc_common.h"

#include "logging/runtime_logger.h"

#include <spdlog/spdlog.h>
#include <windows.h>
#include <wincodec.h>

#include <chrono>

#include <winrt/Windows.Storage.Streams.h>

namespace smtc {

namespace {

bool isDecodableImage(const std::vector<uint8_t>& data, const wchar_t*& stage,
                      HRESULT& result, UINT& width, UINT& height) {
    if (data.empty()) {
        stage = L"image-empty";
        result = E_INVALIDARG;
        return false;
    }

    winrt::com_ptr<IWICImagingFactory> factory;
    stage = L"wic-factory";
    result = CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER,
                              IID_PPV_ARGS(factory.put()));
    if (FAILED(result) || !factory)
        return false;

    winrt::com_ptr<IWICStream> stream;
    stage = L"wic-stream";
    result = factory->CreateStream(stream.put());
    if (FAILED(result) || !stream)
        return false;

    stage = L"wic-stream-init";
    result = stream->InitializeFromMemory(const_cast<BYTE*>(data.data()),
                                          static_cast<DWORD>(data.size()));
    if (FAILED(result))
        return false;

    // 与封面展示使用同一 WIC 解码器，仅校验头与尺寸，不额外解码像素。
    winrt::com_ptr<IWICBitmapDecoder> decoder;
    stage = L"wic-decoder";
    result = factory->CreateDecoderFromStream(
        stream.get(), nullptr, WICDecodeMetadataCacheOnDemand, decoder.put());
    if (FAILED(result) || !decoder)
        return false;

    winrt::com_ptr<IWICBitmapFrameDecode> frame;
    stage = L"wic-frame";
    result = decoder->GetFrame(0, frame.put());
    if (FAILED(result) || !frame)
        return false;

    stage = L"wic-size";
    result = frame->GetSize(&width, &height);
    if (FAILED(result))
        return false;
    if (width == 0 || height == 0) {
        result = E_FAIL;
        return false;
    }

    // 校验实际像素流可解码（缩放到 16x16，仅 1 KB 临时缓冲），避免放行尾部截断或损坏的 SMTC 缩略图。
    constexpr UINT kProbePx = 16;
    winrt::com_ptr<IWICBitmapSource> probeSource = frame;
    winrt::com_ptr<IWICBitmapScaler> scaler;
    if (SUCCEEDED(factory->CreateBitmapScaler(scaler.put())) && scaler &&
        SUCCEEDED(scaler->Initialize(frame.get(), kProbePx, kProbePx,
                                     WICBitmapInterpolationModeNearestNeighbor))) {
        probeSource = scaler;
    }
    winrt::com_ptr<IWICFormatConverter> converter;
    stage = L"wic-converter";
    result = factory->CreateFormatConverter(converter.put());
    if (FAILED(result) || !converter)
        return false;
    stage = L"wic-convert-init";
    result = converter->Initialize(probeSource.get(), GUID_WICPixelFormat32bppPBGRA,
                                   WICBitmapDitherTypeNone, nullptr, 0.0,
                                   WICBitmapPaletteTypeCustom);
    if (FAILED(result))
        return false;
    UINT probeW = 0, probeH = 0;
    if (FAILED(converter->GetSize(&probeW, &probeH)) || probeW == 0 || probeH == 0) {
        result = E_FAIL;
        return false;
    }
    const UINT probeStride = probeW * 4;
    std::vector<BYTE> probePixels(static_cast<size_t>(probeStride) * probeH);
    stage = L"wic-copy-pixels";
    result = converter->CopyPixels(nullptr, probeStride, static_cast<UINT>(probePixels.size()),
                                   probePixels.data());
    return SUCCEEDED(result);
}

} // namespace

int64_t nowUtcMs() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::system_clock::now().time_since_epoch())
        .count();
}

int64_t timeSpanMs(winrt::Windows::Foundation::TimeSpan value) {
    return value.count() / 10000;
}

int64_t lastUpdatedMs(winrt::Windows::Foundation::DateTime value) {
    // DateTime 使用 1601 年起的 100ns 单位，换算为 Unix 毫秒。
    constexpr int64_t kFileTimeEpochOffsetMs = 11644473600000LL;
    int64_t ms = value.time_since_epoch().count() / 10000 - kFileTimeEpochOffsetMs;
    return ms > 0 ? ms : 0;
}

bool sameSession(const Session& left, const Session& right) noexcept {
    if (winrt::get_abi(left) == winrt::get_abi(right))
        return true;
    if (!left || !right)
        return false;
    try {
        // GetCurrentSession() 和 GetSessions() 可能返回同一逻辑会话的不同
        // WinRT 包装对象，比较 IUnknown 身份可以兼容这种情况；不能只比较
        // SourceAppUserModelId，否则播放器重启后的新旧会话会被误认为同一会话。
        return winrt::get_unknown(left) == winrt::get_unknown(right);
    } catch (...) {
        return false;
    }
}

PlaybackStatus mapStatus(
    winrt::Windows::Media::Control::GlobalSystemMediaTransportControlsSessionPlaybackStatus status) {
    using Status = winrt::Windows::Media::Control::GlobalSystemMediaTransportControlsSessionPlaybackStatus;
    switch (status) {
    case Status::Playing:
        return PlaybackStatus::Playing;
    case Status::Paused:
        return PlaybackStatus::Paused;
    case Status::Stopped:
        return PlaybackStatus::Stopped;
    default:
        return PlaybackStatus::Other;
    }
}

std::shared_ptr<const std::vector<uint8_t>> readThumbnail(
    const winrt::Windows::Media::Control::GlobalSystemMediaTransportControlsSessionMediaProperties& props,
    uint64_t readSequence) {
    const auto started = std::chrono::steady_clock::now();
    const auto elapsedMs = [&] {
        return static_cast<long long>(std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now() - started).count());
    };
    const wchar_t* stage = L"thumbnail-reference";
    uint64_t size = 0;
    uint32_t loaded = 0;
    const auto logFailure = [&](const wchar_t* reason, HRESULT result = S_OK) {
        if (wcscmp(stage, L"thumbnail-reference") != 0) {
            spdlog::warn(L"[Lyrics][Cover] SMTC thumbnail read failed (stage={}, reason={}, bytes={}, loaded={}, hr=0x{:08X})",
                         stage, reason, static_cast<unsigned long long>(size), loaded,
                         static_cast<unsigned int>(result));
        }
        runtime_log::writef(
            L"[cover][smtc] read-failed sequence=%llu stage=%s reason=\"%s\" "
            L"bytes=%llu loaded=%u hresult=0x%08X elapsed=%lldms",
            static_cast<unsigned long long>(readSequence), stage, reason,
            static_cast<unsigned long long>(size), loaded,
            static_cast<unsigned int>(result), elapsedMs());
    };
    try {
        auto ref = props.Thumbnail();
        if (!ref) {
            logFailure(L"Thumbnail reference is null");
            return nullptr;
        }
        stage = L"open-stream";
        auto streamOp = ref.OpenReadAsync();
        if (!streamOp) {
            logFailure(L"OpenReadAsync returned null");
            return nullptr;
        }
        stage = L"open-wait";
        const auto openStatus = streamOp.wait_for(std::chrono::seconds(5));
        if (openStatus != winrt::Windows::Foundation::AsyncStatus::Completed) {
            runtime_log::writef(L"[cover][smtc] async-incomplete sequence=%llu stage=%s status=%d",
                               static_cast<unsigned long long>(readSequence), stage,
                               static_cast<int>(openStatus));
            logFailure(openStatus == winrt::Windows::Foundation::AsyncStatus::Started
                           ? L"OpenReadAsync timed out after 5000ms" : L"OpenReadAsync did not complete",
                       openStatus == winrt::Windows::Foundation::AsyncStatus::Error
                           ? static_cast<HRESULT>(streamOp.ErrorCode().value) : S_OK);
            streamOp.Cancel();
            return nullptr;
        }
        stage = L"open-result";
        auto stream = streamOp.GetResults();
        if (!stream) {
            logFailure(L"Thumbnail stream is null");
            return nullptr;
        }
        stage = L"stream-size";
        size = stream.Size();
        try {
            const auto contentType = stream.ContentType();
            const auto position = stream.Position();
            runtime_log::writef(
                L"[cover][smtc] stream-opened sequence=%llu bytes=%llu position=%llu "
                L"content-type=\"%s\" elapsed=%lldms",
                static_cast<unsigned long long>(readSequence), static_cast<unsigned long long>(size),
                static_cast<unsigned long long>(position), contentType.c_str(), elapsedMs());
        } catch (const winrt::hresult_error& error) {
            runtime_log::writef(L"[cover][smtc] stream-diagnostics-failed sequence=%llu hresult=0x%08X",
                               static_cast<unsigned long long>(readSequence),
                               static_cast<unsigned int>(error.code().value));
        } catch (...) {
            runtime_log::writef(L"[cover][smtc] stream-diagnostics-failed sequence=%llu reason=unknown",
                               static_cast<unsigned long long>(readSequence));
        }
        if (size == 0 || size > 16 * 1024 * 1024) {
            logFailure(size == 0 ? L"Thumbnail stream is empty" : L"Thumbnail exceeds 16MiB limit");
            return nullptr;
        }
        try {
            if (stream.Position() != 0)
                stream.Seek(0);
        } catch (...) {
        }
        stage = L"data-reader";
        auto buffer = std::make_shared<std::vector<uint8_t>>((size_t)size);
        winrt::Windows::Storage::Streams::DataReader reader(stream);
        reader.InputStreamOptions(winrt::Windows::Storage::Streams::InputStreamOptions::None);
        uint32_t offset = 0;
        while (offset < static_cast<uint32_t>(size)) {
            stage = L"load-bytes";
            const uint32_t remaining = static_cast<uint32_t>(size) - offset;
            auto loadOp = reader.LoadAsync(remaining);
            if (!loadOp) {
                logFailure(L"LoadAsync returned null");
                return nullptr;
            }
            stage = L"load-wait";
            const auto loadStatus = loadOp.wait_for(std::chrono::seconds(5));
            if (loadStatus != winrt::Windows::Foundation::AsyncStatus::Completed) {
                runtime_log::writef(L"[cover][smtc] async-incomplete sequence=%llu stage=%s status=%d",
                                   static_cast<unsigned long long>(readSequence), stage,
                                   static_cast<int>(loadStatus));
                logFailure(loadStatus == winrt::Windows::Foundation::AsyncStatus::Started
                               ? L"LoadAsync timed out after 5000ms" : L"LoadAsync did not complete",
                           loadStatus == winrt::Windows::Foundation::AsyncStatus::Error
                               ? static_cast<HRESULT>(loadOp.ErrorCode().value) : S_OK);
                loadOp.Cancel();
                return nullptr;
            }
            stage = L"load-result";
            const uint32_t chunk = loadOp.GetResults();
            if (chunk == 0) {
                logFailure(L"Thumbnail stream reached EOF prematurely");
                return nullptr;
            }
            if (chunk > remaining) {
                logFailure(L"Thumbnail stream returned more bytes than remaining buffer");
                return nullptr;
            }
            stage = L"read-bytes";
            reader.ReadBytes(winrt::array_view<uint8_t>(buffer->data() + offset, chunk));
            offset += chunk;
            loaded = offset;
        }
        std::wstring signature;
        constexpr wchar_t hex[] = L"0123456789ABCDEF";
        for (size_t i = 0; i < buffer->size() && i < 16; ++i) {
            if (i)
                signature += L' ';
            signature += hex[(*buffer)[i] >> 4];
            signature += hex[(*buffer)[i] & 0x0F];
        }
        runtime_log::writef(L"[cover][smtc] bytes-loaded sequence=%llu bytes=%u signature=\"%s\" elapsed=%lldms",
                           static_cast<unsigned long long>(readSequence), loaded,
                           signature.c_str(), elapsedMs());
        HRESULT decodeResult = S_OK;
        UINT width = 0;
        UINT height = 0;
        if (!isDecodableImage(*buffer, stage, decodeResult, width, height)) {
            runtime_log::writef(
                L"[cover][smtc] image-validation-failed sequence=%llu decoder=wic stage=%s hresult=0x%08X width=%u height=%u",
                static_cast<unsigned long long>(readSequence), stage,
                static_cast<unsigned int>(decodeResult), width, height);
            logFailure(L"Image validation failed", decodeResult);
            return nullptr;
        }
        runtime_log::writef(L"[cover][smtc] read-succeeded sequence=%llu decoder=wic bytes=%u width=%u height=%u elapsed=%lldms",
                           static_cast<unsigned long long>(readSequence), loaded, width, height, elapsedMs());
        return buffer;
    } catch (const winrt::hresult_error& error) {
        logFailure(error.message().c_str(), static_cast<HRESULT>(error.code().value));
        return nullptr;
    } catch (...) {
        logFailure(L"Unknown exception");
        return nullptr;
    }
}

} // namespace smtc

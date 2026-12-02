#include "jarvis/vision/winrt_ocr.hpp"

#if __has_include(<winrt/Windows.Media.Ocr.h>) && \
    __has_include(<winrt/Windows.Graphics.Imaging.h>) && \
    __has_include(<winrt/Windows.Storage.Streams.h>)
#include <combaseapi.h>
#include <winerror.h>
#include <winrt/Windows.Foundation.h>
#include <winrt/Windows.Graphics.Imaging.h>
#include <winrt/Windows.Media.Ocr.h>
#include <winrt/Windows.Storage.Streams.h>
#define JARVIS_HAS_WINRT_OCR 1
#else
#define JARVIS_HAS_WINRT_OCR 0
#endif

#include <future>
#include <limits>
#include <mutex>

namespace jarvis::vision {
namespace {

#if JARVIS_HAS_WINRT_OCR
bool is_current_thread_sta() noexcept {
    APTTYPE apt_type{};
    APTTYPEQUALIFIER apt_qual{};
    const HRESULT hr = ::CoGetApartmentType(&apt_type, &apt_qual);
    return SUCCEEDED(hr) && (apt_type == APTTYPE_STA || apt_type == APTTYPE_MAINSTA);
}
#endif

}  // namespace

struct WinrtOcr::Impl {
    std::mutex mu;
#if JARVIS_HAS_WINRT_OCR
    CO_MTA_USAGE_COOKIE mta_cookie{nullptr};
    winrt::Windows::Media::Ocr::OcrEngine engine{nullptr};
#endif
    bool initialized{false};

    ~Impl() {
#if JARVIS_HAS_WINRT_OCR
        engine = nullptr;
        if (mta_cookie != nullptr) {
            (void)::CoDecrementMTAUsage(mta_cookie);
            mta_cookie = nullptr;
        }
#endif
    }

    bool ensure_initialized_locked() {
#if JARVIS_HAS_WINRT_OCR
        if (initialized && engine != nullptr) {
            return true;
        }
        try {
            if (mta_cookie == nullptr) {
                const HRESULT hr = ::CoIncrementMTAUsage(&mta_cookie);
                if (FAILED(hr)) {
                    mta_cookie = nullptr;
                    initialized = false;
                    return false;
                }
            }
            engine = winrt::Windows::Media::Ocr::OcrEngine::TryCreateFromUserProfileLanguages();
            initialized = (engine != nullptr);
        } catch (...) {
            engine = nullptr;
            initialized = false;
        }
#else
        initialized = false;
#endif
        return initialized;
    }

    OcrResult recognize_bgra_mta(
        std::span<const std::uint8_t> bgra_pixels,
        std::uint32_t width,
        std::uint32_t height) {
        OcrResult result{};
#if JARVIS_HAS_WINRT_OCR
        std::lock_guard<std::mutex> lock(mu);
        if (!ensure_initialized_locked()) {
            result.error = "WinrtOcr initialization failed";
            return result;
        }
        try {
            const std::size_t expected_bytes =
                static_cast<std::size_t>(width) * static_cast<std::size_t>(height) * 4ULL;
            winrt::Windows::Storage::Streams::DataWriter writer;
            writer.WriteBytes(winrt::array_view<const std::uint8_t>(
                bgra_pixels.data(),
                bgra_pixels.data() + expected_bytes));
            auto buffer = writer.DetachBuffer();

            auto bitmap = winrt::Windows::Graphics::Imaging::SoftwareBitmap::CreateCopyFromBuffer(
                buffer,
                winrt::Windows::Graphics::Imaging::BitmapPixelFormat::Bgra8,
                static_cast<std::int32_t>(width),
                static_cast<std::int32_t>(height),
                winrt::Windows::Graphics::Imaging::BitmapAlphaMode::Premultiplied);

            auto ocr_res = engine.RecognizeAsync(bitmap).get();
            result.text = winrt::to_string(ocr_res.Text());
            result.ok = true;
            return result;
        } catch (const winrt::hresult_error& e) {
            result.error = "WinRT OCR recognition failed: " + winrt::to_string(e.message());
            return result;
        } catch (...) {
            result.error = "WinRT OCR recognition failed";
            return result;
        }
#else
        (void)bgra_pixels;
        (void)width;
        (void)height;
        result.error = "WinRT C++/WinRT headers not available in current SDK";
        return result;
#endif
    }
};

WinrtOcr::WinrtOcr() : impl_(std::make_unique<Impl>()) {}
WinrtOcr::~WinrtOcr() = default;

bool WinrtOcr::initialize() {
    std::lock_guard<std::mutex> lock(impl_->mu);
    return impl_->ensure_initialized_locked();
}

bool WinrtOcr::is_initialized() const noexcept {
    std::lock_guard<std::mutex> lock(impl_->mu);
    return impl_->initialized;
}

OcrResult WinrtOcr::recognize_bgra(
    std::span<const std::uint8_t> bgra_pixels,
    std::uint32_t width,
    std::uint32_t height) const {
    OcrResult result{};
    if (bgra_pixels.empty() || width == 0 || height == 0) {
        result.error = "Empty image buffer";
        return result;
    }

    constexpr std::uint32_t kMaxInt32 =
        static_cast<std::uint32_t>((std::numeric_limits<std::int32_t>::max)());
    if (width > kMaxInt32 || height > kMaxInt32) {
        result.error = "Invalid image buffer dimensions";
        return result;
    }

    const std::uint64_t expected_bytes =
        static_cast<std::uint64_t>(width) * static_cast<std::uint64_t>(height) * 4ULL;
    if (expected_bytes > bgra_pixels.size()) {
        result.error = "Invalid image buffer dimensions";
        return result;
    }

#if JARVIS_HAS_WINRT_OCR
    // Never invoke IAsyncOperation::get() on an STA thread (debug assert / deadlock hazard).
    if (is_current_thread_sta()) {
        return std::async(std::launch::async, [this, bgra_pixels, width, height]() {
            return impl_->recognize_bgra_mta(bgra_pixels, width, height);
        }).get();
    }
    return impl_->recognize_bgra_mta(bgra_pixels, width, height);
#else
    result.error = "WinRT C++/WinRT headers not available in current SDK";
    return result;
#endif
}

}  // namespace jarvis::vision

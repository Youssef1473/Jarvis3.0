#include "jarvis/vision/dxgi_capture.hpp"

#include <windows.h>
#include <d3d11.h>
#include <dxgi1_2.h>
#include <wrl/client.h>

#include <cstdio>
#include <cstring>
#include <mutex>

namespace jarvis::vision {
namespace {

using Microsoft::WRL::ComPtr;

// Must only be instantiated on a dedicated non-GUI worker thread (SetThreadDesktop fails
// on threads that own windows or UI hooks). Always restores prev_ on scope exit.
class ScopedInputDesktop {
public:
    ScopedInputDesktop() noexcept
        : prev_(::GetThreadDesktop(::GetCurrentThreadId())),
          input_(::OpenInputDesktop(0, FALSE, GENERIC_READ)) {
        if (input_ != nullptr && prev_ != input_) {
            switched_ = (::SetThreadDesktop(input_) != FALSE);
        }
    }

    ~ScopedInputDesktop() {
        if (switched_ && prev_ != nullptr) {
            (void)::SetThreadDesktop(prev_);
        }
        if (input_ != nullptr) {
            (void)::CloseDesktop(input_);
        }
    }

    ScopedInputDesktop(const ScopedInputDesktop&) = delete;
    ScopedInputDesktop& operator=(const ScopedInputDesktop&) = delete;

private:
    HDESK prev_{nullptr};
    HDESK input_{nullptr};
    bool switched_{false};
};

}  // namespace

struct DxgiCapture::Impl {
    std::mutex mu;
    ComPtr<ID3D11Device> device;
    ComPtr<ID3D11DeviceContext> context;
    ComPtr<IDXGIOutput1> output1;
    ComPtr<ID3D11Texture2D> staging_tex;
    D3D11_TEXTURE2D_DESC staging_desc{};
    std::string init_error;

    bool ensure_device() {
        if (device && context && output1) {
            return true;
        }
        init_error.clear();

        ComPtr<IDXGIFactory1> factory;
        HRESULT hr = ::CreateDXGIFactory1(IID_PPV_ARGS(&factory));
        if (FAILED(hr) || !factory) {
            init_error = "CreateDXGIFactory1 failed";
            return false;
        }

        ComPtr<IDXGIAdapter1> chosen_adapter;
        ComPtr<IDXGIOutput1> chosen_output1;
        for (UINT adapter_idx = 0;; ++adapter_idx) {
            ComPtr<IDXGIAdapter1> adapter;
            if (factory->EnumAdapters1(adapter_idx, &adapter) == DXGI_ERROR_NOT_FOUND) {
                break;
            }
            if (!adapter) {
                continue;
            }
            for (UINT out_idx = 0;; ++out_idx) {
                ComPtr<IDXGIOutput> output;
                if (adapter->EnumOutputs(out_idx, &output) == DXGI_ERROR_NOT_FOUND) {
                    break;
                }
                if (!output) {
                    continue;
                }
                DXGI_OUTPUT_DESC out_desc{};
                if (SUCCEEDED(output->GetDesc(&out_desc)) &&
                    out_desc.AttachedToDesktop == FALSE) {
                    continue;
                }
                ComPtr<IDXGIOutput1> candidate_out1;
                if (SUCCEEDED(output.As(&candidate_out1)) && candidate_out1) {
                    chosen_adapter = adapter;
                    chosen_output1 = candidate_out1;
                    break;
                }
            }
            if (chosen_adapter && chosen_output1) {
                break;
            }
        }

        if (!chosen_adapter || !chosen_output1) {
            init_error = "No DXGI adapter with attached desktop output found";
            reset_device();
            return false;
        }

        D3D_FEATURE_LEVEL feature_level{};
        hr = ::D3D11CreateDevice(
            chosen_adapter.Get(),
            D3D_DRIVER_TYPE_UNKNOWN,
            nullptr,
            0,
            nullptr,
            0,
            D3D11_SDK_VERSION,
            &device,
            &feature_level,
            &context);
        if (FAILED(hr) || !device || !context) {
            init_error = "D3D11CreateDevice failed";
            reset_device();
            return false;
        }

        output1 = std::move(chosen_output1);
        return true;
    }

    void reset_device() noexcept {
        staging_tex.Reset();
        staging_desc = {};
        output1.Reset();
        context.Reset();
        device.Reset();
    }
};

DxgiCapture::DxgiCapture() : impl_(std::make_unique<Impl>()) {}

DxgiCapture::~DxgiCapture() = default;

void DxgiCapture::release_device() noexcept {
    if (!impl_) {
        return;
    }
    std::lock_guard<std::mutex> lock(impl_->mu);
    impl_->reset_device();
}

bool DxgiCapture::warmup_device() const noexcept {
    if (!impl_) {
        return false;
    }
    std::lock_guard<std::mutex> lock(impl_->mu);
    return impl_->ensure_device();
}

bool DxgiCapture::has_device() const noexcept {
    if (!impl_) {
        return false;
    }
    std::lock_guard<std::mutex> lock(impl_->mu);
    return impl_->device != nullptr || impl_->context != nullptr || impl_->output1 != nullptr;
}

CapturedFrame DxgiCapture::capture_frame(const PrivacyFilter* privacy_filter) const {
    CapturedFrame result{};

    if (privacy_filter != nullptr) {
        const PrivacyCheckResult privacy = privacy_filter->check_visible_windows();
        if (!privacy.allowed) {
            result.blocked_by_privacy = true;
            result.error = privacy.reason;
            return result;
        }
    }

    std::lock_guard<std::mutex> lock(impl_->mu);
    if (!impl_->ensure_device()) {
        result.error = impl_->init_error;
        return result;
    }

    ScopedInputDesktop input_desktop;

    // IDXGIOutputDuplication and all frame/staging textures live strictly inside this scope
    // and are released immediately before capture_frame() returns.
    ComPtr<IDXGIOutputDuplication> duplication;
    HRESULT hr = impl_->output1->DuplicateOutput(impl_->device.Get(), &duplication);
    if (FAILED(hr) || !duplication) {
        impl_->reset_device();
        char buf[64]{};
        std::snprintf(
            buf,
            sizeof(buf),
            "DuplicateOutput failed (hr=0x%08lX)",
            static_cast<unsigned long>(hr));
        result.error = buf;
        return result;
    }

    DXGI_OUTDUPL_FRAME_INFO frame_info{};
    ComPtr<IDXGIResource> desktop_resource;
    hr = duplication->AcquireNextFrame(100, &frame_info, &desktop_resource);
    if (hr == DXGI_ERROR_WAIT_TIMEOUT) {
        desktop_resource.Reset();
        hr = duplication->AcquireNextFrame(100, &frame_info, &desktop_resource);
    }
    if (FAILED(hr) || !desktop_resource) {
        result.error = "AcquireNextFrame failed";
        return result;
    }

    DXGI_OUTDUPL_DESC dupl_desc{};
    duplication->GetDesc(&dupl_desc);
    if (dupl_desc.DesktopImageInSystemMemory != FALSE) {
        if (dupl_desc.ModeDesc.Format != DXGI_FORMAT_B8G8R8A8_UNORM) {
            (void)duplication->ReleaseFrame();
            result.error = "Unsupported desktop pixel format (expected DXGI_FORMAT_B8G8R8A8_UNORM)";
            return result;
        }
        DXGI_MAPPED_RECT mapped_desktop{};
        hr = duplication->MapDesktopSurface(&mapped_desktop);
        if (SUCCEEDED(hr) && mapped_desktop.pBits != nullptr &&
            dupl_desc.ModeDesc.Width > 0 && dupl_desc.ModeDesc.Height > 0) {
            result.width = dupl_desc.ModeDesc.Width;
            result.height = dupl_desc.ModeDesc.Height;
            result.stride_bytes = result.width * 4;
            const std::size_t total_bytes =
                static_cast<std::size_t>(result.stride_bytes) * result.height;
            const auto* src = static_cast<const std::uint8_t*>(mapped_desktop.pBits);
            if (static_cast<std::uint32_t>(mapped_desktop.Pitch) == result.stride_bytes) {
                result.bgra_pixels.assign(src, src + total_bytes);
            } else {
                result.bgra_pixels.reserve(total_bytes);
                for (std::uint32_t row = 0; row < result.height; ++row) {
                    const auto* row_ptr =
                        src + static_cast<std::size_t>(row) * mapped_desktop.Pitch;
                    result.bgra_pixels.insert(
                        result.bgra_pixels.end(), row_ptr, row_ptr + result.stride_bytes);
                }
            }
            (void)duplication->UnMapDesktopSurface();
            (void)duplication->ReleaseFrame();
            result.ok = true;
            return result;
        }
    }

    ComPtr<ID3D11Texture2D> desktop_tex;
    hr = desktop_resource.As(&desktop_tex);
    if (FAILED(hr) || !desktop_tex) {
        (void)duplication->ReleaseFrame();
        result.error = "Query ID3D11Texture2D failed";
        return result;
    }

    D3D11_TEXTURE2D_DESC desc{};
    desktop_tex->GetDesc(&desc);
    if (desc.Format != DXGI_FORMAT_B8G8R8A8_UNORM) {
        (void)duplication->ReleaseFrame();
        result.error = "Unsupported desktop pixel format (expected DXGI_FORMAT_B8G8R8A8_UNORM)";
        return result;
    }

    if (!impl_->staging_tex ||
        impl_->staging_desc.Width != desc.Width ||
        impl_->staging_desc.Height != desc.Height ||
        impl_->staging_desc.Format != desc.Format) {
        D3D11_TEXTURE2D_DESC next_staging_desc = desc;
        next_staging_desc.Usage = D3D11_USAGE_STAGING;
        next_staging_desc.BindFlags = 0;
        next_staging_desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        next_staging_desc.MiscFlags = 0;

        ComPtr<ID3D11Texture2D> next_staging_tex;
        hr = impl_->device->CreateTexture2D(&next_staging_desc, nullptr, &next_staging_tex);
        if (FAILED(hr) || !next_staging_tex) {
            (void)duplication->ReleaseFrame();
            result.error = "CreateTexture2D staging failed";
            return result;
        }
        impl_->staging_tex = std::move(next_staging_tex);
        impl_->staging_desc = next_staging_desc;
    }

    impl_->context->CopyResource(impl_->staging_tex.Get(), desktop_tex.Get());
    impl_->context->Flush();
    (void)duplication->ReleaseFrame();
    desktop_tex.Reset();
    desktop_resource.Reset();
    duplication.Reset();

    // Pre-allocate and fault destination pages on CPU while the GPU executes CopyResource.
    result.width = desc.Width;
    result.height = desc.Height;
    result.stride_bytes = desc.Width * 4;
    const std::size_t total_bytes = static_cast<std::size_t>(result.stride_bytes) * result.height;
    result.bgra_pixels.resize(total_bytes);

    D3D11_MAPPED_SUBRESOURCE mapped{};
    hr = impl_->context->Map(impl_->staging_tex.Get(), 0, D3D11_MAP_READ, 0, &mapped);
    if (FAILED(hr) || mapped.pData == nullptr) {
        result.bgra_pixels.clear();
        result.error = "Map staging texture failed";
        return result;
    }

    const auto* src = static_cast<const std::uint8_t*>(mapped.pData);
    if (mapped.RowPitch == result.stride_bytes) {
        std::memcpy(result.bgra_pixels.data(), src, total_bytes);
    } else {
        for (std::uint32_t row = 0; row < result.height; ++row) {
            std::memcpy(
                result.bgra_pixels.data() + static_cast<std::size_t>(row) * result.stride_bytes,
                src + static_cast<std::size_t>(row) * mapped.RowPitch,
                result.stride_bytes);
        }
    }

    impl_->context->Unmap(impl_->staging_tex.Get(), 0);
    result.ok = true;
    return result;
}

}  // namespace jarvis::vision

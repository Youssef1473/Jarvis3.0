#include "jarvis/guard/vram_monitor.hpp"

#include <dxgi1_4.h>
#include <wrl/client.h>

#include <algorithm>
#include <utility>

namespace jarvis::guard {
namespace {

using Microsoft::WRL::ComPtr;

void close_handle_if_valid(HANDLE& h) noexcept {
    if (h != nullptr) {
        ::CloseHandle(h);
        h = nullptr;
    }
}

}  // namespace

VramMonitor::VramMonitor(
    std::uint64_t threshold_mb,
    VramSampleCallback on_sample) noexcept
    : threshold_mb_(threshold_mb), on_sample_(std::move(on_sample)) {}

VramMonitor::~VramMonitor() {
    stop();
}

bool VramMonitor::start(std::uint32_t interval_ms) {
    if (running_.load(std::memory_order_acquire)) {
        return true;
    }

    stop_event_ = ::CreateEventW(nullptr, TRUE, FALSE, nullptr);
    timer_ = ::CreateWaitableTimerW(nullptr, FALSE, nullptr);
    if (stop_event_ == nullptr || timer_ == nullptr) {
        close_handle_if_valid(stop_event_);
        close_handle_if_valid(timer_);
        return false;
    }

    LARGE_INTEGER due_time{};
    due_time.QuadPart = -static_cast<LONGLONG>(interval_ms) * 10000LL;
    if (!::SetWaitableTimer(
            timer_, &due_time, static_cast<LONG>(interval_ms), nullptr, nullptr, FALSE)) {
        close_handle_if_valid(stop_event_);
        close_handle_if_valid(timer_);
        return false;
    }

    running_.store(true, std::memory_order_release);
    thread_ = std::jthread([this, interval_ms]() { sampler_thread_proc(interval_ms); });
    return true;
}

void VramMonitor::stop() {
    if (stop_event_ != nullptr) {
        ::SetEvent(stop_event_);
    }
    if (thread_.joinable()) {
        thread_.join();
    }
    running_.store(false, std::memory_order_release);
    close_handle_if_valid(stop_event_);
    close_handle_if_valid(timer_);
}

std::uint64_t VramMonitor::sample_used_mb() const noexcept {
    ComPtr<IDXGIFactory4> factory;
    if (FAILED(::CreateDXGIFactory1(IID_PPV_ARGS(&factory))) || !factory) {
        return 0;
    }

    std::uint64_t max_used_mb = 0;
    for (UINT idx = 0;; ++idx) {
        ComPtr<IDXGIAdapter1> adapter1;
        if (factory->EnumAdapters1(idx, &adapter1) == DXGI_ERROR_NOT_FOUND) {
            break;
        }
        DXGI_ADAPTER_DESC1 desc{};
        if (FAILED(adapter1->GetDesc1(&desc))) {
            continue;
        }
        if ((desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) != 0) {
            continue;
        }

        ComPtr<IDXGIAdapter3> adapter3;
        if (SUCCEEDED(adapter1.As(&adapter3)) && adapter3) {
            DXGI_QUERY_VIDEO_MEMORY_INFO info{};
            if (SUCCEEDED(adapter3->QueryVideoMemoryInfo(
                    0, DXGI_MEMORY_SEGMENT_GROUP_LOCAL, &info))) {
                const std::uint64_t mb = info.CurrentUsage / (1024ULL * 1024ULL);
                max_used_mb = std::max(max_used_mb, mb);
            }
        }
    }

    return max_used_mb;
}

std::uint64_t VramMonitor::last_sampled_mb() const noexcept {
    return last_sampled_mb_.load(std::memory_order_acquire);
}

std::uint64_t VramMonitor::threshold_mb() const noexcept {
    return threshold_mb_;
}

void VramMonitor::sampler_thread_proc(std::uint32_t) {
    const HANDLE wait_handles[2] = {stop_event_, timer_};
    while (true) {
        const DWORD wait_res = ::WaitForMultipleObjects(2, wait_handles, FALSE, INFINITE);
        if (wait_res == WAIT_OBJECT_0 || wait_res == WAIT_FAILED) {
            break;
        }

        const std::uint64_t used_mb = sample_used_mb();
        last_sampled_mb_.store(used_mb, std::memory_order_release);
        if (on_sample_) {
            on_sample_(used_mb, used_mb > threshold_mb_);
        }
    }
    running_.store(false, std::memory_order_release);
}

}  // namespace jarvis::guard

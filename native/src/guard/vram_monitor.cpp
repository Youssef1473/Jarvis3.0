#include "jarvis/guard/vram_monitor.hpp"

#include <pdh.h>
#include <pdhmsg.h>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cwctype>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace jarvis::guard {
namespace {

constexpr std::uint64_t kBytesPerMb = 1024ULL * 1024ULL;
constexpr int kNvmlSuccess = 0;
constexpr int kNvmlErrorInsufficientSize = 7;
constexpr unsigned long long kNvmlValueNotAvailable = ~0ULL;

using NvmlReturn = int;
struct NvmlDeviceOpaque;
using NvmlDevice = NvmlDeviceOpaque*;

struct NvmlMemory {
    unsigned long long total;
    unsigned long long free;
    unsigned long long used;
};

struct NvmlProcessInfoV1 {
    unsigned int pid;
    unsigned long long used_gpu_memory;
};

struct NvmlProcessInfoV2 {
    unsigned int pid;
    unsigned long long used_gpu_memory;
    unsigned int gpu_instance_id;
    unsigned int compute_instance_id;
};

using NvmlInitFn = NvmlReturn (*)();
using NvmlShutdownFn = NvmlReturn (*)();
using NvmlDeviceGetCountFn = NvmlReturn (*)(unsigned int* device_count);
using NvmlDeviceGetHandleByIndexFn = NvmlReturn (*)(unsigned int index, NvmlDevice* device);
using NvmlDeviceGetMemoryInfoFn = NvmlReturn (*)(NvmlDevice device, NvmlMemory* memory);

template <typename ProcessInfo>
using NvmlGetProcessesFn = NvmlReturn (*)(
    NvmlDevice device, unsigned int* info_count, ProcessInfo* infos);

class UniqueModule {
public:
    UniqueModule() noexcept = default;
    explicit UniqueModule(HMODULE handle) noexcept : handle_(handle) {}
    ~UniqueModule() { reset(); }

    UniqueModule(const UniqueModule&) = delete;
    UniqueModule& operator=(const UniqueModule&) = delete;

    UniqueModule(UniqueModule&& other) noexcept
        : handle_(std::exchange(other.handle_, nullptr)) {}
    UniqueModule& operator=(UniqueModule&& other) noexcept {
        if (this != &other) {
            reset();
            handle_ = std::exchange(other.handle_, nullptr);
        }
        return *this;
    }

    void reset(HMODULE handle = nullptr) noexcept {
        if (handle_ != nullptr) {
            ::FreeLibrary(handle_);
        }
        handle_ = handle;
    }

    [[nodiscard]] HMODULE get() const noexcept { return handle_; }
    [[nodiscard]] explicit operator bool() const noexcept { return handle_ != nullptr; }

    template <typename Fn>
    [[nodiscard]] Fn resolve(const char* name) const noexcept {
        if (handle_ == nullptr) {
            return nullptr;
        }
        return reinterpret_cast<Fn>(::GetProcAddress(handle_, name));
    }

private:
    HMODULE handle_{nullptr};
};

class UniquePdhQuery {
public:
    UniquePdhQuery() noexcept = default;
    explicit UniquePdhQuery(PDH_HQUERY handle) noexcept : handle_(handle) {}
    ~UniquePdhQuery() { reset(); }

    UniquePdhQuery(const UniquePdhQuery&) = delete;
    UniquePdhQuery& operator=(const UniquePdhQuery&) = delete;

    UniquePdhQuery(UniquePdhQuery&& other) noexcept
        : handle_(std::exchange(other.handle_, nullptr)) {}
    UniquePdhQuery& operator=(UniquePdhQuery&& other) noexcept {
        if (this != &other) {
            reset();
            handle_ = std::exchange(other.handle_, nullptr);
        }
        return *this;
    }

    void reset(PDH_HQUERY handle = nullptr) noexcept {
        if (handle_ != nullptr) {
            ::PdhCloseQuery(handle_);
        }
        handle_ = handle;
    }

    [[nodiscard]] PDH_HQUERY get() const noexcept { return handle_; }
    [[nodiscard]] explicit operator bool() const noexcept { return handle_ != nullptr; }

private:
    PDH_HQUERY handle_{nullptr};
};

void close_handle_if_valid(HANDLE& h) noexcept {
    if (h != nullptr) {
        ::CloseHandle(h);
        h = nullptr;
    }
}

[[nodiscard]] std::wstring expand_env_path(const wchar_t* raw_path) noexcept {
    wchar_t buf[MAX_PATH * 2]{};
    const DWORD len = ::ExpandEnvironmentStringsW(raw_path, buf, static_cast<DWORD>(std::size(buf)));
    if (len == 0 || len > std::size(buf)) {
        return {};
    }
    return std::wstring(buf);
}

[[nodiscard]] UniqueModule load_nvml_module() noexcept {
    const std::array<std::wstring, 3> candidates = {
        std::wstring(L"nvml.dll"),
        expand_env_path(L"%ProgramFiles%\\NVIDIA Corporation\\NVSMI\\nvml.dll"),
        expand_env_path(L"%SystemRoot%\\System32\\nvml.dll"),
    };
    for (const auto& path : candidates) {
        if (path.empty()) {
            continue;
        }
        if (HMODULE mod = ::LoadLibraryW(path.c_str()); mod != nullptr) {
            return UniqueModule(mod);
        }
    }
    return {};
}

[[nodiscard]] bool contains_icase(std::wstring_view haystack, std::wstring_view needle) noexcept {
    if (needle.empty() || haystack.size() < needle.size()) {
        return false;
    }
    auto it = std::search(
        haystack.begin(),
        haystack.end(),
        needle.begin(),
        needle.end(),
        [](wchar_t a, wchar_t b) {
            return std::towlower(a) == std::towlower(b);
        });
    return it != haystack.end();
}

template <typename ProcessInfo>
void collect_process_vram(
    NvmlDevice device,
    NvmlGetProcessesFn<ProcessInfo> fn,
    const std::unordered_set<unsigned int>& excluded_pids,
    std::unordered_map<unsigned int, unsigned long long>& per_pid_bytes) noexcept {
    if (fn == nullptr || excluded_pids.empty()) {
        return;
    }
    unsigned int count = 0;
    NvmlReturn status = fn(device, &count, nullptr);
    if (status != kNvmlErrorInsufficientSize || count == 0) {
        return;
    }

    std::vector<ProcessInfo> infos(count);
    status = fn(device, &count, infos.data());
    if (status == kNvmlErrorInsufficientSize && count > infos.size()) {
        infos.resize(count);
        status = fn(device, &count, infos.data());
    }
    if (status != kNvmlSuccess) {
        return;
    }

    const unsigned int limit = std::min<unsigned int>(count, static_cast<unsigned int>(infos.size()));
    for (unsigned int i = 0; i < limit; ++i) {
        const auto& info = infos[i];
        if (excluded_pids.contains(info.pid) && info.used_gpu_memory != kNvmlValueNotAvailable) {
            auto& slot = per_pid_bytes[info.pid];
            slot = std::max(slot, info.used_gpu_memory);
        }
    }
}

}  // namespace

struct VramMonitor::TelemetryState {
    enum class Backend {
        Unavailable,
        Nvml,
        Pdh,
    };

    Backend backend{Backend::Unavailable};

    // NVML state
    UniqueModule nvml_module;
    bool nvml_initialized{false};
    NvmlShutdownFn nvml_shutdown{nullptr};
    NvmlDeviceGetCountFn nvml_device_get_count{nullptr};
    NvmlDeviceGetHandleByIndexFn nvml_device_get_handle{nullptr};
    NvmlDeviceGetMemoryInfoFn nvml_device_get_memory_info{nullptr};
    NvmlGetProcessesFn<NvmlProcessInfoV2> nvml_compute_procs_v2{nullptr};
    NvmlGetProcessesFn<NvmlProcessInfoV1> nvml_compute_procs_v1{nullptr};
    NvmlGetProcessesFn<NvmlProcessInfoV2> nvml_graphics_procs_v2{nullptr};
    NvmlGetProcessesFn<NvmlProcessInfoV1> nvml_graphics_procs_v1{nullptr};

    // PDH state
    mutable std::mutex pdh_mu;
    UniquePdhQuery pdh_query;
    PDH_HCOUNTER pdh_counter{nullptr};

    TelemetryState() noexcept {
        if (try_init_nvml()) {
            backend = Backend::Nvml;
            return;
        }
        cleanup_nvml();
        if (try_init_pdh()) {
            backend = Backend::Pdh;
            return;
        }
        pdh_query.reset();
        pdh_counter = nullptr;
        backend = Backend::Unavailable;
    }

    ~TelemetryState() {
        cleanup_nvml();
    }

    TelemetryState(const TelemetryState&) = delete;
    TelemetryState& operator=(const TelemetryState&) = delete;

    [[nodiscard]] bool try_init_nvml() noexcept {
        nvml_module = load_nvml_module();
        if (!nvml_module) {
            return false;
        }

        auto init_fn = nvml_module.resolve<NvmlInitFn>("nvmlInit_v2");
        if (init_fn == nullptr) {
            init_fn = nvml_module.resolve<NvmlInitFn>("nvmlInit");
        }
        nvml_shutdown = nvml_module.resolve<NvmlShutdownFn>("nvmlShutdown");
        nvml_device_get_count = nvml_module.resolve<NvmlDeviceGetCountFn>("nvmlDeviceGetCount_v2");
        if (nvml_device_get_count == nullptr) {
            nvml_device_get_count = nvml_module.resolve<NvmlDeviceGetCountFn>("nvmlDeviceGetCount");
        }
        nvml_device_get_handle =
            nvml_module.resolve<NvmlDeviceGetHandleByIndexFn>("nvmlDeviceGetHandleByIndex_v2");
        if (nvml_device_get_handle == nullptr) {
            nvml_device_get_handle =
                nvml_module.resolve<NvmlDeviceGetHandleByIndexFn>("nvmlDeviceGetHandleByIndex");
        }
        nvml_device_get_memory_info =
            nvml_module.resolve<NvmlDeviceGetMemoryInfoFn>("nvmlDeviceGetMemoryInfo");

        if (init_fn == nullptr || nvml_shutdown == nullptr ||
            nvml_device_get_count == nullptr || nvml_device_get_handle == nullptr ||
            nvml_device_get_memory_info == nullptr) {
            return false;
        }

        nvml_compute_procs_v2 =
            nvml_module.resolve<NvmlGetProcessesFn<NvmlProcessInfoV2>>(
                "nvmlDeviceGetComputeRunningProcesses_v3");
        if (nvml_compute_procs_v2 == nullptr) {
            nvml_compute_procs_v2 =
                nvml_module.resolve<NvmlGetProcessesFn<NvmlProcessInfoV2>>(
                    "nvmlDeviceGetComputeRunningProcesses_v2");
        }
        if (nvml_compute_procs_v2 == nullptr) {
            nvml_compute_procs_v1 =
                nvml_module.resolve<NvmlGetProcessesFn<NvmlProcessInfoV1>>(
                    "nvmlDeviceGetComputeRunningProcesses");
        }

        nvml_graphics_procs_v2 =
            nvml_module.resolve<NvmlGetProcessesFn<NvmlProcessInfoV2>>(
                "nvmlDeviceGetGraphicsRunningProcesses_v3");
        if (nvml_graphics_procs_v2 == nullptr) {
            nvml_graphics_procs_v2 =
                nvml_module.resolve<NvmlGetProcessesFn<NvmlProcessInfoV2>>(
                    "nvmlDeviceGetGraphicsRunningProcesses_v2");
        }
        if (nvml_graphics_procs_v2 == nullptr) {
            nvml_graphics_procs_v1 =
                nvml_module.resolve<NvmlGetProcessesFn<NvmlProcessInfoV1>>(
                    "nvmlDeviceGetGraphicsRunningProcesses");
        }

        if (init_fn() != kNvmlSuccess) {
            return false;
        }
        nvml_initialized = true;

        unsigned int device_count = 0;
        if (nvml_device_get_count(&device_count) != kNvmlSuccess || device_count == 0) {
            return false;
        }
        return true;
    }

    void cleanup_nvml() noexcept {
        if (nvml_initialized && nvml_shutdown != nullptr) {
            nvml_shutdown();
        }
        nvml_initialized = false;
        nvml_module.reset();
    }

    [[nodiscard]] bool try_init_pdh() noexcept {
        PDH_HQUERY raw_query = nullptr;
        if (::PdhOpenQueryW(nullptr, 0, &raw_query) != ERROR_SUCCESS || raw_query == nullptr) {
            return false;
        }
        pdh_query.reset(raw_query);

        if (::PdhAddEnglishCounterW(
                pdh_query.get(),
                L"\\GPU Adapter Memory(*)\\Dedicated Usage",
                0,
                &pdh_counter) != ERROR_SUCCESS ||
            pdh_counter == nullptr) {
            return false;
        }

        if (::PdhCollectQueryData(pdh_query.get()) != ERROR_SUCCESS) {
            return false;
        }
        return true;
    }

    [[nodiscard]] std::uint64_t sample_nvml_mb(
        const std::unordered_set<unsigned int>& excluded_pids) const noexcept {
        unsigned int device_count = 0;
        if (nvml_device_get_count(&device_count) != kNvmlSuccess || device_count == 0) {
            return 0;
        }

        std::uint64_t total_external_bytes = 0;
        for (unsigned int i = 0; i < device_count; ++i) {
            NvmlDevice device = nullptr;
            if (nvml_device_get_handle(i, &device) != kNvmlSuccess || device == nullptr) {
                continue;
            }
            NvmlMemory mem{};
            if (nvml_device_get_memory_info(device, &mem) != kNvmlSuccess) {
                continue;
            }

            std::unordered_map<unsigned int, unsigned long long> excluded_bytes_by_pid;
            if (nvml_compute_procs_v2 != nullptr) {
                collect_process_vram(device, nvml_compute_procs_v2, excluded_pids, excluded_bytes_by_pid);
            } else if (nvml_compute_procs_v1 != nullptr) {
                collect_process_vram(device, nvml_compute_procs_v1, excluded_pids, excluded_bytes_by_pid);
            }

            if (nvml_graphics_procs_v2 != nullptr) {
                collect_process_vram(device, nvml_graphics_procs_v2, excluded_pids, excluded_bytes_by_pid);
            } else if (nvml_graphics_procs_v1 != nullptr) {
                collect_process_vram(device, nvml_graphics_procs_v1, excluded_pids, excluded_bytes_by_pid);
            }

            std::uint64_t excluded_sum = 0;
            for (const auto& [pid, bytes] : excluded_bytes_by_pid) {
                (void)pid;
                excluded_sum += bytes;
            }
            const std::uint64_t device_used = mem.used;
            const std::uint64_t external_used =
                (excluded_sum < device_used) ? (device_used - excluded_sum) : 0ULL;
            total_external_bytes += external_used;
        }

        return total_external_bytes / kBytesPerMb;
    }

    [[nodiscard]] std::uint64_t sample_pdh_mb() const noexcept {
        std::lock_guard<std::mutex> lock(pdh_mu);
        if (!pdh_query || pdh_counter == nullptr) {
            return 0;
        }
        if (::PdhCollectQueryData(pdh_query.get()) != ERROR_SUCCESS) {
            return 0;
        }

        DWORD buffer_size = 0;
        DWORD item_count = 0;
        PDH_STATUS status = ::PdhGetFormattedCounterArrayW(
            pdh_counter, PDH_FMT_LARGE, &buffer_size, &item_count, nullptr);
        if (status != static_cast<PDH_STATUS>(PDH_MORE_DATA) || buffer_size == 0) {
            return 0;
        }

        std::vector<std::byte> buffer(buffer_size);
        auto* items = reinterpret_cast<PDH_FMT_COUNTERVALUE_ITEM_W*>(buffer.data());
        status = ::PdhGetFormattedCounterArrayW(
            pdh_counter, PDH_FMT_LARGE, &buffer_size, &item_count, items);
        if (status != ERROR_SUCCESS) {
            return 0;
        }

        std::uint64_t total_bytes = 0;
        for (DWORD i = 0; i < item_count; ++i) {
            const auto cstatus = items[i].FmtValue.CStatus;
            if (cstatus != PDH_CSTATUS_VALID_DATA && cstatus != PDH_CSTATUS_NEW_DATA) {
                continue;
            }
            if (items[i].szName != nullptr) {
                const std::wstring_view name(items[i].szName);
                if (contains_icase(name, L"Microsoft Basic Render Driver") ||
                    contains_icase(name, L"BasicRender")) {
                    continue;
                }
            }
            if (items[i].FmtValue.largeValue > 0) {
                total_bytes += static_cast<std::uint64_t>(items[i].FmtValue.largeValue);
            }
        }
        return total_bytes / kBytesPerMb;
    }
};

VramMonitor::VramMonitor(
    std::uint64_t threshold_mb,
    VramSampleCallback on_sample,
    SamplerFn custom_sampler) noexcept
    : threshold_mb_(threshold_mb),
      on_sample_(std::move(on_sample)),
      custom_sampler_(std::move(custom_sampler)),
      telemetry_(custom_sampler_ ? nullptr : std::make_shared<TelemetryState>()) {}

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

void VramMonitor::set_excluded_pids(std::vector<std::uint32_t> pids) {
    std::lock_guard<std::mutex> lock(pids_mu_);
    excluded_pids_ = std::move(pids);
}

std::string_view VramMonitor::telemetry_backend() const noexcept {
    if (!telemetry_) {
        return "unavailable";
    }
    switch (telemetry_->backend) {
        case TelemetryState::Backend::Nvml:
            return "nvml";
        case TelemetryState::Backend::Pdh:
            return "pdh";
        case TelemetryState::Backend::Unavailable:
        default:
            return "unavailable";
    }
}

std::uint64_t VramMonitor::sample_used_mb() const noexcept {
    if (custom_sampler_) {
        return custom_sampler_();
    }
    if (!telemetry_) {
        return 0;
    }

    switch (telemetry_->backend) {
        case TelemetryState::Backend::Nvml: {
            std::unordered_set<unsigned int> excluded;
            excluded.insert(static_cast<unsigned int>(::GetCurrentProcessId()));
            {
                std::lock_guard<std::mutex> lock(pids_mu_);
                for (const std::uint32_t pid : excluded_pids_) {
                    excluded.insert(static_cast<unsigned int>(pid));
                }
            }
            return telemetry_->sample_nvml_mb(excluded);
        }
        case TelemetryState::Backend::Pdh:
            return telemetry_->sample_pdh_mb();
        case TelemetryState::Backend::Unavailable:
        default:
            return 0;
    }
}

std::uint64_t VramMonitor::last_sampled_mb() const noexcept {
    return last_sampled_mb_.load(std::memory_order_acquire);
}

void VramMonitor::set_threshold_mb(std::uint64_t threshold_mb) noexcept {
    threshold_mb_.store(threshold_mb, std::memory_order_relaxed);
}

std::uint64_t VramMonitor::threshold_mb() const noexcept {
    return threshold_mb_.load(std::memory_order_relaxed);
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
            on_sample_(used_mb, used_mb > threshold_mb_.load(std::memory_order_relaxed));
        }
    }
    running_.store(false, std::memory_order_release);
}

}  // namespace jarvis::guard

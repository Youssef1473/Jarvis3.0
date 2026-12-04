#include "jarvis/guard/process_watcher.hpp"

#include <nlohmann/json.hpp>
#include <wbemidl.h>
#include <wrl/client.h>

#include <algorithm>
#include <cwctype>
#include <fstream>
#include <mutex>
#include <utility>

namespace jarvis::guard {
namespace {

using Microsoft::WRL::ComPtr;

class ProcessEventSink final : public IWbemObjectSink {
public:
    ProcessEventSink(ProcessWatcher& owner, bool is_start) noexcept
        : owner_(owner), is_start_(is_start) {}

    ULONG STDMETHODCALLTYPE AddRef() override {
        return static_cast<ULONG>(ref_count_.fetch_add(1, std::memory_order_relaxed) + 1);
    }

    ULONG STDMETHODCALLTYPE Release() override {
        const ULONG next = static_cast<ULONG>(
            ref_count_.fetch_sub(1, std::memory_order_acq_rel) - 1);
        if (next == 0) {
            delete this;
        }
        return next;
    }

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppv) override {
        if (ppv == nullptr) {
            return E_POINTER;
        }
        if (riid == IID_IUnknown || riid == IID_IWbemObjectSink) {
            *ppv = static_cast<IWbemObjectSink*>(this);
            AddRef();
            return WBEM_S_NO_ERROR;
        }
        *ppv = nullptr;
        return E_NOINTERFACE;
    }

    HRESULT STDMETHODCALLTYPE Indicate(LONG count, IWbemClassObject** objects) override {
        for (LONG i = 0; i < count; ++i) {
            if (objects[i] == nullptr) {
                continue;
            }
            VARIANT v_name{};
            VARIANT v_pid{};
            VARIANT v_target{};
            ::VariantInit(&v_name);
            ::VariantInit(&v_pid);
            ::VariantInit(&v_target);

            bool extracted = false;
            std::uint32_t pid = 0;

            if (SUCCEEDED(objects[i]->Get(L"ProcessName", 0, &v_name, nullptr, nullptr)) &&
                v_name.vt == VT_BSTR && v_name.bstrVal != nullptr) {
                if (SUCCEEDED(objects[i]->Get(L"ProcessID", 0, &v_pid, nullptr, nullptr))) {
                    if (v_pid.vt == VT_I4 || v_pid.vt == VT_UI4) {
                        pid = static_cast<std::uint32_t>(v_pid.ulVal);
                    }
                }
                extracted = true;
            } else if (SUCCEEDED(objects[i]->Get(L"TargetInstance", 0, &v_target, nullptr, nullptr)) &&
                       v_target.vt == VT_UNKNOWN && v_target.punkVal != nullptr) {
                ComPtr<IWbemClassObject> target_obj;
                if (SUCCEEDED(v_target.punkVal->QueryInterface(IID_PPV_ARGS(&target_obj))) && target_obj) {
                    ::VariantClear(&v_name);
                    if (SUCCEEDED(target_obj->Get(L"Name", 0, &v_name, nullptr, nullptr)) &&
                        v_name.vt == VT_BSTR && v_name.bstrVal != nullptr) {
                        if (SUCCEEDED(target_obj->Get(L"ProcessId", 0, &v_pid, nullptr, nullptr))) {
                            if (v_pid.vt == VT_I4 || v_pid.vt == VT_UI4) {
                                pid = static_cast<std::uint32_t>(v_pid.ulVal);
                            }
                        }
                        extracted = true;
                    }
                }
            }

            if (extracted && v_name.vt == VT_BSTR && v_name.bstrVal != nullptr) {
                if (is_start_) {
                    owner_.notify_process_started(v_name.bstrVal, pid);
                } else {
                    owner_.notify_process_exited(v_name.bstrVal, pid);
                }
            }

            ::VariantClear(&v_name);
            ::VariantClear(&v_pid);
            ::VariantClear(&v_target);
        }
        return WBEM_S_NO_ERROR;
    }

    HRESULT STDMETHODCALLTYPE SetStatus(LONG, HRESULT, BSTR, IWbemClassObject*) override {
        return WBEM_S_NO_ERROR;
    }

private:
    ~ProcessEventSink() = default;

    ProcessWatcher& owner_;
    bool is_start_;
    std::atomic<LONG> ref_count_{1};
};

}  // namespace

ProcessWatcher::ProcessWatcher(ProcessEventCallback on_event) noexcept
    : on_event_(std::move(on_event)) {}

ProcessWatcher::~ProcessWatcher() {
    stop();
}

std::wstring ProcessWatcher::to_lower_ascii(std::wstring_view s) {
    std::wstring out;
    out.reserve(s.size());
    for (wchar_t ch : s) {
        out.push_back(static_cast<wchar_t>(std::towlower(ch)));
    }
    return out;
}

bool ProcessWatcher::load_watchlist(const std::filesystem::path& watchlist_json) {
    std::ifstream in(watchlist_json);
    if (!in.is_open()) {
        return false;
    }

    nlohmann::json doc;
    try {
        in >> doc;
    } catch (...) {
        return false;
    }

    std::unordered_set<std::wstring> next;
    const auto* arr = doc.contains("watchlist_executables") ? &doc["watchlist_executables"]
                    : (doc.contains("watchlist") ? &doc["watchlist"] : nullptr);
    if (arr != nullptr && arr->is_array()) {
        for (const auto& item : *arr) {
            if (!item.is_string()) {
                continue;
            }
            const std::string utf8 = item.get<std::string>();
            if (utf8.empty()) {
                continue;
            }
            const int wlen = ::MultiByteToWideChar(
                CP_UTF8, 0, utf8.data(), static_cast<int>(utf8.size()), nullptr, 0);
            if (wlen > 0) {
                std::wstring wide(static_cast<std::size_t>(wlen), L'\0');
                ::MultiByteToWideChar(
                    CP_UTF8, 0, utf8.data(), static_cast<int>(utf8.size()), wide.data(), wlen);
                next.insert(to_lower_ascii(wide));
            }
        }
    }

    GpuGuardConfig parsed_cfg{};
    if (doc.contains("vram_threshold_mb") && doc["vram_threshold_mb"].is_number_unsigned()) {
        const auto val = doc["vram_threshold_mb"].get<std::uint64_t>();
        if (val > 0) {
            parsed_cfg.vram_threshold_mb = val;
        }
    }
    if (doc.contains("vram_poll_hz") && doc["vram_poll_hz"].is_number()) {
        const double hz = doc["vram_poll_hz"].get<double>();
        if (hz > 0.0) {
            parsed_cfg.vram_poll_hz = hz;
        }
    }
    if (doc.contains("cooldown_seconds") && doc["cooldown_seconds"].is_number_unsigned()) {
        parsed_cfg.cooldown_seconds = doc["cooldown_seconds"].get<std::uint32_t>();
    }

    {
        std::unique_lock<std::shared_mutex> lock(watchlist_mu_);
        watchlist_ = std::move(next);
        gpu_guard_config_ = parsed_cfg;
    }
    return true;
}

bool ProcessWatcher::start() {
    if (running_.load(std::memory_order_acquire)) {
        return true;
    }

    stop_event_ = ::CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (stop_event_ == nullptr) {
        return false;
    }

    std::promise<bool> startup_promise;
    std::future<bool> startup_future = startup_promise.get_future();

    running_.store(true, std::memory_order_release);
    thread_ = std::jthread([this, p = std::move(startup_promise)]() mutable {
        wmi_thread_proc(std::move(p));
    });

    const bool started = startup_future.get();
    if (!started) {
        stop();
        return false;
    }
    return true;
}

void ProcessWatcher::stop() {
    if (stop_event_ != nullptr) {
        ::SetEvent(stop_event_);
    }
    if (thread_.joinable()) {
        thread_.join();
    }
    running_.store(false, std::memory_order_release);
    backend_mode_.store(BackendMode::Unavailable, std::memory_order_release);
    if (stop_event_ != nullptr) {
        ::CloseHandle(stop_event_);
        stop_event_ = nullptr;
    }
}

void ProcessWatcher::notify_process_started(std::wstring_view exe_name, std::uint32_t pid) {
    if (is_watchlisted(exe_name) && on_event_) {
        on_event_(true, exe_name, pid);
    }
}

void ProcessWatcher::notify_process_exited(std::wstring_view exe_name, std::uint32_t pid) {
    if (is_watchlisted(exe_name) && on_event_) {
        on_event_(false, exe_name, pid);
    }
}

bool ProcessWatcher::is_watchlisted(std::wstring_view exe_name) const {
    std::shared_lock<std::shared_mutex> lock(watchlist_mu_);
    return watchlist_.contains(to_lower_ascii(exe_name));
}

bool ProcessWatcher::is_running() const noexcept {
    return running_.load(std::memory_order_acquire);
}

std::size_t ProcessWatcher::watchlist_size() const {
    std::shared_lock<std::shared_mutex> lock(watchlist_mu_);
    return watchlist_.size();
}

std::string_view ProcessWatcher::backend_mode() const noexcept {
    switch (backend_mode_.load(std::memory_order_acquire)) {
    case BackendMode::WmiTrace:
        return "wmi_trace";
    case BackendMode::WmiInstancePolling:
        return "wmi_instance_polling";
    case BackendMode::Unavailable:
    default:
        return "unavailable";
    }
}

void ProcessWatcher::wmi_thread_proc(std::promise<bool> startup_promise) {
    bool promise_fulfilled = false;
    auto notify_startup = [&](bool ok) {
        if (!promise_fulfilled) {
            promise_fulfilled = true;
            startup_promise.set_value(ok);
        }
    };

    const HRESULT com_hr = ::CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    const bool com_initialized = SUCCEEDED(com_hr);
    const bool com_ok = com_initialized || com_hr == RPC_E_CHANGED_MODE;
    if (!com_ok) {
        backend_mode_.store(BackendMode::Unavailable, std::memory_order_release);
        running_.store(false, std::memory_order_release);
        notify_startup(false);
        return;
    }

    {
        ComPtr<IWbemLocator> locator;
        ComPtr<IWbemServices> services;
        ComPtr<IWbemObjectSink> start_sink;
        ComPtr<IWbemObjectSink> stop_sink;

        auto cleanup_com = [&]() {
            if (services) {
                if (start_sink) {
                    (void)services->CancelAsyncCall(start_sink.Get());
                }
                if (stop_sink) {
                    (void)services->CancelAsyncCall(stop_sink.Get());
                }
            }
            start_sink.Reset();
            stop_sink.Reset();
            services.Reset();
            locator.Reset();
        };

        const HRESULT loc_hr = ::CoCreateInstance(
            CLSID_WbemLocator, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&locator));
        if (FAILED(loc_hr) || !locator) {
            cleanup_com();
            notify_startup(false);
        } else {
            BSTR ns = ::SysAllocString(L"ROOT\\CIMV2");
            HRESULT conn_hr = E_OUTOFMEMORY;
            if (ns != nullptr) {
                conn_hr = locator->ConnectServer(
                    ns, nullptr, nullptr, nullptr, 0, nullptr, nullptr, &services);
                ::SysFreeString(ns);
            }

            if (FAILED(conn_hr) || !services) {
                cleanup_com();
                notify_startup(false);
            } else {
                const HRESULT proxy_hr = ::CoSetProxyBlanket(
                    services.Get(),
                    RPC_C_AUTHN_WINNT,
                    RPC_C_AUTHZ_NONE,
                    nullptr,
                    RPC_C_AUTHN_LEVEL_CALL,
                    RPC_C_IMP_LEVEL_IMPERSONATE,
                    nullptr,
                    EOAC_NONE);
                if (FAILED(proxy_hr)) {
                    cleanup_com();
                    notify_startup(false);
                } else {
                    start_sink.Attach(new ProcessEventSink(*this, true));
                    stop_sink.Attach(new ProcessEventSink(*this, false));

                    auto exec_pair = [&](const wchar_t* start_sql, const wchar_t* stop_sql,
                                         HRESULT& out_start_hr, HRESULT& out_stop_hr) {
                        BSTR wql = ::SysAllocString(L"WQL");
                        BSTR start_q = ::SysAllocString(start_sql);
                        BSTR stop_q = ::SysAllocString(stop_sql);
                        out_start_hr = (wql != nullptr && start_q != nullptr)
                                           ? services->ExecNotificationQueryAsync(
                                                 wql, start_q, 0, nullptr, start_sink.Get())
                                           : E_OUTOFMEMORY;
                        out_stop_hr = (wql != nullptr && stop_q != nullptr)
                                          ? services->ExecNotificationQueryAsync(
                                                wql, stop_q, 0, nullptr, stop_sink.Get())
                                          : E_OUTOFMEMORY;
                        if (wql != nullptr) ::SysFreeString(wql);
                        if (start_q != nullptr) ::SysFreeString(start_q);
                        if (stop_q != nullptr) ::SysFreeString(stop_q);
                    };

                    HRESULT start_hr = E_FAIL;
                    HRESULT stop_hr = E_FAIL;
                    exec_pair(
                        L"SELECT ProcessName, ProcessID FROM Win32_ProcessStartTrace",
                        L"SELECT ProcessName, ProcessID FROM Win32_ProcessStopTrace",
                        start_hr,
                        stop_hr);

                    bool subscribed = SUCCEEDED(start_hr) && SUCCEEDED(stop_hr);
                    if (subscribed) {
                        backend_mode_.store(BackendMode::WmiTrace, std::memory_order_release);
                    } else {
                        if (SUCCEEDED(start_hr)) {
                            (void)services->CancelAsyncCall(start_sink.Get());
                        }
                        if (SUCCEEDED(stop_hr)) {
                            (void)services->CancelAsyncCall(stop_sink.Get());
                        }

                        const bool access_denied =
                            (start_hr == WBEM_E_ACCESS_DENIED || stop_hr == WBEM_E_ACCESS_DENIED ||
                             start_hr == E_ACCESSDENIED || stop_hr == E_ACCESSDENIED);
                        if (access_denied) {
                            start_sink.Reset();
                            stop_sink.Reset();
                            start_sink.Attach(new ProcessEventSink(*this, true));
                            stop_sink.Attach(new ProcessEventSink(*this, false));

                            HRESULT fb_start_hr = E_FAIL;
                            HRESULT fb_stop_hr = E_FAIL;
                            exec_pair(
                                L"SELECT TargetInstance.Name, TargetInstance.ProcessId "
                                L"FROM __InstanceCreationEvent WITHIN 1 "
                                L"WHERE TargetInstance ISA 'Win32_Process'",
                                L"SELECT TargetInstance.Name, TargetInstance.ProcessId "
                                L"FROM __InstanceDeletionEvent WITHIN 1 "
                                L"WHERE TargetInstance ISA 'Win32_Process'",
                                fb_start_hr,
                                fb_stop_hr);

                            if (SUCCEEDED(fb_start_hr) && SUCCEEDED(fb_stop_hr)) {
                                subscribed = true;
                                backend_mode_.store(
                                    BackendMode::WmiInstancePolling, std::memory_order_release);
                            } else {
                                if (SUCCEEDED(fb_start_hr)) {
                                    (void)services->CancelAsyncCall(start_sink.Get());
                                }
                                if (SUCCEEDED(fb_stop_hr)) {
                                    (void)services->CancelAsyncCall(stop_sink.Get());
                                }
                            }
                        }
                    }

                    if (!subscribed) {
                        backend_mode_.store(BackendMode::Unavailable, std::memory_order_release);
                        cleanup_com();
                        notify_startup(false);
                    } else {
                        notify_startup(true);
                        // Wait event-driven until stop_event_ is signaled (zero polling).
                        ::WaitForSingleObject(stop_event_, INFINITE);
                        cleanup_com();
                    }
                }
            }
        }
    }

    if (com_initialized) {
        ::CoUninitialize();
    }
    backend_mode_.store(BackendMode::Unavailable, std::memory_order_release);
    running_.store(false, std::memory_order_release);
}

GpuGuardConfig ProcessWatcher::gpu_guard_config() const {
    std::shared_lock<std::shared_mutex> lock(watchlist_mu_);
    return gpu_guard_config_;
}

}  // namespace jarvis::guard

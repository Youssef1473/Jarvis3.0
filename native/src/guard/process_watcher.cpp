#include "jarvis/guard/process_watcher.hpp"

#include <nlohmann/json.hpp>
#include <wbemidl.h>
#include <wrl/client.h>

#include <algorithm>
#include <cwctype>
#include <fstream>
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
            ::VariantInit(&v_name);
            ::VariantInit(&v_pid);

            if (SUCCEEDED(objects[i]->Get(L"ProcessName", 0, &v_name, nullptr, nullptr)) &&
                v_name.vt == VT_BSTR && v_name.bstrVal != nullptr) {
                std::uint32_t pid = 0;
                if (SUCCEEDED(objects[i]->Get(L"ProcessID", 0, &v_pid, nullptr, nullptr))) {
                    if (v_pid.vt == VT_I4 || v_pid.vt == VT_UI4) {
                        pid = static_cast<std::uint32_t>(v_pid.ulVal);
                    }
                }
                if (is_start_) {
                    owner_.notify_process_started(v_name.bstrVal, pid);
                } else {
                    owner_.notify_process_exited(v_name.bstrVal, pid);
                }
            }

            ::VariantClear(&v_name);
            ::VariantClear(&v_pid);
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

    watchlist_ = std::move(next);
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

    running_.store(true, std::memory_order_release);
    thread_ = std::jthread([this]() { wmi_thread_proc(); });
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
    return watchlist_.contains(to_lower_ascii(exe_name));
}

bool ProcessWatcher::is_running() const noexcept {
    return running_.load(std::memory_order_acquire);
}

std::size_t ProcessWatcher::watchlist_size() const noexcept {
    return watchlist_.size();
}

void ProcessWatcher::wmi_thread_proc() {
    const HRESULT com_hr = ::CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    const bool com_ok = SUCCEEDED(com_hr) || com_hr == RPC_E_CHANGED_MODE;
    if (!com_ok) {
        running_.store(false, std::memory_order_release);
        return;
    }

    ComPtr<IWbemLocator> locator;
    ComPtr<IWbemServices> services;
    if (SUCCEEDED(::CoCreateInstance(
            CLSID_WbemLocator, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&locator)))) {
        BSTR ns = ::SysAllocString(L"ROOT\\CIMV2");
        if (ns != nullptr) {
            if (SUCCEEDED(locator->ConnectServer(ns, nullptr, nullptr, nullptr, 0, nullptr, nullptr, &services))) {
                (void)::CoSetProxyBlanket(
                    services.Get(),
                    RPC_C_AUTHN_WINNT,
                    RPC_C_AUTHZ_NONE,
                    nullptr,
                    RPC_C_AUTHN_LEVEL_CALL,
                    RPC_C_IMP_LEVEL_IMPERSONATE,
                    nullptr,
                    EOAC_NONE);
            }
            ::SysFreeString(ns);
        }
    }

    ComPtr<IWbemObjectSink> start_sink;
    ComPtr<IWbemObjectSink> stop_sink;
    if (services) {
        start_sink.Attach(new ProcessEventSink(*this, true));
        stop_sink.Attach(new ProcessEventSink(*this, false));

        BSTR wql = ::SysAllocString(L"WQL");
        BSTR start_q = ::SysAllocString(L"SELECT ProcessName, ProcessID FROM Win32_ProcessStartTrace");
        BSTR stop_q = ::SysAllocString(L"SELECT ProcessName, ProcessID FROM Win32_ProcessStopTrace");

        if (wql != nullptr && start_q != nullptr) {
            (void)services->ExecNotificationQueryAsync(wql, start_q, 0, nullptr, start_sink.Get());
        }
        if (wql != nullptr && stop_q != nullptr) {
            (void)services->ExecNotificationQueryAsync(wql, stop_q, 0, nullptr, stop_sink.Get());
        }

        if (wql != nullptr) ::SysFreeString(wql);
        if (start_q != nullptr) ::SysFreeString(start_q);
        if (stop_q != nullptr) ::SysFreeString(stop_q);
    }

    // Wait event-driven until stop_event_ is signaled (zero polling).
    ::WaitForSingleObject(stop_event_, INFINITE);

    if (services) {
        if (start_sink) (void)services->CancelAsyncCall(start_sink.Get());
        if (stop_sink) (void)services->CancelAsyncCall(stop_sink.Get());
    }

    if (SUCCEEDED(com_hr)) {
        ::CoUninitialize();
    }
    running_.store(false, std::memory_order_release);
}

}  // namespace jarvis::guard

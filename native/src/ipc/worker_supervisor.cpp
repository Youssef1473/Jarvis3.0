#include "jarvis/ipc/worker_supervisor.hpp"

#include <algorithm>
#include <utility>

namespace jarvis::ipc {
namespace {

void close_handle_if_valid(HANDLE& h) noexcept {
    if (h != nullptr && h != INVALID_HANDLE_VALUE) {
        ::CloseHandle(h);
        h = nullptr;
    }
}

}  // namespace

WorkerSupervisor::WorkerSupervisor(WorkerLaunchConfig config) noexcept
    : config_(std::move(config)) {}

WorkerSupervisor::~WorkerSupervisor() {
    shutdown();
}

std::filesystem::path WorkerSupervisor::resolve_python_path() const {
    std::error_code ec;
    if (std::filesystem::exists(config_.python_executable, ec)) {
        return std::filesystem::weakly_canonical(config_.python_executable, ec);
    }

    // Fallback: search PATH for python.exe so lpApplicationName is always explicit.
    std::wstring buf(MAX_PATH, L'\0');
    const DWORD len = ::SearchPathW(
        nullptr,
        config_.python_executable.filename().c_str(),
        nullptr,
        static_cast<DWORD>(buf.size()),
        buf.data(),
        nullptr);
    if (len > 0 && len < buf.size()) {
        buf.resize(len);
        return std::filesystem::path(buf);
    }
    return config_.python_executable;
}

bool WorkerSupervisor::launch() {
    if (running_.load(std::memory_order_acquire)) {
        return true;
    }

    job_handle_ = ::CreateJobObjectW(nullptr, nullptr);
    if (job_handle_ == nullptr) {
        return false;
    }

    JOBOBJECT_EXTENDED_LIMIT_INFORMATION job_limits{};
    job_limits.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
    if (!::SetInformationJobObject(
            job_handle_,
            JobObjectExtendedLimitInformation,
            &job_limits,
            sizeof(job_limits))) {
        close_handle_if_valid(job_handle_);
        return false;
    }

    stop_event_ = ::CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (stop_event_ == nullptr) {
        close_handle_if_valid(job_handle_);
        return false;
    }

    running_.store(true, std::memory_order_release);
    thread_ = std::jthread([this]() { supervisor_thread_proc(); });
    return true;
}

void WorkerSupervisor::shutdown() {
    if (stop_event_ != nullptr) {
        ::SetEvent(stop_event_);
    }
    if (thread_.joinable()) {
        thread_.join();
    }
    running_.store(false, std::memory_order_release);
    close_handle_if_valid(job_handle_);
    close_handle_if_valid(stop_event_);
}

bool WorkerSupervisor::is_running() const noexcept {
    return running_.load(std::memory_order_acquire);
}

std::uint64_t WorkerSupervisor::restart_count() const noexcept {
    return restart_count_.load(std::memory_order_acquire);
}

bool WorkerSupervisor::spawn_worker(HANDLE& out_process) {
    out_process = nullptr;

    const std::filesystem::path resolved_python = resolve_python_path();
    std::wstring cmd_line =
        L"\"" + resolved_python.wstring() + L"\" -m " + config_.module_name;

    STARTUPINFOW si{};
    si.cb = sizeof(si);
    PROCESS_INFORMATION pi{};

    const BOOL created = ::CreateProcessW(
        resolved_python.c_str(),
        cmd_line.data(),
        nullptr,
        nullptr,
        FALSE,
        CREATE_NO_WINDOW | CREATE_SUSPENDED,
        nullptr,
        config_.working_directory.empty() ? nullptr : config_.working_directory.c_str(),
        &si,
        &pi);
    if (!created) {
        return false;
    }

    if (!::AssignProcessToJobObject(job_handle_, pi.hProcess)) {
        ::TerminateProcess(pi.hProcess, 1);
        ::CloseHandle(pi.hThread);
        ::CloseHandle(pi.hProcess);
        return false;
    }

    ::ResumeThread(pi.hThread);
    ::CloseHandle(pi.hThread);
    out_process = pi.hProcess;
    return true;
}

void WorkerSupervisor::supervisor_thread_proc() {
    std::uint32_t backoff_ms = config_.initial_backoff_ms;

    while (true) {
        if (::WaitForSingleObject(stop_event_, 0) == WAIT_OBJECT_0) {
            break;
        }

        HANDLE worker_proc = nullptr;
        if (!spawn_worker(worker_proc)) {
            const DWORD wait_res = ::WaitForSingleObject(stop_event_, backoff_ms);
            if (wait_res == WAIT_OBJECT_0) {
                break;
            }
            backoff_ms = std::min(backoff_ms * 2, config_.max_backoff_ms);
            restart_count_.fetch_add(1, std::memory_order_release);
            continue;
        }

        backoff_ms = config_.initial_backoff_ms;
        const HANDLE handles[2] = {stop_event_, worker_proc};
        const DWORD wait_res = ::WaitForMultipleObjects(2, handles, FALSE, INFINITE);

        if (wait_res == WAIT_OBJECT_0) {
            ::TerminateProcess(worker_proc, 0);
            ::WaitForSingleObject(worker_proc, 2000);
            ::CloseHandle(worker_proc);
            break;
        }

        ::CloseHandle(worker_proc);
        restart_count_.fetch_add(1, std::memory_order_release);

        if (::WaitForSingleObject(stop_event_, backoff_ms) == WAIT_OBJECT_0) {
            break;
        }
        backoff_ms = std::min(backoff_ms * 2, config_.max_backoff_ms);
    }

    running_.store(false, std::memory_order_release);
}

}  // namespace jarvis::ipc

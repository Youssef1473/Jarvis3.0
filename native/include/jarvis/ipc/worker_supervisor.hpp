#pragma once

#include <atomic>
#include <cstdint>
#include <filesystem>
#include <string>
#include <thread>

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

namespace jarvis::ipc {

struct WorkerLaunchConfig {
    std::filesystem::path python_executable{L"brain\\.venv\\Scripts\\python.exe"};
    std::filesystem::path working_directory{L"brain"};
    std::wstring module_name{L"jarvis_brain.main"};
    std::uint32_t initial_backoff_ms{500};
    std::uint32_t max_backoff_ms{15000};
};

/// Spawns jarvis_brain via CreateProcessW with explicit lpApplicationName inside a
/// Win32 Job Object (JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE), monitors process exit,
/// and auto-restarts with bounded exponential backoff.
class WorkerSupervisor {
public:
    explicit WorkerSupervisor(WorkerLaunchConfig config = {}) noexcept;
    ~WorkerSupervisor();

    WorkerSupervisor(const WorkerSupervisor&) = delete;
    WorkerSupervisor& operator=(const WorkerSupervisor&) = delete;

    [[nodiscard]] bool launch();
    void shutdown();

    [[nodiscard]] bool is_running() const noexcept;
    [[nodiscard]] std::uint64_t restart_count() const noexcept;

private:
    void supervisor_thread_proc();
    [[nodiscard]] bool spawn_worker(HANDLE& out_process);
    [[nodiscard]] std::filesystem::path resolve_python_path() const;

    WorkerLaunchConfig config_;
    HANDLE job_handle_{nullptr};
    HANDLE stop_event_{nullptr};
    std::jthread thread_;
    std::atomic<bool> running_{false};
    std::atomic<std::uint64_t> restart_count_{0};
};

}  // namespace jarvis::ipc

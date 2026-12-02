#pragma once

#include <cstddef>
#include <cstdint>

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

namespace jarvis::security {

/// Win32 Job Object (KILL_ON_JOB_CLOSE + per-process RAM limit + timeout).
class JobSandbox {
public:
    JobSandbox() noexcept = default;
    ~JobSandbox();

    JobSandbox(const JobSandbox&) = delete;
    JobSandbox& operator=(const JobSandbox&) = delete;

    [[nodiscard]] bool configure(std::size_t memory_limit_mb = 512);
    [[nodiscard]] bool assign(HANDLE process_handle) const noexcept;
    void close() noexcept;

    [[nodiscard]] HANDLE handle() const noexcept { return job_handle_; }

private:
    HANDLE job_handle_{nullptr};
};

}  // namespace jarvis::security

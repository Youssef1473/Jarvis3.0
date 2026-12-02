#include "jarvis/security/job_sandbox.hpp"

namespace jarvis::security {

JobSandbox::~JobSandbox() {
    close();
}

bool JobSandbox::configure(std::size_t memory_limit_mb) {
    close();

    job_handle_ = ::CreateJobObjectW(nullptr, nullptr);
    if (job_handle_ == nullptr) {
        return false;
    }

    JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits{};
    limits.BasicLimitInformation.LimitFlags =
        JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE | JOB_OBJECT_LIMIT_PROCESS_MEMORY;
    limits.ProcessMemoryLimit = memory_limit_mb * 1024ULL * 1024ULL;

    if (!::SetInformationJobObject(
            job_handle_,
            JobObjectExtendedLimitInformation,
            &limits,
            sizeof(limits))) {
        close();
        return false;
    }

    return true;
}

bool JobSandbox::assign(HANDLE process_handle) const noexcept {
    if (job_handle_ == nullptr || process_handle == nullptr) {
        return false;
    }
    return ::AssignProcessToJobObject(job_handle_, process_handle) != FALSE;
}

void JobSandbox::close() noexcept {
    if (job_handle_ != nullptr) {
        ::CloseHandle(job_handle_);
        job_handle_ = nullptr;
    }
}

}  // namespace jarvis::security

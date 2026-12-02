#include "jarvis/ipc/ollama_supervisor.hpp"

#include <winsock2.h>
#include <ws2tcpip.h>

#include <cstdlib>
#include <string>

namespace jarvis::ipc {
namespace {

void close_handle_if_valid(HANDLE& h) noexcept {
    if (h != nullptr && h != INVALID_HANDLE_VALUE) {
        ::CloseHandle(h);
        h = nullptr;
    }
}

}  // namespace

OllamaSupervisor::~OllamaSupervisor() {
    shutdown();
}

bool OllamaSupervisor::is_server_listening() noexcept {
    WSADATA wsa{};
    if (::WSAStartup(MAKEWORD(2, 2), &wsa) != 0) {
        return false;
    }

    bool listening = false;
    SOCKET sock = ::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (sock != INVALID_SOCKET) {
        sockaddr_in addr{};
        addr.sin_family = AF_INET;
        addr.sin_port = htons(11434);
        if (::inet_pton(AF_INET, "127.0.0.1", &addr.sin_addr) == 1) {
            if (::connect(sock, reinterpret_cast<const sockaddr*>(&addr), sizeof(addr)) == 0) {
                listening = true;
            }
        }
        ::closesocket(sock);
    }

    ::WSACleanup();
    return listening;
}

std::filesystem::path OllamaSupervisor::resolve_ollama_path() {
    std::wstring buf(MAX_PATH, L'\0');
    const DWORD len = ::SearchPathW(
        nullptr,
        L"ollama.exe",
        nullptr,
        static_cast<DWORD>(buf.size()),
        buf.data(),
        nullptr);
    if (len > 0 && len < buf.size()) {
        buf.resize(len);
        return std::filesystem::path(buf);
    }

    wchar_t* local_app_data = nullptr;
    std::size_t env_len = 0;
    if (_wdupenv_s(&local_app_data, &env_len, L"LOCALAPPDATA") == 0 && local_app_data != nullptr) {
        std::filesystem::path candidate =
            std::filesystem::path(local_app_data) / L"Programs" / L"Ollama" / L"ollama.exe";
        std::free(local_app_data);
        std::error_code ec;
        if (std::filesystem::exists(candidate, ec)) {
            return candidate;
        }
    }

    return {};
}

bool OllamaSupervisor::start() {
    if (owns_process_ && process_handle_ != nullptr) {
        return true;
    }
    if (is_server_listening()) {
        owns_process_ = false;
        return true;
    }

    const std::filesystem::path ollama_exe = resolve_ollama_path();
    if (ollama_exe.empty()) {
        return false;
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

    std::wstring cmd_line = L"\"" + ollama_exe.wstring() + L"\" serve";
    STARTUPINFOW si{};
    si.cb = sizeof(si);
    PROCESS_INFORMATION pi{};

    const BOOL created = ::CreateProcessW(
        ollama_exe.c_str(),
        cmd_line.data(),
        nullptr,
        nullptr,
        FALSE,
        CREATE_NO_WINDOW | CREATE_SUSPENDED,
        nullptr,
        nullptr,
        &si,
        &pi);
    if (!created) {
        close_handle_if_valid(job_handle_);
        return false;
    }

    if (!::AssignProcessToJobObject(job_handle_, pi.hProcess)) {
        ::TerminateProcess(pi.hProcess, 1);
        ::CloseHandle(pi.hThread);
        ::CloseHandle(pi.hProcess);
        close_handle_if_valid(job_handle_);
        return false;
    }

    ::ResumeThread(pi.hThread);
    ::CloseHandle(pi.hThread);
    process_handle_ = pi.hProcess;
    owns_process_ = true;
    return true;
}

void OllamaSupervisor::shutdown() {
    if (owns_process_ && job_handle_ != nullptr) {
        ::TerminateJobObject(job_handle_, 0);
    }
    close_handle_if_valid(process_handle_);
    close_handle_if_valid(job_handle_);
    owns_process_ = false;
}

}  // namespace jarvis::ipc

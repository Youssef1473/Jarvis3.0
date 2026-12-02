#pragma once

#include <filesystem>

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

namespace jarvis::ipc {

/// Ensures an Ollama server is available on 127.0.0.1:11434 during Jarvis lifetime.
/// If not already running, spawns `ollama serve` headlessly inside a Win32 Job Object
/// (JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE) and terminates it on shutdown().
class OllamaSupervisor {
public:
    OllamaSupervisor() noexcept = default;
    ~OllamaSupervisor();

    OllamaSupervisor(const OllamaSupervisor&) = delete;
    OllamaSupervisor& operator=(const OllamaSupervisor&) = delete;

    [[nodiscard]] bool start();
    void shutdown();

    [[nodiscard]] bool owns_process() const noexcept { return owns_process_; }

private:
    [[nodiscard]] static bool is_server_listening() noexcept;
    [[nodiscard]] static std::filesystem::path resolve_ollama_path();

    HANDLE job_handle_{nullptr};
    HANDLE process_handle_{nullptr};
    bool owns_process_{false};
};

}  // namespace jarvis::ipc

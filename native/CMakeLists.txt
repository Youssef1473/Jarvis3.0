cmake_minimum_required(VERSION 3.26)

include(FetchContent)

set(CMAKE_AUTOUIC OFF)
set(CMAKE_AUTOMOC ON)
set(CMAKE_AUTORCC ON)

find_package(Qt6 6.7 REQUIRED COMPONENTS Core Gui Widgets)
qt_standard_project_setup()

option(JARVIS_FETCH_ONNXRUNTIME "Download prebuilt ONNX Runtime if not found locally" OFF)
set(ONNXRUNTIME_ROOT "" CACHE PATH "Path to prebuilt ONNX Runtime root (include/ and lib/)")
if(NOT ONNXRUNTIME_ROOT AND DEFINED ENV{ONNXRUNTIME_ROOT})
    set(ONNXRUNTIME_ROOT "$ENV{ONNXRUNTIME_ROOT}")
endif()

set(JARVIS_ORT_FOUND FALSE)
set(JARVIS_ORT_TARGET "")
set(JARVIS_ORT_INCLUDE_DIR "")
set(JARVIS_ORT_LIB "")
set(JARVIS_ORT_DLL "")

if(ONNXRUNTIME_ROOT AND EXISTS "${ONNXRUNTIME_ROOT}/include/onnxruntime_cxx_api.h")
    find_library(JARVIS_ORT_LIB
        NAMES onnxruntime
        PATHS "${ONNXRUNTIME_ROOT}/lib" "${ONNXRUNTIME_ROOT}/lib64"
        NO_DEFAULT_PATH
    )
    if(JARVIS_ORT_LIB)
        set(JARVIS_ORT_FOUND TRUE)
        set(JARVIS_ORT_INCLUDE_DIR "${ONNXRUNTIME_ROOT}/include")
        if(EXISTS "${ONNXRUNTIME_ROOT}/lib/onnxruntime.dll")
            set(JARVIS_ORT_DLL "${ONNXRUNTIME_ROOT}/lib/onnxruntime.dll")
        elseif(EXISTS "${ONNXRUNTIME_ROOT}/bin/onnxruntime.dll")
            set(JARVIS_ORT_DLL "${ONNXRUNTIME_ROOT}/bin/onnxruntime.dll")
        endif()
    endif()
endif()

if(NOT JARVIS_ORT_FOUND)
    if(MSVC AND DEFINED onnxruntime_DIR AND onnxruntime_DIR MATCHES "msys64|mingw|ucrt64|clang64")
        unset(onnxruntime_DIR CACHE)
    endif()
    find_package(onnxruntime CONFIG QUIET)
    if(MSVC AND DEFINED onnxruntime_DIR AND onnxruntime_DIR MATCHES "msys64|mingw|ucrt64|clang64")
        message(STATUS "Ignoring incompatible MSYS2/MinGW onnxruntime at ${onnxruntime_DIR} for MSVC build")
    elseif(TARGET onnxruntime::onnxruntime)
        set(JARVIS_ORT_FOUND TRUE)
        set(JARVIS_ORT_TARGET onnxruntime::onnxruntime)
    elseif(TARGET onnxruntime)
        set(JARVIS_ORT_FOUND TRUE)
        set(JARVIS_ORT_TARGET onnxruntime)
    endif()
endif()

if(NOT JARVIS_ORT_FOUND AND JARVIS_FETCH_ONNXRUNTIME)
    FetchContent_Declare(
        onnxruntime_prebuilt
        URL https://github.com/microsoft/onnxruntime/releases/download/v1.19.2/onnxruntime-win-x64-1.19.2.zip
        DOWNLOAD_EXTRACT_TIMESTAMP TRUE
    )
    FetchContent_MakeAvailable(onnxruntime_prebuilt)
    if(EXISTS "${onnxruntime_prebuilt_SOURCE_DIR}/include/onnxruntime_cxx_api.h" AND
       EXISTS "${onnxruntime_prebuilt_SOURCE_DIR}/lib/onnxruntime.lib")
        set(JARVIS_ORT_FOUND TRUE)
        set(JARVIS_ORT_INCLUDE_DIR "${onnxruntime_prebuilt_SOURCE_DIR}/include")
        set(JARVIS_ORT_LIB "${onnxruntime_prebuilt_SOURCE_DIR}/lib/onnxruntime.lib")
        if(EXISTS "${onnxruntime_prebuilt_SOURCE_DIR}/lib/onnxruntime.dll")
            set(JARVIS_ORT_DLL "${onnxruntime_prebuilt_SOURCE_DIR}/lib/onnxruntime.dll")
        endif()
    endif()
endif()

FetchContent_Declare(
    nlohmann_json
    GIT_REPOSITORY https://github.com/nlohmann/json.git
    GIT_TAG v3.11.3
    GIT_SHALLOW TRUE
)
set(JSON_BuildTests OFF CACHE BOOL "" FORCE)
FetchContent_MakeAvailable(nlohmann_json)

FetchContent_Declare(
    Catch2
    GIT_REPOSITORY https://github.com/catchorg/Catch2.git
    GIT_TAG v3.7.1
    GIT_SHALLOW TRUE
)
FetchContent_MakeAvailable(Catch2)

add_library(jarvis_core_lib STATIC
    src/audio/wasapi_capture.cpp
    src/audio/wasapi_render.cpp
    src/audio/wasapi_volume.cpp
    src/audio/vad_wakeword.cpp
    src/audio/barge_in_controller.cpp
    src/ipc/named_pipe_server.cpp
    src/ipc/ollama_supervisor.cpp
    src/ipc/worker_supervisor.cpp
    src/guard/gpu_guard.cpp
    src/guard/process_watcher.cpp
    src/guard/vram_monitor.cpp
    src/security/policy_engine.cpp
    src/security/job_sandbox.cpp
    src/security/process_launcher.cpp
    src/system/app_paths.cpp
    src/system/everything_ipc.cpp
    src/vision/dxgi_capture.cpp
    src/vision/privacy_filter.cpp
    src/vision/winrt_ocr.cpp
    src/ui/main_window.cpp
    src/ui/transcript_panel.cpp
    src/ui/confirmation_card.cpp
    src/ui/memory_editor_tab.cpp
    src/ui/audit_log_tab.cpp
    src/app_controller.cpp
    include/jarvis/app_controller.hpp
    include/jarvis/ui/main_window.hpp
    include/jarvis/ui/transcript_panel.hpp
    include/jarvis/ui/confirmation_card.hpp
    include/jarvis/ui/memory_editor_tab.hpp
    include/jarvis/ui/audit_log_tab.hpp
)
target_include_directories(jarvis_core_lib PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}/include
)
target_compile_features(jarvis_core_lib PUBLIC cxx_std_20)
target_compile_definitions(jarvis_core_lib PUBLIC QT_NO_KEYWORDS NOMINMAX)
if(JARVIS_ORT_FOUND)
    target_compile_definitions(jarvis_core_lib PUBLIC JARVIS_ONNXRUNTIME_ENABLED=1)
    if(JARVIS_ORT_TARGET)
        target_link_libraries(jarvis_core_lib PUBLIC ${JARVIS_ORT_TARGET})
    else()
        target_include_directories(jarvis_core_lib PUBLIC "${JARVIS_ORT_INCLUDE_DIR}")
        target_link_libraries(jarvis_core_lib PUBLIC "${JARVIS_ORT_LIB}")
    endif()
    message(STATUS "ONNX Runtime enabled for VadWakeword")
else()
    target_compile_definitions(jarvis_core_lib PUBLIC JARVIS_ONNXRUNTIME_ENABLED=0)
    message(STATUS "ONNX Runtime not found; VadWakeword will use degraded energy-gate fallback (set -DONNXRUNTIME_ROOT=... or -DJARVIS_FETCH_ONNXRUNTIME=ON)")
endif()
if(MSVC)
    target_compile_options(jarvis_core_lib PUBLIC /await:strict)
endif()
target_link_libraries(jarvis_core_lib PUBLIC
    Qt6::Core
    Qt6::Gui
    Qt6::Widgets
    nlohmann_json::nlohmann_json
    ole32
    oleaut32
    avrt
    mmdevapi
    user32
    d3d11
    dxgi
    dwmapi
    pdh
    wbemuuid
    windowsapp
    ws2_32
)

add_executable(jarvis_core WIN32
    src/main.cpp
    resources/resources.qrc
)
target_link_libraries(jarvis_core PRIVATE jarvis_core_lib)
set_target_properties(jarvis_core PROPERTIES
    OUTPUT_NAME "jarvis_core"
)
add_custom_command(TARGET jarvis_core POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E copy_if_different
        $<TARGET_FILE:Qt6::Core>
        $<TARGET_FILE:Qt6::Gui>
        $<TARGET_FILE:Qt6::Widgets>
        $<TARGET_FILE_DIR:jarvis_core>
    COMMAND ${CMAKE_COMMAND} -E make_directory
        $<TARGET_FILE_DIR:jarvis_core>/platforms
    COMMAND ${CMAKE_COMMAND} -E copy_if_different
        $<TARGET_FILE:Qt6::QWindowsIntegrationPlugin>
        $<TARGET_FILE_DIR:jarvis_core>/platforms
    COMMENT "Deploying minimal Qt6 runtime DLLs and qwindows plugin"
)
if(JARVIS_ORT_DLL AND EXISTS "${JARVIS_ORT_DLL}")
    add_custom_command(TARGET jarvis_core POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
            "${JARVIS_ORT_DLL}"
            $<TARGET_FILE_DIR:jarvis_core>
        COMMENT "Deploying onnxruntime.dll"
    )
endif()

add_executable(phase1_spsc_alloc_test
    tests/phase1_spsc_alloc_test.cpp
)
target_link_libraries(phase1_spsc_alloc_test PRIVATE
    jarvis_core_lib
    Catch2::Catch2WithMain
)
add_test(NAME phase1_spsc_alloc_test COMMAND phase1_spsc_alloc_test)

add_executable(phase1_barge_in_bench
    tests/phase1_barge_in_bench.cpp
)
target_link_libraries(phase1_barge_in_bench PRIVATE
    jarvis_core_lib
    Catch2::Catch2WithMain
)
add_test(NAME phase1_barge_in_bench COMMAND phase1_barge_in_bench)

add_executable(phase1_dual_pipe_roundtrip_test
    tests/phase1_dual_pipe_roundtrip_test.cpp
)
target_link_libraries(phase1_dual_pipe_roundtrip_test PRIVATE
    jarvis_core_lib
    Catch2::Catch2WithMain
)
add_test(NAME phase1_dual_pipe_roundtrip_test COMMAND phase1_dual_pipe_roundtrip_test)

add_executable(phase2_gpu_guard_test
    tests/phase2_gpu_guard_test.cpp
)
target_link_libraries(phase2_gpu_guard_test PRIVATE
    jarvis_core_lib
    Catch2::Catch2WithMain
)
add_test(NAME phase2_gpu_guard_test COMMAND phase2_gpu_guard_test)

add_executable(dirty_window_helper WIN32
    tests/dirty_window_helper.cpp
)

add_executable(phase3_policy_fuzz_test
    tests/phase3_policy_fuzz_test.cpp
)
target_link_libraries(phase3_policy_fuzz_test PRIVATE
    jarvis_core_lib
    Catch2::Catch2WithMain
)
add_dependencies(phase3_policy_fuzz_test dirty_window_helper)
add_test(NAME phase3_policy_fuzz_test COMMAND phase3_policy_fuzz_test)

add_executable(phase5_dxgi_bench
    tests/phase5_dxgi_bench.cpp
)
target_link_libraries(phase5_dxgi_bench PRIVATE
    jarvis_core_lib
    Catch2::Catch2WithMain
)
add_test(NAME phase5_dxgi_bench COMMAND phase5_dxgi_bench)

add_executable(phase5_ui_test
    tests/phase5_ui_test.cpp
)
target_link_libraries(phase5_ui_test PRIVATE
    jarvis_core_lib
    Catch2::Catch2WithMain
)
add_test(NAME phase5_ui_test COMMAND phase5_ui_test)

set_tests_properties(
    phase1_spsc_alloc_test
    phase1_barge_in_bench
    phase1_dual_pipe_roundtrip_test
    phase2_gpu_guard_test
    phase3_policy_fuzz_test
    phase5_dxgi_bench
    phase5_ui_test
    PROPERTIES WORKING_DIRECTORY "${CMAKE_SOURCE_DIR}"
)

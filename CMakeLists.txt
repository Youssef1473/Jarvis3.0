cmake_minimum_required(VERSION 3.26)
project(jarvis VERSION 0.1.0 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_AUTOUIC OFF)

add_compile_definitions(QT_NO_KEYWORDS)

if(MSVC)
    add_compile_options(/W4 /permissive- /utf-8)
    add_compile_options(
        $<$<CONFIG:Release>:/O2>
        $<$<CONFIG:Release>:/Ob3>
        $<$<CONFIG:Release>:/Oi>
        $<$<CONFIG:Release>:/arch:AVX2>
    )
endif()

set(_JARVIS_BANNED_QT_TARGETS
    Qt6::Quick
    Qt6::Qml
    Qt6::WebEngineWidgets
    Qt6::WebEngineCore
    Qt6::OpenGLWidgets
)

function(_jarvis_collect_all_targets out_var dir)
    get_property(_dir_targets DIRECTORY "${dir}" PROPERTY BUILDSYSTEM_TARGETS)
    set(_all "${_dir_targets}")
    get_property(_subdirs DIRECTORY "${dir}" PROPERTY SUBDIRECTORIES)
    foreach(_sub IN LISTS _subdirs)
        _jarvis_collect_all_targets(_sub_targets "${_sub}")
        list(APPEND _all ${_sub_targets})
    endforeach()
    set(${out_var} "${_all}" PARENT_SCOPE)
endfunction()

function(_jarvis_verify_no_banned_qt_modules)
    foreach(_banned IN LISTS _JARVIS_BANNED_QT_TARGETS)
        if(TARGET ${_banned})
            message(FATAL_ERROR "Banned Qt module target detected: ${_banned}. Only pure Qt6::Widgets is permitted.")
        endif()
    endforeach()

    _jarvis_collect_all_targets(_all_targets "${CMAKE_SOURCE_DIR}")
    foreach(_tgt IN LISTS _all_targets)
        foreach(_prop IN ITEMS LINK_LIBRARIES INTERFACE_LINK_LIBRARIES)
            get_target_property(_libs ${_tgt} ${_prop})
            if(_libs)
                foreach(_banned IN LISTS _JARVIS_BANNED_QT_TARGETS)
                    if(_banned IN_LIST _libs)
                        message(FATAL_ERROR "Target '${_tgt}' links banned Qt module '${_banned}' via ${_prop}.")
                    endif()
                endforeach()
            endif()
        endforeach()
    endforeach()
endfunction()

enable_testing()
add_subdirectory(native)

cmake_language(DEFER DIRECTORY "${CMAKE_SOURCE_DIR}" CALL _jarvis_verify_no_banned_qt_modules)

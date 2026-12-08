cmake_minimum_required(VERSION 3.21)
project(RemoteDesk LANGUAGES C CXX RC)

add_library(kcp STATIC third_party/kcp/ikcp.c)
target_include_directories(kcp PUBLIC third_party/kcp)
if(MSVC)
    set_property(TARGET kcp PROPERTY MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
endif()

set(remote_desk_sources
    src/app/cli.cpp
    src/app/cli.h
    src/app/main.cpp
    src/app/preferences.cpp
    src/app/preferences.h
    src/session/filetransfer.cpp
    src/session/filetransfer.h
    src/session/screen.cpp
    src/session/screen.h
    src/session/terminal.cpp
    src/session/terminal.h
    src/transport/connection.cpp
    src/transport/connection.h
    src/transport/kcpsocket.cpp
    src/transport/kcpsocket.h
    src/transport/relaystream.cpp
    src/transport/relaystream.h
    src/ui/drawing.h
    src/ui/resources.h
    src/ui/strings.rc
)
source_group(TREE "${CMAKE_CURRENT_SOURCE_DIR}/src" FILES ${remote_desk_sources})

function(add_remote_desk target)
    add_executable(${target} WIN32 ${remote_desk_sources})
    target_include_directories(${target} PRIVATE src)
    target_compile_features(${target} PRIVATE cxx_std_17)
    target_compile_definitions(${target} PRIVATE
        UNICODE _UNICODE NOMINMAX WIN32_LEAN_AND_MEAN SECURITY_WIN32 WINVER=0x0601 _WIN32_WINNT=0x0601
    )
    target_link_libraries(${target} PRIVATE
        gdiplus comctl32 comdlg32 dwmapi ole32 oleaut32 shell32 ws2_32 iphlpapi secur32 crypt32 advapi32 bcrypt kcp
    )

    if(MSVC)
        target_compile_options(${target} PRIVATE $<$<COMPILE_LANGUAGE:CXX>:/utf-8> $<$<COMPILE_LANGUAGE:CXX>:/W4>)
        target_link_options(${target} PRIVATE /SUBSYSTEM:WINDOWS,6.01)
        set_property(TARGET ${target} PROPERTY
            MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>"
        )
    endif()
endfunction()

add_remote_desk(RemoteDesk)
add_remote_desk(RemoteDeskHost)
target_compile_definitions(RemoteDeskHost PRIVATE REMOTE_DESK_HOST)

add_remote_desk(RemoteDeskPublicBeta)
add_remote_desk(RemoteDeskHostPublicBeta)
set_target_properties(RemoteDeskPublicBeta PROPERTIES EXCLUDE_FROM_ALL TRUE OUTPUT_NAME "RemoteDesk-主控端-公测")
set_target_properties(RemoteDeskHostPublicBeta PROPERTIES EXCLUDE_FROM_ALL TRUE OUTPUT_NAME "RemoteDesk-被控端-公测")
target_compile_definitions(RemoteDeskPublicBeta PRIVATE REMOTE_DESK_PUBLIC_BETA)
target_compile_definitions(RemoteDeskHostPublicBeta PRIVATE REMOTE_DESK_PUBLIC_BETA REMOTE_DESK_HOST)
foreach(target RemoteDeskPublicBeta RemoteDeskHostPublicBeta)
    target_include_directories(${target} PRIVATE "${CMAKE_CURRENT_BINARY_DIR}")
endforeach()

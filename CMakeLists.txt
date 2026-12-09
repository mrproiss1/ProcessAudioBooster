cmake_minimum_required(VERSION 3.20)
project(ProcessAudioBooster LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

add_executable(ProcessAudioBooster WIN32
    src/main.cpp
    src/app_controller.cpp
    src/audio_engine.cpp
    src/audio_session_utils.cpp
    src/tray_window.cpp
    resources/app.rc
    resources/app.manifest
)

target_compile_definitions(ProcessAudioBooster PRIVATE
    UNICODE
    _UNICODE
    WIN32_LEAN_AND_MEAN
    NOMINMAX
    _WIN32_WINNT=0x0A00
    WINVER=0x0A00
)

if(MSVC)
    target_compile_options(ProcessAudioBooster PRIVATE /W4 /EHsc)
endif()

target_link_libraries(ProcessAudioBooster PRIVATE
    advapi32
    ole32
    mmdevapi
    avrt
    comctl32
    shell32
    user32
    gdi32
    uuid
    propsys
)

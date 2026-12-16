cmake_minimum_required(VERSION 3.20)
project(ProcessAudioBooster VERSION 1.2.0 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

if(WIN32)
    add_executable(ProcessAudioBooster WIN32
        src/main.cpp
        src/app_controller.cpp
        src/audio_engine.cpp
        src/audio_session_utils.cpp
        src/local_api_server.cpp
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
        ws2_32
    )

    # Standalone Windows Setup EXE installer (embeds ProcessAudioBooster.exe)
    set(PAYLOAD_EXE_PATH "${CMAKE_BINARY_DIR}/ProcessAudioBooster.exe")
    configure_file(
        "${CMAKE_SOURCE_DIR}/installer/setup.rc.in"
        "${CMAKE_BINARY_DIR}/setup.rc"
        @ONLY
    )
    set_source_files_properties("${CMAKE_BINARY_DIR}/setup.rc" PROPERTIES
        OBJECT_DEPENDS "${CMAKE_BINARY_DIR}/ProcessAudioBooster.exe"
    )

    add_executable(ProcessAudioBooster-${PROJECT_VERSION}-x64-Setup WIN32
        installer/setup_main.cpp
        "${CMAKE_BINARY_DIR}/setup.rc"
        resources/app.manifest
    )

    add_dependencies(ProcessAudioBooster-${PROJECT_VERSION}-x64-Setup ProcessAudioBooster)

    target_compile_definitions(ProcessAudioBooster-${PROJECT_VERSION}-x64-Setup PRIVATE
        UNICODE
        _UNICODE
        WIN32_LEAN_AND_MEAN
        NOMINMAX
        _WIN32_WINNT=0x0A00
        WINVER=0x0A00
    )

    if(MSVC)
        target_compile_options(ProcessAudioBooster-${PROJECT_VERSION}-x64-Setup PRIVATE /W4 /EHsc)
    endif()

    target_link_libraries(ProcessAudioBooster-${PROJECT_VERSION}-x64-Setup PRIVATE
        advapi32
        ole32
        shell32
        user32
        uuid
    )

elseif(APPLE)
    enable_language(OBJCXX)
    set(CMAKE_OBJCXX_STANDARD 20)
    set(CMAKE_OBJCXX_STANDARD_REQUIRED ON)

    add_executable(ProcessAudioBooster MACOSX_BUNDLE
        src/macos/macos_main.mm
    )

    set_target_properties(ProcessAudioBooster PROPERTIES
        MACOSX_BUNDLE_INFO_PLIST "${CMAKE_SOURCE_DIR}/resources/Info.plist"
    )

    target_compile_options(ProcessAudioBooster PRIVATE -Wall -Wextra -fobjc-arc)
    target_link_libraries(ProcessAudioBooster PRIVATE
        "-framework Cocoa"
        "-framework CoreAudio"
        "-framework AudioToolbox"
        "-framework Foundation"
    )

else()
    # Linux (PipeWire / PulseAudio)
    find_package(PkgConfig REQUIRED)
    pkg_check_modules(PULSE REQUIRED libpulse)
    find_package(Threads REQUIRED)

    add_executable(process-audio-booster
        src/linux/linux_main.cpp
    )

    target_include_directories(process-audio-booster PRIVATE ${PULSE_INCLUDE_DIRS})
    target_compile_options(process-audio-booster PRIVATE -Wall -Wextra ${PULSE_CFLAGS_OTHER})
    target_link_libraries(process-audio-booster PRIVATE ${PULSE_LIBRARIES} Threads::Threads)
endif()

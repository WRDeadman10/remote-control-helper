cmake_minimum_required(VERSION 3.15)
project(RemoteControlHelper LANGUAGES CXX RC)

# The version of the release this build is for, for example -DHELPER_VERSION=1.0.50. It has to be the version of the
# installer and the tag of the release: the updater of an installed helper compares them.
set(HELPER_VERSION "0.0.0" CACHE STRING "Version of the helper; 0.0.0 never updates itself")
if(NOT HELPER_VERSION MATCHES "^[0-9]+\\.[0-9]+\\.[0-9]+$")
    message(FATAL_ERROR "HELPER_VERSION must look like 1.0.50, not '${HELPER_VERSION}'")
endif()
string(REPLACE "." "," HELPER_VERSION_COMMAS "${HELPER_VERSION}")
configure_file(src/version.rc.in "${CMAKE_CURRENT_BINARY_DIR}/version.rc" @ONLY)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

if(MSVC)
    add_compile_options(/W4 /WX- /permissive- /EHsc)
    add_definitions(-D_CRT_SECURE_NO_WARNINGS -DWIN32_LEAN_AND_MEAN -DNOMINMAX)
endif()

include(FetchContent)

# MbedTLS for libdatachannel DTLS/SRTP/TLS without requiring external OpenSSL
set(ENABLE_PROGRAMS OFF CACHE BOOL "" FORCE)
set(ENABLE_TESTING OFF CACHE BOOL "" FORCE)
set(USE_SHARED_MBEDTLS_LIBRARY OFF CACHE BOOL "" FORCE)
set(USE_STATIC_MBEDTLS_LIBRARY ON CACHE BOOL "" FORCE)
add_compile_definitions(MBEDTLS_SSL_DTLS_SRTP)
FetchContent_Declare(
    mbedtls
    GIT_REPOSITORY https://github.com/Mbed-TLS/mbedtls.git
    GIT_TAG v3.6.8
    GIT_SHALLOW TRUE
)
FetchContent_MakeAvailable(mbedtls)

set(MbedTLS_INCLUDE_DIR "${mbedtls_SOURCE_DIR}/include" CACHE PATH "" FORCE)
set(MbedTLS_LIBRARY mbedtls CACHE STRING "" FORCE)
set(MbedCrypto_LIBRARY mbedcrypto CACHE STRING "" FORCE)
set(MbedX509_LIBRARY mbedx509 CACHE STRING "" FORCE)

# libdatachannel for native WebRTC (Mode A P2P + DataChannel + WebSocket client)
set(USE_MBEDTLS ON CACHE BOOL "" FORCE)
set(USE_GNUTLS OFF CACHE BOOL "" FORCE)
set(USE_NICE OFF CACHE BOOL "" FORCE)
set(NO_WEBSOCKET OFF CACHE BOOL "" FORCE)
set(NO_MEDIA OFF CACHE BOOL "" FORCE)
set(NO_EXAMPLES ON CACHE BOOL "" FORCE)
set(NO_TESTS ON CACHE BOOL "" FORCE)
set(BUILD_SHARED_LIBS OFF CACHE BOOL "" FORCE)
FetchContent_Declare(
    libdatachannel
    GIT_REPOSITORY https://github.com/paullouisageneau/libdatachannel.git
    GIT_TAG v0.25.0
    GIT_SHALLOW TRUE
)
FetchContent_MakeAvailable(libdatachannel)

include_directories(include)

set(SOURCES
    src/main.cpp
    src/InputInjector.cpp
    src/KeycodeMapper.cpp
    src/SafetyManager.cpp
    src/LoopbackServer.cpp
    src/ServiceHost.cpp
    src/ScreenCapturer.cpp
    src/H264Encoder.cpp
    src/WebRtcSender.cpp
    src/ClipboardSync.cpp
    src/ClipboardImage.cpp
    src/WindowsClipboardBackend.cpp
    src/VirtualDisplay.cpp
    "${CMAKE_CURRENT_BINARY_DIR}/version.rc"
)

set(HEADERS
    include/InputInjector.h
    include/InputValidator.h
    include/KeycodeMapper.h
    include/SafetyManager.h
    include/LoopbackServer.h
    include/ServiceHost.h
    include/ScreenCapturer.h
    include/H264Encoder.h
    include/WebRtcSender.h
    include/DataPaths.h
    include/JsonLite.h
    include/HttpGuard.h
    include/HostStreamConfig.h
    include/ClipboardSync.h
    include/ClipboardImage.h
    include/WindowsClipboardBackend.h
    include/VirtualDisplay.h
    include/HelperVersion.h
    include/InUseMarker.h
    include/ReleaseUpdater.h
)

add_executable(remote-control-helper WIN32 ${SOURCES} ${HEADERS})

if(MSVC)
    set_target_properties(remote-control-helper PROPERTIES
        WIN32_EXECUTABLE TRUE
        LINK_FLAGS "/ENTRY:mainCRTStartup"
    )
endif()

target_compile_definitions(remote-control-helper PRIVATE HELPER_VERSION="${HELPER_VERSION}")

target_link_directories(remote-control-helper PRIVATE
    "${CMAKE_BINARY_DIR}/_deps/mbedtls-build/library/$<CONFIG>"
)

target_link_libraries(remote-control-helper PRIVATE
    LibDataChannel::LibDataChannelStatic
    mbedtls
    mbedx509
    mbedcrypto
    ws2_32
    user32
    advapi32
    crypt32
    d3d11
    dxgi
    mfplat
    mfuuid
    mf
    wtsapi32
    iphlpapi
    setupapi
    newdev
    userenv
    ole32
    windowscodecs
)

# Test executable for unit testing input mapping, validation and clipboard sync (wire format, service logic with a fake
# clipboard, WIC image conversion; it never touches the real clipboard)
add_executable(helper-tests
    tests/test_main.cpp
    src/KeycodeMapper.cpp
    src/SafetyManager.cpp
    src/InputInjector.cpp
    src/ClipboardSync.cpp
    src/ClipboardImage.cpp
    src/WindowsClipboardBackend.cpp
)

target_link_libraries(helper-tests PRIVATE
    user32
    advapi32
    ole32
    windowscodecs
)

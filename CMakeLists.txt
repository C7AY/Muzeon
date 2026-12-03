cmake_minimum_required(VERSION 3.24)
project(Muzeon LANGUAGES CXX RC)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

if(MSVC)
    set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:DLL>")
    add_compile_options(/utf-8 /W4 /MP)
    add_definitions(-DUNICODE -D_UNICODE -DNOMINMAX -DWIN32_LEAN_AND_MEAN)
endif()

# Optional path to reuse pre-installed vcpkg packages from another project
# Example: -DMUZEON_SHARED_VCPKG_INSTALLED="C:/path/to/other_project/out/build/x64-debug/vcpkg_installed/x64-windows"
if(DEFINED MUZEON_SHARED_VCPKG_INSTALLED AND EXISTS "${MUZEON_SHARED_VCPKG_INSTALLED}")
    list(PREPEND CMAKE_PREFIX_PATH "${MUZEON_SHARED_VCPKG_INSTALLED}")
endif()

find_package(imgui CONFIG REQUIRED)
find_package(nlohmann_json CONFIG REQUIRED)
find_package(taglib CONFIG REQUIRED)
find_package(miniz CONFIG REQUIRED)
find_package(Stb REQUIRED)
find_path(MINIAUDIO_INCLUDE_DIRS "miniaudio.h" REQUIRED)
find_package(unofficial-webview2 CONFIG QUIET)

add_executable(Muzeon WIN32
    src/main.cpp
    src/HttpClient.cpp
    src/Sanitizer.cpp
    src/ParserEngine.cpp
    src/AudioPlayer.cpp
    src/AudioConverter.cpp
    src/TagWriter.cpp
    src/WebBrowserHost.cpp
    src/resource.rc
)

target_include_directories(Muzeon PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/src
    ${MINIAUDIO_INCLUDE_DIRS}
    ${Stb_INCLUDE_DIR}
)

target_link_libraries(Muzeon PRIVATE
    imgui::imgui
    nlohmann_json::nlohmann_json
    TagLib::tag
    miniz::miniz
    winhttp
    d3d11
    dxgi
    dwmapi
    shlwapi
    ole32
    shell32
    advapi32
    mf
    mfplat
    mfreadwrite
    mfuuid
)

if(TARGET unofficial::webview2::webview2)
    target_link_libraries(Muzeon PRIVATE unofficial::webview2::webview2)
    target_compile_definitions(Muzeon PRIVATE MUZEON_HAS_WEBVIEW2=1)
    message(STATUS "Muzeon: WebView2 found and enabled")
else()
    message(STATUS "Muzeon: Building with built-in WinHTTP HTML browser parser (WebView2 optional)")
endif()

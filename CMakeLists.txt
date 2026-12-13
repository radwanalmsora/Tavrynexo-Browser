cmake_minimum_required(VERSION 3.21)
set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
project(TavrynexoBrowser LANGUAGES CXX RC)
set(CMAKE_CXX_STANDARD 17)
# Official Microsoft WebView2 SDK from NuGet (a .nupkg is a zip file)
include(FetchContent)
FetchContent_Declare(webview2
  URL https://www.nuget.org/api/v2/package/Microsoft.Web.WebView2/1.0.3240.44
  DOWNLOAD_NAME webview2.zip
  DOWNLOAD_EXTRACT_TIMESTAMP FALSE)
FetchContent_MakeAvailable(webview2)
set(WV2 ${webview2_SOURCE_DIR}/build/native)
find_package(unofficial-sqlite3 CONFIG REQUIRED)
find_package(nlohmann_json CONFIG REQUIRED)
add_executable(TavrynexoBrowser WIN32 src/main.cpp src/app.rc)
FetchContent_Declare(qrcodegen
  URL https://github.com/nayuki/QR-Code-generator/archive/refs/tags/v1.8.0.tar.gz
  DOWNLOAD_EXTRACT_TIMESTAMP FALSE)
FetchContent_MakeAvailable(qrcodegen)
target_sources(TavrynexoBrowser PRIVATE ${qrcodegen_SOURCE_DIR}/cpp/qrcodegen.cpp)
target_include_directories(TavrynexoBrowser PRIVATE ${qrcodegen_SOURCE_DIR}/cpp)
target_compile_definitions(TavrynexoBrowser PRIVATE UNICODE _UNICODE NOMINMAX)
target_include_directories(TavrynexoBrowser PRIVATE ${WV2}/include)
target_compile_options(TavrynexoBrowser PRIVATE /utf-8 /W3)
target_link_libraries(TavrynexoBrowser PRIVATE ${WV2}/x64/WebView2LoaderStatic.lib
  unofficial::sqlite3::sqlite3 nlohmann_json::nlohmann_json shell32 ole32 shlwapi version winhttp)

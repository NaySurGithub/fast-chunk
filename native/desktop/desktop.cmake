FetchContent_Declare(
    json
    URL https://github.com/nlohmann/json/releases/download/v3.12.0/json.tar.xz
    URL_HASH SHA256=42f6e95cad6ec532fd372391373363b62a14af6d771056dbfc86160e6dfff7aa
)
FetchContent_MakeAvailable(json)

# The bridge runs in the page before the interface.
file(READ "${CMAKE_CURRENT_LIST_DIR}/bridge.js" bridge)
file(CONFIGURE OUTPUT "${CMAKE_CURRENT_BINARY_DIR}/desktop_bridge.inc" CONTENT "R\"BRIDGE(${bridge})BRIDGE\"" @ONLY)
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${CMAKE_CURRENT_LIST_DIR}/bridge.js")

set(desktop_sources desktop/desktop.cpp desktop/process.cpp desktop/session.cpp desktop/updater.cpp)
add_executable(fast-chunk-desktop archive.cpp ${desktop_sources})
set_target_properties(fast-chunk-desktop PROPERTIES OUTPUT_NAME Fast-chunk)
target_compile_definitions(fast-chunk-desktop PRIVATE FAST_CHUNK_DESKTOP)
target_include_directories(fast-chunk-desktop PRIVATE "${CMAKE_CURRENT_BINARY_DIR}")
target_link_libraries(fast-chunk-desktop PRIVATE fast-chunk-core nlohmann_json::nlohmann_json)

if(APPLE)
    enable_language(OBJCXX)
    target_sources(fast-chunk-desktop PRIVATE desktop/window_macos.mm)
    set_source_files_properties(desktop/window_macos.mm PROPERTIES COMPILE_OPTIONS "-fobjc-arc")
    target_link_libraries(fast-chunk-desktop PRIVATE "-framework Cocoa" "-framework WebKit" "-framework UniformTypeIdentifiers")
elseif(WIN32)
    FetchContent_Declare(
        webview2
        URL https://www.nuget.org/api/v2/package/Microsoft.Web.WebView2/1.0.4443.33
        URL_HASH SHA256=a570cb0767db31c525040c4f889aa32cedbd71ff92d5fc2e0e98b85f9530d44b
        DOWNLOAD_NAME webview2.zip
    )
    FetchContent_MakeAvailable(webview2)
    if(FAST_CHUNK_VERSION MATCHES "^([0-9]+)[.]([0-9]+)[.]([0-9]+)$")
        set(FAST_CHUNK_VERSION_NUMBERS "${CMAKE_MATCH_1},${CMAKE_MATCH_2},${CMAKE_MATCH_3},0")
    else()
        set(FAST_CHUNK_VERSION_NUMBERS "0,0,0,0")
    endif()
    configure_file(desktop/windows.rc.in windows.rc @ONLY)
    target_sources(fast-chunk-desktop PRIVATE desktop/window_windows.cpp desktop/windows.manifest "${CMAKE_CURRENT_BINARY_DIR}/windows.rc")
    set_target_properties(fast-chunk-desktop PROPERTIES WIN32_EXECUTABLE ON)
    target_link_options(fast-chunk-desktop PRIVATE /ENTRY:wmainCRTStartup)
    target_include_directories(fast-chunk-desktop PRIVATE "${webview2_SOURCE_DIR}/build/native/include")
    target_link_libraries(fast-chunk-desktop PRIVATE "${webview2_SOURCE_DIR}/build/native/x64/WebView2LoaderStatic.lib" shlwapi version)
    install(FILES "${webview2_SOURCE_DIR}/LICENSE.txt" DESTINATION . RENAME LICENSE-webview2.txt)
else()
    find_package(PkgConfig REQUIRED)
    pkg_check_modules(WEBKIT REQUIRED IMPORTED_TARGET webkit2gtk-4.1 gtk+-3.0)
    target_sources(fast-chunk-desktop PRIVATE desktop/window_linux.cpp)
    target_link_libraries(fast-chunk-desktop PRIVATE PkgConfig::WEBKIT)
endif()

install(TARGETS fast-chunk-desktop RUNTIME DESTINATION desktop)
install(FILES "${json_SOURCE_DIR}/LICENSE.MIT" DESTINATION . RENAME LICENSE-json.txt)

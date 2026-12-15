cmake_minimum_required(VERSION 3.23)

# vcpkg toolchain - must be set before project() call
if(DEFINED ENV{VCPKG_ROOT})
    set(CMAKE_TOOLCHAIN_FILE "$ENV{VCPKG_ROOT}/scripts/buildsystems/vcpkg.cmake"
          CACHE STRING "vcpkg toolchain")
else()
    set(CMAKE_TOOLCHAIN_FILE "$ENV{HOME}/vcpkg/scripts/buildsystems/vcpkg.cmake"
          CACHE STRING "vcpkg toolchain")
endif()

if(CMAKE_SYSTEM_NAME STREQUAL "iOS")
    # ipad: pass -DVCPKG_TARGET_TRIPLET=arm64-ios-simulator (or arm64-ios)
    set(CMAKE_OSX_DEPLOYMENT_TARGET
        "17.0"
        CACHE STRING
        "Minimum iPadOS version"
        FORCE
    )
elseif(NOT DEFINED VCPKG_TARGET_TRIPLET)
    if(APPLE)
        execute_process(
            COMMAND uname -m
            OUTPUT_VARIABLE ARCH
            OUTPUT_STRIP_TRAILING_WHITESPACE
        )
        if(ARCH STREQUAL "arm64")
            set(VCPKG_TARGET_TRIPLET
                "arm64-osx"
                CACHE STRING
                "vcpkg triplet"
                FORCE
            )
        else()
            set(VCPKG_TARGET_TRIPLET
                "x64-osx"
                CACHE STRING
                "vcpkg triplet"
                FORCE
            )
        endif()
    elseif(CMAKE_HOST_SYSTEM_NAME STREQUAL "FreeBSD")
        execute_process(
            COMMAND uname -m
            OUTPUT_VARIABLE ARCH
            OUTPUT_STRIP_TRAILING_WHITESPACE
        )
        # uname -m says amd64 or arm64 here
        if(ARCH STREQUAL "amd64")
            set(VCPKG_TARGET_TRIPLET "x64-freebsd" CACHE STRING "vcpkg triplet" FORCE)
        else()
            set(VCPKG_TARGET_TRIPLET "arm64-freebsd" CACHE STRING "vcpkg triplet" FORCE)
        endif()
    elseif(UNIX)
        execute_process(
            COMMAND uname -m
            OUTPUT_VARIABLE ARCH
            OUTPUT_STRIP_TRAILING_WHITESPACE
    )
        if(ARCH STREQUAL "x86_64")
            set(VCPKG_TARGET_TRIPLET
                "x64-linux"
                CACHE STRING
                "vcpkg triplet"
                FORCE
            )
        else()
            set(VCPKG_TARGET_TRIPLET
                "arm64-linux"
                CACHE STRING
                "vcpkg triplet"
                FORCE
            )
        endif()
    elseif(WIN32)
        set(VCPKG_TARGET_TRIPLET
            "x64-windows-static"
            CACHE STRING
            "vcpkg triplet"
            FORCE
        )
    endif()
endif()

if(APPLE AND NOT CMAKE_SYSTEM_NAME STREQUAL "iOS")
    set(CMAKE_OSX_DEPLOYMENT_TARGET
        "14.0"
        CACHE STRING
        "Minimum macOS version"
        FORCE
    )
endif()

set(VCPKG_OVERLAY_TRIPLETS
    "${CMAKE_SOURCE_DIR}/cmake/triplets"
    CACHE STRING
    ""
    FORCE
)
if(CMAKE_SYSTEM_NAME STREQUAL "iOS")
    # libpq with one ios fix (cmake/ports/libpq/portfile.cmake); desktop uses the stock port
    set(VCPKG_OVERLAY_PORTS "${CMAKE_SOURCE_DIR}/cmake/ports" CACHE STRING "" FORCE)
elseif(CMAKE_HOST_SYSTEM_NAME STREQUAL "Windows")
    # libbson and mongo-c-driver with upstream's fix for visual studio 2026's C4047 errors
    # (mongo-c-driver#2557); drop when the baseline is past 2.5.5
    set(VCPKG_OVERLAY_PORTS "${CMAKE_SOURCE_DIR}/cmake/ports-windows" CACHE STRING "" FORCE)
elseif(CMAKE_HOST_SYSTEM_NAME STREQUAL "Linux")
    # libunwind (sentry) with upstream's corrected archive hash (vcpkg #55160); drop when the
    # baseline is past it
    set(VCPKG_OVERLAY_PORTS "${CMAKE_SOURCE_DIR}/cmake/ports-linux" CACHE STRING "" FORCE)
endif()

project(dearsql)

if(UNIX AND NOT APPLE AND NOT ANDROID)
    set(LINUX TRUE)
endif()
if(CMAKE_SYSTEM_NAME STREQUAL "FreeBSD")
    # the base clang's libc++ keeps std::jthread and stop_token behind this flag
    add_compile_options($<$<COMPILE_LANGUAGE:CXX>:-fexperimental-library>)
    add_link_options(-fexperimental-library)
    # vcpkg's shared dbus has no symbol versions and would shadow the system one gtk's deps need
    set(CMAKE_SKIP_BUILD_RPATH ON)
endif()

# match vcpkg x64-windows-static triplet
if(WIN32)
    set(CMAKE_MSVC_RUNTIME_LIBRARY
        "MultiThreaded$<$<CONFIG:Debug>:Debug>"
        CACHE STRING
        ""
        FORCE
    )
endif()

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

if(APPLE OR ANDROID)
    # jthread, stop_token require experimental libc++ on Apple and in the ndk
    add_compile_options(-fexperimental-library)
    if(NOT IOS AND NOT ANDROID) # ios and the ndk: the headers are enough
        add_link_options(-fexperimental-library)
    endif()
endif()

include(cmake/AppMetadata.cmake)

if(CMAKE_BUILD_TYPE STREQUAL "Release")
    set(SENTRY_ENVIRONMENT "production")
else()
    set(SENTRY_ENVIRONMENT "development")
endif()

configure_file(
    ${CMAKE_SOURCE_DIR}/include/config.hpp.in
    ${CMAKE_BINARY_DIR}/include/config.hpp
    @ONLY
)

find_package(unofficial-sqlite3 CONFIG REQUIRED)
find_package(nlohmann_json CONFIG REQUIRED)
find_package(OpenSSL REQUIRED)
find_package(httplib CONFIG REQUIRED)
find_package(unofficial-tree-sitter CONFIG REQUIRED)
find_package(spdlog CONFIG REQUIRED)
find_package(unofficial-libmariadb CONFIG REQUIRED)
find_package(hiredis CONFIG REQUIRED)
find_package(hiredis_ssl CONFIG REQUIRED)
find_package(miniocpp CONFIG REQUIRED)
find_package(libssh2 CONFIG REQUIRED)
find_package(PostgreSQL REQUIRED) # ios: libpq from the cmake/ports overlay
# ipad and android: no duckdb yet, and no file dialogs, crash reports, terminal ui or tests
if(ANDROID)
    # shortcut: sql server, oracle and cassandra need their drivers cross-compiled first
    set(DEARSQL_WITH_FREETDS OFF CACHE BOOL "" FORCE)
    set(DEARSQL_WITH_VENDORED_DRIVERS OFF CACHE BOOL "" FORCE)
elseif(NOT IOS)
    find_package(DuckDB CONFIG REQUIRED)
    find_package(GTest CONFIG REQUIRED)
    find_package(nfd CONFIG REQUIRED)
    if(NOT CMAKE_SYSTEM_NAME STREQUAL "FreeBSD") # sentry-native has no freebsd support
        find_package(sentry CONFIG REQUIRED)
    endif()
    find_package(ftxui CONFIG REQUIRED)
    # the port's config does not load its own dependencies
    find_package(miniz CONFIG REQUIRED)
    find_package(pugixml CONFIG REQUIRED)
    if(WIN32)
        find_package(boost_nowide CONFIG REQUIRED) # openxlsx links Boost::nowide on windows
    endif()
    find_package(OpenXLSX CONFIG REQUIRED) # excel files; desktop only for now
    find_library(XLSXWRITER_LIBRARY xlsxwriter REQUIRED) # no cmake config in the port
    find_package(unofficial-minizip CONFIG REQUIRED)
    find_package(ZLIB REQUIRED)
    set(XLSX_LIBRARIES OpenXLSX::OpenXLSX ${XLSXWRITER_LIBRARY} unofficial::minizip::minizip ZLIB::ZLIB)
endif()
# vendored drivers (freetds, odpi, cassandra) and the database layer
add_subdirectory(external/libdearsql)
# the updater frameworks imshell drives (linux: httplib, found above)
if(APPLE AND NOT IOS)
    include(cmake/Sparkle.cmake)
    set(IMSHELL_SPARKLE_FRAMEWORK "${SPARKLE_FRAMEWORK_PATH}" CACHE PATH "" FORCE)
elseif(WIN32)
    include(cmake/WinSparkle.cmake)
endif()
if(NOT IOS AND NOT ANDROID)
    set(IMSHELL_UPDATER ON CACHE BOOL "" FORCE)
endif()
# ui toolkit: themes, widgets, embedded fonts and images (own repo)
# imgui and its libraries come from imshell's submodules (forced: older caches point elsewhere)
set(IMSHELL_IMGUI_DIR ${CMAKE_CURRENT_SOURCE_DIR}/external/imshell/external/imgui CACHE PATH "" FORCE)
add_subdirectory(external/imshell)

enable_testing()

if(LINUX)
    find_package(PkgConfig REQUIRED)
    pkg_check_modules(GTK4 REQUIRED gtk4)
    pkg_check_modules(EPOXY REQUIRED epoxy)
    # optional: master secret storage via secret service (file fallback otherwise)
    pkg_check_modules(LIBSECRET libsecret-1)
    find_package(X11 REQUIRED)
elseif(NOT IOS AND NOT ANDROID)
    find_package(glfw3 CONFIG REQUIRED)
endif()

include(cmake/TreeSitterGrammars.cmake)
include(cmake/Imgui.cmake)

set(APP_SOURCES
    src/main.cpp
    src/app_state.cpp
    src/ui/fonts.cpp
    src/database/file_database.cpp
    src/database/postgres/postgres_database_node.cpp
    src/database/postgres/postgres_backup.cpp
    src/database/mysql/mysql_database_node.cpp
    src/database/redis.cpp
    src/database/s3.cpp
    src/database/s3_client.cpp
    src/database/mongodb/mongodb_database_node.cpp
    src/database/mssql/mssql_database_node.cpp
    src/database/oracle.cpp
    src/database/oracle/oracle_database_node.cpp
    src/database/oracle/oracle_client_installer.cpp
    src/database/cassandra/cassandra_database_node.cpp
    src/database/db_factory.cpp
    src/database/db_utils.cpp
    src/database/lib_database_node.cpp
    src/database/connection_url.cpp
    src/database/ssh_config_parser.cpp
    src/database/ssh_tunnel.cpp
    src/ui/query_history.cpp
    src/ui/table_renderer.cpp
    src/ui/datetime_picker.cpp
    src/ui/auto_complete_input.cpp
    src/ui/database_node.cpp
    src/ui/db_sidebar.cpp
    src/ui/tab_manager.cpp
    src/ui/tab/tab.cpp
    src/ui/tab/sql_editor_tab.cpp
    src/ui/tab/table_viewer_tab.cpp
    src/ui/result_chart.cpp
    src/ui/tab/table_editor_tab.cpp
    src/ui/tab/diagram_tab.cpp
    src/ui/text_editor.cpp
    src/ui/text_editor_highlight.cpp
    src/ui/text_editor_format.cpp
    src/ui/tab/csv_editor_tab.cpp
    src/ui/tab/workbook_tab.cpp
    src/ui/tab/s3_browser_tab.cpp
    src/ui/tab/routine_viewer_tab.cpp
    src/ui/tab/sqlite_sequence_viewer_tab.cpp
    src/ui/tab/postgres_sequence_viewer_tab.cpp
    src/ui/tab/redis_editor_tab.cpp
    src/ui/tab/redis_key_viewer_tab.cpp
    src/ui/tab/redis_pubsub_tab.cpp
    src/ui/tab/redis_status_panel.cpp
    src/ui/tab/mongo_editor_tab.cpp
    src/utils/file_dialog.cpp
    src/utils/process_runner.cpp
    src/utils/cli_command.cpp
    src/utils/app_update.cpp
    src/utils/mysql_dump_export.cpp
    src/utils/mysql_dump_import.cpp
    src/utils/mysql_dump_splitter.cpp
    src/utils/csv_document.cpp
    src/utils/session_store.cpp
    src/ui/tab/session_node.cpp
    src/utils/table_exporter.cpp
    src/utils/xlsx.cpp
    src/utils/chart_data.cpp
    src/utils/table_importer.cpp
    src/utils/crypto.cpp
    src/utils/master_secret.cpp
    src/utils/sentry_init.cpp
    src/utils/texture_manager.cpp
    src/ai/ai_client.cpp
    src/ai/ai_chat.cpp
    src/ai/acp_client.cpp
    src/ai/acp_agents.cpp
    src/ai/acp_registry.cpp
    src/utils/db_mcp_server.cpp
    src/ui/schema_compare.cpp
    src/mcp/db_tools.cpp
    src/cli/cli.cpp
    src/cli/completion_catalog.cpp
    src/cli/connections.cpp
    src/cli/lsp.cpp
    src/cli/tui.cpp
    src/ui/ai_sidebar_panel.cpp
    src/ui/ai_settings_dialog.cpp
    src/ui/markdown_text.cpp
    src/ui/plan_view.cpp
    src/ui/connection_dialog.cpp
    src/ui/create_database_dialog.cpp
    src/ui/settings_dialog.cpp
    src/license/license_manager.cpp
)

list(APPEND APP_SOURCES src/application.cpp)
if(APPLE)
    # connections, workspaces and settings in core data, synced through icloud
    list(APPEND APP_SOURCES src/utils/synced_store.mm)
    set_source_files_properties(src/utils/synced_store.mm PROPERTIES COMPILE_OPTIONS -fobjc-arc)
endif()
if(IOS)
    include(cmake/IOS.cmake)
    return()
elseif(ANDROID)
    include(cmake/Android.cmake)
    return()
endif()
list(APPEND APP_SOURCES src/ui/title_bar.cpp)
if(WIN32)
    list(APPEND APP_SOURCES assets/app.rc)
endif()

imshell_embed_fonts(${CMAKE_CURRENT_SOURCE_DIR}/assets/fonts)
imshell_embed_images(${CMAKE_CURRENT_SOURCE_DIR}/assets/images)

list(APPEND APP_SOURCES ${EMBEDDED_FONTS_FILE} ${EMBEDDED_IMAGES_FILE})

add_executable(
    ${PROJECT_NAME}
    ${APP_SOURCES}
    ${IMGUI_SOURCES}
)
include(cmake/ICloud.cmake)
dearsql_icloud(${PROJECT_NAME})

# hide console on release, keep main() entry point
if(WIN32)
    target_link_options(
        ${PROJECT_NAME}
        PRIVATE
            $<$<CONFIG:Release>:/SUBSYSTEM:WINDOWS>
            $<$<CONFIG:Release>:/ENTRY:mainCRTStartup>
            # loaded on the first call, so the portable exe runs without it (utils/app_update.cpp)
            /DELAYLOAD:WinSparkle.dll
    )
endif()

# release size: drop unreferenced code (duckdb is most of the binary) and local
# symbols; no dSYMs are uploaded, so crash reports lose nothing
if(APPLE)
    target_link_options(${PROJECT_NAME} PRIVATE $<$<CONFIG:Release>:-Wl,-dead_strip,-x>)
elseif(LINUX)
    # static c++ runtime so the 22.04 AppImage needs no newer libstdc++ (#54)
    target_link_options(${PROJECT_NAME} PRIVATE
        $<$<CONFIG:Release>:-Wl,--gc-sections,-s -static-libstdc++ -static-libgcc>)
endif()

add_subdirectory(external/acp-cpp)


target_include_directories(
    ${PROJECT_NAME}
    PRIVATE
        include
        ${IMSHELL_IMGUI_DIR}
        ${IMSHELL_IMGUI_DIR}/backends
        external/IconFontCppHeaders
        external/llm-retry/include
        ${CMAKE_CURRENT_BINARY_DIR}
        ${CMAKE_CURRENT_BINARY_DIR}/include
)

if(WIN32)
    target_compile_definitions(
        ${PROJECT_NAME}
        PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN
    )
    # Common Controls v6 manifest (needed for TaskDialogIndirect)
    target_sources(${PROJECT_NAME} PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/assets/app.manifest)
endif()

if(LINUX)
    target_include_directories(
        ${PROJECT_NAME}
        PRIVATE ${GTK4_INCLUDE_DIRS} ${EPOXY_INCLUDE_DIRS}
    )
endif()


target_link_libraries(
    ${PROJECT_NAME}
    PRIVATE
        unofficial::sqlite3::sqlite3
        $<IF:$<TARGET_EXISTS:duckdb>,duckdb,duckdb_static>
        nlohmann_json::nlohmann_json
        PostgreSQL::PostgreSQL
        unofficial::libmariadb
        hiredis::hiredis
        hiredis::hiredis_ssl
        nfd::nfd
        ${XLSX_LIBRARIES}
        OpenSSL::SSL
        OpenSSL::Crypto
        $<$<NOT:$<PLATFORM_ID:FreeBSD>>:sentry::sentry>
        dearsql::dearsql
        imshell::imshell
        imshell::editor
        httplib::httplib
        imshell::markdown
        imshell::components
        imshell::node_editor
        miniocpp::miniocpp
        libssh2::libssh2
        unofficial::tree-sitter::tree-sitter
        tree-sitter-sql-grammar
        tree-sitter-json-grammar
        spdlog::spdlog
        acp::acp
        ftxui::screen
        ftxui::dom
        ftxui::component
)

if(APPLE)
    target_link_libraries(
        ${PROJECT_NAME}
        PRIVATE
            glfw
            ${METAL_LIBRARY}
            ${QUARTZCORE_LIBRARY}
            ${FOUNDATION_LIBRARY}
            ${APPKIT_LIBRARY}
            ${SECURITY_LIBRARY}
            "-framework CoreData"
    )
elseif(LINUX)
    target_link_libraries(
        ${PROJECT_NAME}
        PRIVATE ${GTK4_LIBRARIES} ${EPOXY_LIBRARIES} ${X11_LIBRARIES}
    )
    target_link_directories(
        ${PROJECT_NAME}
        PRIVATE ${GTK4_LIBRARY_DIRS} ${EPOXY_LIBRARY_DIRS}
    )
    if(LIBSECRET_FOUND)
        target_compile_definitions(${PROJECT_NAME} PRIVATE HAVE_LIBSECRET)
        target_include_directories(${PROJECT_NAME} PRIVATE ${LIBSECRET_INCLUDE_DIRS})
        target_link_libraries(${PROJECT_NAME} PRIVATE ${LIBSECRET_LIBRARIES})
        target_link_directories(${PROJECT_NAME} PRIVATE ${LIBSECRET_LIBRARY_DIRS})
    endif()
elseif(WIN32)
    target_link_libraries(
        ${PROJECT_NAME}
        PRIVATE glfw d3d11 dxgi dwmapi comctl32 uxtheme ws2_32 advapi32 WinSparkle delayimp
    )
    add_custom_command(
        TARGET ${PROJECT_NAME}
        POST_BUILD
        COMMAND
            ${CMAKE_COMMAND} -E copy_if_different "${WINSPARKLE_DLL}"
            "$<TARGET_FILE_DIR:${PROJECT_NAME}>"
        COMMENT "Copying WinSparkle.dll to output directory"
    )
    # staged updates: the installer ships it as tools\imshell-update.exe
    add_dependencies(${PROJECT_NAME} imshell_update_helper)
    add_custom_command(
        TARGET ${PROJECT_NAME}
        POST_BUILD
        COMMAND
            ${CMAKE_COMMAND} -E copy_if_different "$<TARGET_FILE:imshell_update_helper>"
            "$<TARGET_FILE_DIR:${PROJECT_NAME}>/tools/imshell-update.exe"
    )
else()
    target_link_libraries(${PROJECT_NAME} PRIVATE glfw OpenGL::GL)
endif()

if(APPLE)
    configure_file(
        "${CMAKE_SOURCE_DIR}/cmake/Info.plist.in"
        "${CMAKE_BINARY_DIR}/Info.plist.in"
        @ONLY
    )
    set_target_properties(
        ${PROJECT_NAME}
        PROPERTIES
            MACOSX_BUNDLE TRUE
            MACOSX_BUNDLE_INFO_PLIST "${CMAKE_BINARY_DIR}/Info.plist.in"
            MACOSX_BUNDLE_GUI_IDENTIFIER "${APP_IDENTIFIER}"
            MACOSX_BUNDLE_BUNDLE_NAME "${APP_NAME}"
            MACOSX_BUNDLE_BUNDLE_VERSION "${APP_VERSION}"
            MACOSX_BUNDLE_SHORT_VERSION_STRING "${APP_VERSION}"
            MACOSX_BUNDLE_ICON_FILE "AppIcon.icns"
            OUTPUT_NAME "${APP_NAME}"
            BUILD_RPATH "@loader_path/../Frameworks"
            INSTALL_RPATH "@loader_path/../Frameworks"
    )

    set_source_files_properties(
        assets/AppIcon.icns
        PROPERTIES MACOSX_PACKAGE_LOCATION "Resources"
    )
    target_sources(${PROJECT_NAME} PRIVATE assets/AppIcon.icns)

    # macos 26+ icon (CFBundleIconName): light and dark backgrounds follow the system.
    # only Assets.car is kept; AppIcon.icns above stays for older systems. compiled at
    # configure: actool leaves an ibtoold daemon holding make's jobserver, so make never exits
    set(_ICON_SRC "${CMAKE_SOURCE_DIR}/assets/AppIcon.icon")
    set(_ICON_OUT "${CMAKE_BINARY_DIR}/appicon")
    file(MAKE_DIRECTORY "${_ICON_OUT}")
    execute_process(
        COMMAND
            xcrun actool "${_ICON_SRC}" --compile "${_ICON_OUT}" --platform macosx
            --minimum-deployment-target 14.0 --app-icon AppIcon
            --output-partial-info-plist "${_ICON_OUT}/partial.plist"
        RESULT_VARIABLE _ICON_RC
        OUTPUT_QUIET)
    if(NOT _ICON_RC EQUAL 0)
        message(FATAL_ERROR "actool could not compile ${_ICON_SRC}")
    endif()
    set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS
        "${_ICON_SRC}/icon.json" "${_ICON_SRC}/Assets/coin.png")
    set_source_files_properties("${_ICON_OUT}/Assets.car"
        PROPERTIES MACOSX_PACKAGE_LOCATION "Resources")
    target_sources(${PROJECT_NAME} PRIVATE "${_ICON_OUT}/Assets.car")

    set(_SPARKLE_DEST
        "$<TARGET_BUNDLE_DIR:${PROJECT_NAME}>/Contents/Frameworks/Sparkle.framework"
    )
    add_custom_command(
        TARGET ${PROJECT_NAME}
        POST_BUILD
        COMMAND
            ${CMAKE_COMMAND} -E make_directory
            "$<TARGET_BUNDLE_DIR:${PROJECT_NAME}>/Contents/Frameworks"
        COMMAND ${CMAKE_COMMAND} -E rm -rf "${_SPARKLE_DEST}"
        COMMAND ditto "${SPARKLE_FRAMEWORK_PATH}" "${_SPARKLE_DEST}"
        # Fix Versions/Current: must be a symlink to B, not a directory copy
        COMMAND ${CMAKE_COMMAND} -E rm -rf "${_SPARKLE_DEST}/Versions/Current"
        COMMAND ln -s B "${_SPARKLE_DEST}/Versions/Current"
        COMMENT "Embedding Sparkle.framework into app bundle"
    )

    # a static sentry is already in the executable
    get_target_property(_SENTRY_TYPE sentry::sentry TYPE)
    if(_SENTRY_TYPE STREQUAL "SHARED_LIBRARY")
        add_custom_command(
            TARGET ${PROJECT_NAME}
            POST_BUILD
            COMMAND
                ${CMAKE_COMMAND} -E copy_if_different
                "$<TARGET_FILE:sentry::sentry>"
                "$<TARGET_BUNDLE_DIR:${PROJECT_NAME}>/Contents/Frameworks/"
            COMMENT "Embedding sentry dylib into app bundle"
        )
    endif()
endif()

include(cmake/Tests.cmake)

if(LINUX)
    install(TARGETS ${PROJECT_NAME} DESTINATION bin)
    install(
        FILES packaging/io.gitlab.dunkbing.dearsql.desktop
        DESTINATION share/applications
    )
    install(
        FILES packaging/io.gitlab.dunkbing.dearsql.metainfo.xml
        DESTINATION share/metainfo
    )
    install(
        FILES assets/appicon.png
        DESTINATION share/icons/hicolor/256x256/apps
        RENAME io.gitlab.dunkbing.dearsql.png
    )
endif()

cmake_minimum_required(VERSION 4.2)
project(blitz VERSION 1.2.0 LANGUAGES C)

set(CMAKE_C_STANDARD 17)
set(CMAKE_C_STANDARD_REQUIRED ON)
if(MSVC)
    add_compile_options(/utf-8)
endif()

find_package(Threads REQUIRED)
find_package(CURL 7.85 REQUIRED)
find_package(OpenSSL 3.0 REQUIRED COMPONENTS Crypto)

# Keep scheduler/storage/network code independent of terminal and browser entry
# points so core tests can inject fake OS actions without launching a service.
add_library(blitz_core STATIC downloader.c db.c file.c net.c thread.c settings.c actions.c hash.c)
target_include_directories(blitz_core PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})
target_link_libraries(blitz_core PUBLIC Threads::Threads CURL::libcurl OpenSSL::Crypto)
if(WIN32)
    target_link_libraries(blitz_core PUBLIC shell32 ole32 uuid user32 advapi32)
endif()
# The terminal client and native host share one codec/transport implementation;
# the service still delegates durable decisions to blitz_core.
add_library(blitz_bridge STATIC bridge_json.c update.c ipc.c service.c client.c browser.c vendor/cjson/cJSON.c)
target_link_libraries(blitz_bridge PUBLIC blitz_core)
set(BLITZ_CHROME_EXTENSION_ID "" CACHE STRING "Published Chrome Web Store extension ID")
set(BLITZ_EDGE_EXTENSION_ID "" CACHE STRING "Published Microsoft Edge Add-ons extension ID")
foreach(store CHROME EDGE)
    if(NOT "${BLITZ_${store}_EXTENSION_ID}" STREQUAL "")
        string(LENGTH "${BLITZ_${store}_EXTENSION_ID}" id_length)
        if(NOT id_length EQUAL 32 OR NOT "${BLITZ_${store}_EXTENSION_ID}" MATCHES "^[a-p]+$")
            message(FATAL_ERROR "BLITZ_${store}_EXTENSION_ID must be 32 letters a-p")
        endif()
    endif()
endforeach()
configure_file(browser_release.h.in browser_release.h @ONLY)
target_include_directories(blitz_bridge PRIVATE ${CMAKE_CURRENT_BINARY_DIR})
target_compile_definitions(blitz_bridge PRIVATE CJSON_NESTING_LIMIT=64 BLITZ_VERSION="${PROJECT_VERSION}")
if(WIN32)
    target_compile_definitions(blitz_bridge PRIVATE _WIN32_WINNT=0x0601)
endif()
# Release archives use the built-in renderer so the dashboard can start
# without a system Notcurses installation. AUTO prefers Notcurses on Unix.
set(BLITZ_TUI "AUTO" CACHE STRING "Dashboard: AUTO, ON, or OFF")
set_property(CACHE BLITZ_TUI PROPERTY STRINGS AUTO ON OFF)
if(NOT BLITZ_TUI MATCHES "^(AUTO|ON|OFF)$")
    message(FATAL_ERROR "BLITZ_TUI must be AUTO, ON, or OFF")
endif()
if(NOT BLITZ_TUI STREQUAL "OFF")
    if(UNIX AND BLITZ_TUI STREQUAL "AUTO")
        find_package(PkgConfig QUIET)
        if(PkgConfig_FOUND)
            pkg_check_modules(NOTCURSES QUIET IMPORTED_TARGET notcurses-core>=3.0)
        endif()
    endif()
    add_library(blitz_tui STATIC tui.c tui_model.c)
    target_link_libraries(blitz_tui PUBLIC blitz_bridge)
    if(TARGET PkgConfig::NOTCURSES)
        target_link_libraries(blitz_tui PUBLIC PkgConfig::NOTCURSES)
    else()
        target_sources(blitz_tui PRIVATE tui_vt.c)
        target_compile_definitions(blitz_tui PUBLIC BLITZ_VT)
    endif()
endif()
add_executable(blitz main.c console.c)
target_link_libraries(blitz PRIVATE blitz_bridge)
target_compile_definitions(blitz PRIVATE BLITZ_VERSION="${PROJECT_VERSION}")
if(TARGET blitz_tui)
    target_compile_definitions(blitz PRIVATE BLITZ_HAS_TUI)
    target_link_libraries(blitz PRIVATE blitz_tui)
endif()

# A separate executable keeps interactive output out of Chromium's framed stdout.
add_executable(blitz_native_host native_host.c)
if(WIN32)
    enable_language(RC)
    configure_file(design/blitz.rc.in blitz.rc @ONLY)
    target_sources(blitz PRIVATE "${CMAKE_CURRENT_BINARY_DIR}/blitz.rc")
    target_sources(blitz_native_host PRIVATE "${CMAKE_CURRENT_BINARY_DIR}/blitz.rc")
endif()
set_target_properties(blitz_native_host PROPERTIES OUTPUT_NAME "blitz-native-host")
target_link_libraries(blitz_native_host PRIVATE blitz_bridge)
install(FILES LICENSE DESTINATION share/blitz/licenses)
install(FILES vendor/cjson/LICENSE DESTINATION share/blitz/licenses RENAME cJSON-LICENSE)
install(TARGETS blitz blitz_native_host RUNTIME DESTINATION bin)
# The self-contained helper is versioned so Windows never has to overwrite
# the process performing the installation. Source-only builds can omit Go.
find_program(BLITZ_GO go)
if(BLITZ_GO)
    set(UPDATER_DEFAULT ON)
else()
    set(UPDATER_DEFAULT OFF)
endif()
option(BLITZ_UPDATER "Build the GitHub Releases updater" ${UPDATER_DEFAULT})
if(BLITZ_UPDATER)
    if(NOT BLITZ_GO)
        message(FATAL_ERROR "The updater requires Go 1.23 or newer")
    endif()
    install(FILES updater/Go-LICENSE DESTINATION share/blitz/licenses)
    set(UPDATER_NAME "blitz-updater-${PROJECT_VERSION}${CMAKE_EXECUTABLE_SUFFIX}")
    set(UPDATER_DIR "${CMAKE_CURRENT_SOURCE_DIR}/updater")
    file(GLOB UPDATER_FILES CONFIGURE_DEPENDS "${UPDATER_DIR}/*.go")
    set(UPDATER_BIN "${CMAKE_CURRENT_BINARY_DIR}/tools/${UPDATER_NAME}")
    add_custom_command(OUTPUT "${UPDATER_BIN}"
        COMMAND ${CMAKE_COMMAND} -E env CGO_ENABLED=0 "${BLITZ_GO}" build -trimpath -buildvcs=false
            -ldflags "-s -w -X main.version=${PROJECT_VERSION}" -o "${UPDATER_BIN}" .
        WORKING_DIRECTORY "${UPDATER_DIR}"
        DEPENDS ${UPDATER_FILES} "${UPDATER_DIR}/go.mod" "${UPDATER_DIR}/release.pub"
        VERBATIM)
    add_custom_target(blitz_updater ALL DEPENDS "${UPDATER_BIN}")
    add_dependencies(blitz blitz_updater)
    install(PROGRAMS "${UPDATER_BIN}" DESTINATION bin)
endif()
set(BLITZ_EXTENSION_FILES manifest.json background.js handoff.js popup.html popup.css popup.js setup.html
    blitz-16.png blitz-24.png blitz-32.png blitz-48.png blitz-64.png blitz-128.png)
set(BLITZ_EXTENSION_SOURCES)
foreach(asset IN LISTS BLITZ_EXTENSION_FILES)
    list(APPEND BLITZ_EXTENSION_SOURCES "${CMAKE_CURRENT_SOURCE_DIR}/browser-extension/${asset}")
endforeach()
add_custom_command(TARGET blitz POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E make_directory "$<TARGET_FILE_DIR:blitz>/browser-extension"
    COMMAND ${CMAKE_COMMAND} -E copy_if_different ${BLITZ_EXTENSION_SOURCES} "$<TARGET_FILE_DIR:blitz>/browser-extension")
set_property(TARGET blitz APPEND PROPERTY LINK_DEPENDS ${BLITZ_EXTENSION_SOURCES})
add_custom_target(browser_extension_assets ALL
    COMMAND ${CMAKE_COMMAND} -E make_directory "$<TARGET_FILE_DIR:blitz>/browser-extension"
    COMMAND ${CMAKE_COMMAND} -E copy_if_different ${BLITZ_EXTENSION_SOURCES} "$<TARGET_FILE_DIR:blitz>/browser-extension"
    COMMENT "Copying bundled browser setup assets")
install(FILES ${BLITZ_EXTENSION_SOURCES} DESTINATION share/blitz/browser-extension)

# Ship browser runtime assets only; native executables and per-user host
# registration are separate because an extension cannot install its own native host.
add_custom_target(browser_extension_package
    COMMAND ${CMAKE_COMMAND} -E tar cf ${CMAKE_CURRENT_BINARY_DIR}/blitz-browser-extension.zip --format=zip
        ${BLITZ_EXTENSION_FILES}
    WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR}/browser-extension
    COMMENT "Packaging the loadable Blitz Chromium extension")

include(CTest)
if(BUILD_TESTING)
    if(BLITZ_UPDATER)
        add_test(NAME updater COMMAND "${BLITZ_GO}" test ./...)
        set_tests_properties(updater PROPERTIES WORKING_DIRECTORY "${UPDATER_DIR}" TIMEOUT 180)
    endif()
    add_test(NAME cli_version COMMAND blitz --version)
    set_tests_properties(cli_version PROPERTIES PASS_REGULAR_EXPRESSION "^Blitz ${PROJECT_VERSION}")
    add_executable(browser_setup_tests tests/browser_setup_test.c)
    target_link_libraries(browser_setup_tests PRIVATE blitz_bridge)
    add_test(NAME browser_setup COMMAND browser_setup_tests ${CMAKE_CURRENT_BINARY_DIR}/browser-setup-test-data $<TARGET_FILE:blitz>)
    add_executable(client_service_tests tests/client_service_test.c)
    target_link_libraries(client_service_tests PRIVATE blitz_bridge)
    add_test(NAME service_compatibility COMMAND client_service_tests ${CMAKE_CURRENT_BINARY_DIR}/service-compatibility-test-data)
    set_tests_properties(service_compatibility PROPERTIES TIMEOUT 45)
    find_program(BLITZ_NODE_EXECUTABLE NAMES node nodejs)
    if(BLITZ_NODE_EXECUTABLE)
        add_test(NAME browser_extension COMMAND ${BLITZ_NODE_EXECUTABLE} --test ${CMAKE_CURRENT_SOURCE_DIR}/tests/extension_test.mjs)
    endif()
    add_executable(hash_tests tests/hash_test.c)
    target_link_libraries(hash_tests PRIVATE blitz_core)
    add_test(NAME hash_integrity COMMAND hash_tests ${CMAKE_CURRENT_BINARY_DIR}/hash-test-data)
    set_tests_properties(hash_integrity PROPERTIES TIMEOUT 30)
    if(TARGET blitz_tui)
        add_executable(tui_render_tests tests/tui_render_test.c)
        target_link_libraries(tui_render_tests PRIVATE blitz_tui)
        add_test(NAME tui_render COMMAND tui_render_tests)
    endif()
    add_executable(tui_model_tests tests/tui_model_test.c tui_model.c)
    target_link_libraries(tui_model_tests PRIVATE blitz_core)
    add_test(NAME tui_model COMMAND tui_model_tests)
    add_executable(thread_tests tests/thread_test.c thread.c)
    target_include_directories(thread_tests PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
    target_compile_definitions(thread_tests PRIVATE BLITZ_THREAD_TESTING)
    target_link_libraries(thread_tests PRIVATE Threads::Threads)
    add_test(NAME thread_pool COMMAND thread_tests)
    set_tests_properties(thread_pool PROPERTIES TIMEOUT 30)

    add_executable(storage_tests tests/storage_test.c)
    target_link_libraries(storage_tests PRIVATE blitz_core)
    add_test(NAME storage_helpers COMMAND storage_tests ${CMAKE_CURRENT_BINARY_DIR}/storage-test-data)
    set_tests_properties(storage_helpers PROPERTIES TIMEOUT 30)

    add_executable(settings_tests tests/settings_test.c)
    target_link_libraries(settings_tests PRIVATE blitz_core)
    add_test(NAME persistent_settings COMMAND settings_tests ${CMAKE_CURRENT_BINARY_DIR}/settings-test-data)
    set_tests_properties(persistent_settings PROPERTIES TIMEOUT 30)

    option(BLITZ_NETWORK_TESTS "Build the local-server network tests" ON)
    if(BLITZ_NETWORK_TESTS)
        find_package(Python3 COMPONENTS Interpreter REQUIRED)
        add_test(NAME browser_installer COMMAND ${Python3_EXECUTABLE} -B ${CMAKE_CURRENT_SOURCE_DIR}/tests/installer_test.py)
        add_executable(browser_core_tests tests/browser_core_test.c)
        target_link_libraries(browser_core_tests PRIVATE blitz_core)
        add_test(NAME browser_integration COMMAND ${Python3_EXECUTABLE}
            ${CMAKE_CURRENT_SOURCE_DIR}/tests/browser_integration.py $<TARGET_FILE:blitz> $<TARGET_FILE:blitz_native_host> $<TARGET_FILE:browser_core_tests>)
        set_tests_properties(browser_integration PROPERTIES TIMEOUT 150)
        add_executable(net_tests tests/net_test.c)
        target_link_libraries(net_tests PRIVATE blitz_core)
        add_test(NAME network_helper
                COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tests/net_server.py
                        $<TARGET_FILE:net_tests>)
        set_tests_properties(network_helper PROPERTIES TIMEOUT 45)

        option(BLITZ_TUI_TERMINAL_TESTS "Run POSIX dashboard terminal tests (requires Python pyte)" OFF)
        if(TARGET blitz_tui AND UNIX AND BLITZ_TUI_TERMINAL_TESTS)
            add_executable(blitz_tui_fixture main.c console.c tests/console_services.c)
            target_compile_definitions(blitz_tui_fixture PRIVATE BLITZ_CONSOLE_TESTING BLITZ_HAS_TUI BLITZ_VERSION="${PROJECT_VERSION}")
            target_link_libraries(blitz_tui_fixture PRIVATE blitz_tui)
            add_test(NAME tui_terminal COMMAND ${Python3_EXECUTABLE}
                ${CMAKE_CURRENT_SOURCE_DIR}/tests/tui_pty_test.py $<TARGET_FILE:blitz_tui_fixture> $<TARGET_FILE:downloader_tests> $<TARGET_FILE:blitz>)
            set_tests_properties(tui_terminal PROPERTIES TIMEOUT 120)
        endif()

        add_executable(blitz_console_tests main.c console.c tests/console_services.c)
        target_compile_definitions(blitz_console_tests PRIVATE BLITZ_CONSOLE_TESTING BLITZ_VERSION="${PROJECT_VERSION}")
        target_link_libraries(blitz_console_tests PRIVATE blitz_bridge)
        add_executable(downloader_tests tests/downloader_test.c)
        target_link_libraries(downloader_tests PRIVATE blitz_core)
        add_test(NAME persistent_downloader
                COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tests/download_server.py
                        $<TARGET_FILE:downloader_tests> $<TARGET_FILE:blitz> $<TARGET_FILE:blitz_console_tests>)
        # The suite runs multiple child processes with their own bounded waits.
        # Windows runners can exceed three minutes across the full sequence.
        if(WIN32)
            set_tests_properties(persistent_downloader PROPERTIES TIMEOUT 360)
        else()
            set_tests_properties(persistent_downloader PROPERTIES TIMEOUT 180)
        endif()
    endif()
endif()

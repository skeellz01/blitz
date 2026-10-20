cmake_minimum_required(VERSION 4.2)
project(blitz C)

set(CMAKE_C_STANDARD 17)
set(CMAKE_C_STANDARD_REQUIRED ON)
if(MSVC)
    add_compile_options(/utf-8)
endif()

find_package(Threads REQUIRED)
find_package(CURL 7.85 REQUIRED)

add_library(blitz_core STATIC downloader.c db.c file.c net.c thread.c settings.c actions.c)
target_include_directories(blitz_core PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})
target_link_libraries(blitz_core PUBLIC Threads::Threads CURL::libcurl)
if(WIN32)
    target_link_libraries(blitz_core PUBLIC shell32 ole32 uuid user32 advapi32)
endif()
add_executable(blitz main.c console.c)
target_link_libraries(blitz PRIVATE blitz_core)

include(CTest)
if(BUILD_TESTING)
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
        add_executable(net_tests tests/net_test.c)
        target_link_libraries(net_tests PRIVATE blitz_core)
        add_test(NAME network_helper
                COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tests/net_server.py
                        $<TARGET_FILE:net_tests>)
        set_tests_properties(network_helper PROPERTIES TIMEOUT 45)

        add_executable(blitz_console_tests main.c console.c tests/console_services.c)
        target_compile_definitions(blitz_console_tests PRIVATE BLITZ_CONSOLE_TESTING)
        target_link_libraries(blitz_console_tests PRIVATE blitz_core)
        add_executable(downloader_tests tests/downloader_test.c)
        target_link_libraries(downloader_tests PRIVATE blitz_core)
        add_test(NAME persistent_downloader
                COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tests/download_server.py
                        $<TARGET_FILE:downloader_tests> $<TARGET_FILE:blitz> $<TARGET_FILE:blitz_console_tests>)
        set_tests_properties(persistent_downloader PROPERTIES TIMEOUT 180)
    endif()
endif()

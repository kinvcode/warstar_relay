cmake_minimum_required(VERSION 3.16)

project(warstar_relay VERSION 2.0.0 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

set(CMAKE_AUTOMOC ON)

if(MSVC)
    add_compile_options(/utf-8 /W4)
else()
    add_compile_options(-Wall -Wextra -Wpedantic)
endif()

find_package(Qt6 6.2 REQUIRED COMPONENTS Core Network)

add_library(warstar_relay_core STATIC
    src/relayprotocol.h
    src/relayprotocol.cpp
    src/relayfilelogger.h
    src/relayfilelogger.cpp
    src/relayserver.h
    src/relayserver.cpp
)
target_include_directories(warstar_relay_core PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/src")
target_link_libraries(warstar_relay_core PUBLIC Qt6::Core Qt6::Network)

add_executable(warstar_relay
    src/main.cpp
)
target_link_libraries(warstar_relay PRIVATE warstar_relay_core)

include(GNUInstallDirs)
install(TARGETS warstar_relay RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR})

option(WARSTAR_RELAY_BUILD_TESTS "Build warstar_relay unit tests" ON)
if(WARSTAR_RELAY_BUILD_TESTS)
    find_package(Qt6 6.2 QUIET COMPONENTS Test)
    if(Qt6Test_FOUND)
        enable_testing()
        add_executable(warstar_relay_tests
            tests/relay_test.cpp
        )
        target_link_libraries(warstar_relay_tests PRIVATE warstar_relay_core Qt6::Test)
        add_test(NAME warstar_relay_tests COMMAND warstar_relay_tests)
    else()
        message(STATUS "Qt6::Test not found; skipping warstar_relay_tests target")
    endif()
endif()

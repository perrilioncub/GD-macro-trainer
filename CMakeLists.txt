cmake_minimum_required(VERSION 3.21)
set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

project(GDR2Trainer VERSION 1.0.0)

add_library(${PROJECT_NAME} SHARED main.cpp)

if (NOT DEFINED ENV{GEODE_SDK})
    message(FATAL_ERROR "GEODE_SDK not set")
endif()

add_subdirectory($ENV{GEODE_SDK} ${CMAKE_CURRENT_BINARY_DIR}/geode)

include(FetchContent)
FetchContent_Declare(
    libGDR
    GIT_REPOSITORY https://github.com/maxnut/GDReplayFormat.git
    GIT_TAG        gdr2
)
FetchContent_MakeAvailable(libGDR)

target_link_libraries(${PROJECT_NAME} libGDR)

setup_geode_mod(${PROJECT_NAME})

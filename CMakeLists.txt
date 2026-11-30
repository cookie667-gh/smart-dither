cmake_minimum_required(VERSION 3.20)
project(smart_dither VERSION 8.0.1 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

if(MSVC)
    set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
endif()

add_library(smartdither_core_static STATIC src/smartdither_core.cpp)
target_include_directories(smartdither_core_static PUBLIC include)

add_library(smartdither_core SHARED src/smartdither_core.cpp)
target_include_directories(smartdither_core PUBLIC include)
target_compile_definitions(smartdither_core PRIVATE SMARTDITHER_BUILD_DLL)

add_executable(smart-dither src/smartdither_cli.cpp)
target_include_directories(smart-dither PRIVATE include third_party)
target_link_libraries(smart-dither PRIVATE smartdither_core_static)

foreach(tgt smartdither_core_static smartdither_core smart-dither)
    if(MSVC)
        target_compile_options(${tgt} PRIVATE /O2 /W3 /D_CRT_SECURE_NO_WARNINGS)
    else()
        target_compile_options(${tgt} PRIVATE -O3 -Wall -Wextra -pthread)
        target_link_options(${tgt} PRIVATE -pthread)
    endif()
endforeach()

if(NOT WIN32)
    target_link_libraries(smart-dither PRIVATE dl)
endif()

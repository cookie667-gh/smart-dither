cmake_minimum_required(VERSION 3.20)
project(smart_dither VERSION 0.8.4 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

if(MSVC)
    set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
endif()

find_package(Threads REQUIRED)

add_library(smartdither_core_static STATIC src/smartdither_core.cpp)
target_include_directories(smartdither_core_static PUBLIC include)

add_library(smartdither_core SHARED src/smartdither_core.cpp)
target_include_directories(smartdither_core PUBLIC include)
target_compile_definitions(smartdither_core PRIVATE SMARTDITHER_BUILD_DLL)
set_target_properties(smartdither_core PROPERTIES
    CXX_VISIBILITY_PRESET hidden
    VISIBILITY_INLINES_HIDDEN ON
)

add_executable(smart-dither
    src/smartdither_cli.cpp
    src/sd_paper_cleanup.cpp
    src/sd_paper_background.cpp
    src/sd_image_io.cpp
)
target_include_directories(smart-dither PRIVATE include third_party)
target_compile_definitions(smart-dither PRIVATE SMARTDITHER_VERSION="${PROJECT_VERSION}")
target_link_libraries(smart-dither PRIVATE smartdither_core_static)

foreach(tgt smartdither_core_static smartdither_core smart-dither)
    target_link_libraries(${tgt} PRIVATE Threads::Threads)
    if(MSVC)
        if(tgt STREQUAL "smart-dither")
            target_compile_options(${tgt} PRIVATE /O2 /W3 /D_CRT_SECURE_NO_WARNINGS)
        else()
            target_compile_options(${tgt} PRIVATE /O2 /W4 /D_CRT_SECURE_NO_WARNINGS)
        endif()
    else()
        target_compile_options(${tgt} PRIVATE -O3 -Wall -Wextra -Wshadow)
    endif()
endforeach()

if(NOT WIN32)
    target_link_libraries(smart-dither PRIVATE ${CMAKE_DL_LIBS})
endif()

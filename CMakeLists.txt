cmake_minimum_required(VERSION 3.23)
project(RevengeProviders LANGUAGES CXX)

if(NOT WIN32 OR NOT MSVC OR NOT CMAKE_SIZEOF_VOID_P EQUAL 8)
    message(FATAL_ERROR "Revenge providers require Windows x64 and the MSVC ABI")
endif()

set(REVENGE_CARGO_TARGET "${CMAKE_CURRENT_SOURCE_DIR}/target" CACHE PATH
    "Cargo target directory after building the Revenge library targets")
set(GDK_XBOX_INCLUDE "" CACHE PATH "Authorised Microsoft GDKX xbox/include directory")
set(CMAKE_RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/providers")

if(GDK_XBOX_INCLUDE)
    foreach(header gen9/d3d12_xs.h gen9/dstorage_xs.h gen9/xg_xs.h mf_x/xapu.h)
        if(NOT EXISTS "${GDK_XBOX_INCLUDE}/${header}")
            message(FATAL_ERROR "The configured GDKX include directory is missing ${header}")
        endif()
    endforeach()
endif()

add_subdirectory(providers/graphics/development)

add_library(revenge_audio STATIC providers/audio/playback.cpp)
target_compile_features(revenge_audio PUBLIC cxx_std_17)
target_compile_definitions(revenge_audio PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
target_include_directories(revenge_audio PUBLIC providers/audio)
target_link_libraries(revenge_audio PUBLIC xaudio2 ole32 avrt)

if(GDK_XBOX_INCLUDE)
    add_subdirectory(providers/directstorage)
endif()

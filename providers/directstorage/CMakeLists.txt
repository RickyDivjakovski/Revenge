cmake_minimum_required(VERSION 3.23)
project(RevengeDirectStorage LANGUAGES CXX)

if(NOT MSVC OR NOT CMAKE_SIZEOF_VOID_P EQUAL 8)
    message(FATAL_ERROR "The DirectStorage provider requires the Windows x64 MSVC ABI")
endif()

add_library(scarlett_fence STATIC ../graphics/scarlett_fence.cpp ../graphics/desktop_fence.cpp)
target_compile_features(scarlett_fence PRIVATE cxx_std_17)
target_compile_definitions(scarlett_fence PRIVATE WIN32_LEAN_AND_MEAN NOMINMAX)
target_include_directories(scarlett_fence PUBLIC ../graphics)
target_include_directories(scarlett_fence SYSTEM PRIVATE "${GDK_XBOX_INCLUDE}/gen9")
target_link_libraries(scarlett_fence PRIVATE d3d12 dxgi bcrypt)

add_library(xcrdapi SHARED provider.cpp exports.def)
target_compile_features(xcrdapi PRIVATE cxx_std_17)
target_compile_definitions(xcrdapi PRIVATE WIN32_LEAN_AND_MEAN NOMINMAX)
target_include_directories(xcrdapi SYSTEM PRIVATE "${GDK_XBOX_INCLUDE}/gen9" "${GDK_XBOX_INCLUDE}")
if(NOT REVENGE_CARGO_TARGET)
    get_filename_component(REVENGE_CARGO_TARGET "${CMAKE_CURRENT_SOURCE_DIR}/../../target" ABSOLUTE)
endif()
set(rust_native_libraries ntdll userenv ws2_32 dbghelp synchronization)
set(revenge_codecs "${REVENGE_CARGO_TARGET}/$<IF:$<CONFIG:Debug>,debug,release>/examples/revenge_inflate.lib"
    ${rust_native_libraries})
target_link_libraries(xcrdapi PRIVATE scarlett_fence ${revenge_codecs})

add_library(xapu SHARED ../audio/xapu.cpp ../audio/xapu.def)
target_compile_features(xapu PRIVATE cxx_std_17)
target_compile_definitions(xapu PRIVATE WIN32_LEAN_AND_MEAN NOMINMAX)
target_include_directories(xapu SYSTEM PRIVATE "${GDK_XBOX_INCLUDE}")
target_link_libraries(xapu PRIVATE ${revenge_codecs} avrt)

add_library(xg_xs SHARED ../graphics/xg_linear.cpp ../graphics/xg_linear.def)
target_compile_features(xg_xs PRIVATE cxx_std_17)
target_compile_definitions(xg_xs PRIVATE WIN32_LEAN_AND_MEAN NOMINMAX)
target_include_directories(xg_xs SYSTEM PRIVATE "${GDK_XBOX_INCLUDE}/gen9")

# Cargo renames its cdylib example artifacts after linking. Import libraries
# for development apps must record the DLL filenames used at deployment.
foreach(provider xmem d3d12_xs)
    set(import_library "${CMAKE_CURRENT_BINARY_DIR}/${provider}-imports.lib")
    add_custom_command(OUTPUT "${import_library}"
        COMMAND "${CMAKE_AR}" /nologo /machine:x64
            "/def:${CMAKE_CURRENT_SOURCE_DIR}/${provider}.def" "/out:${import_library}"
        DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/${provider}.def" VERBATIM)
    list(APPEND provider_imports "${import_library}")
endforeach()
add_custom_target(development_imports DEPENDS ${provider_imports})
add_dependencies(xcrdapi development_imports)
target_link_libraries(xcrdapi PRIVATE "${CMAKE_CURRENT_BINARY_DIR}/xmem-imports.lib")

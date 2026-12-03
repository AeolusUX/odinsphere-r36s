# SPDX-License-Identifier: GPL-3.0-or-later
set(OSRT_DCRT_DIR "${PROJECT_SOURCE_DIR}/reference-dcrt")
find_path(OSRT_SDL2_INCLUDE_DIR SDL.h PATH_SUFFIXES SDL2
    NO_CMAKE_FIND_ROOT_PATH REQUIRED)
find_path(OSRT_GLES_INCLUDE_DIR GLES3/gl31.h
    NO_CMAKE_FIND_ROOT_PATH REQUIRED)

# dcrt's build assumes it owns the top-level CMake project. Build the same
# converter and its dependencies from the existing checkout.
set(DCRT_DEPS "${OSRT_DCRT_DIR}/third_party")
set(ENABLE_GLSLANG_BINARIES OFF CACHE BOOL "" FORCE)
set(ENABLE_HLSL OFF CACHE BOOL "" FORCE)
set(GLSLANG_TESTS OFF CACHE BOOL "" FORCE)
set(GLSLANG_ENABLE_INSTALL OFF CACHE BOOL "" FORCE)
set(ENABLE_OPT OFF CACHE BOOL "" FORCE)
set(SPIRV_CROSS_CLI OFF CACHE BOOL "" FORCE)
set(SPIRV_CROSS_ENABLE_TESTS OFF CACHE BOOL "" FORCE)
set(SPIRV_CROSS_ENABLE_HLSL OFF CACHE BOOL "" FORCE)
set(SPIRV_CROSS_ENABLE_MSL OFF CACHE BOOL "" FORCE)
set(SPIRV_CROSS_ENABLE_CPP OFF CACHE BOOL "" FORCE)
set(SPIRV_CROSS_ENABLE_REFLECT OFF CACHE BOOL "" FORCE)
set(SPIRV_CROSS_ENABLE_C_API OFF CACHE BOOL "" FORCE)
set(SPIRV_CROSS_ENABLE_UTIL OFF CACHE BOOL "" FORCE)
set(SPIRV_CROSS_SKIP_INSTALL ON CACHE BOOL "" FORCE)
add_subdirectory("${DCRT_DEPS}/glslang" dcrt-glslang EXCLUDE_FROM_ALL)
add_subdirectory("${DCRT_DEPS}/SPIRV-Cross" dcrt-spirv-cross EXCLUDE_FROM_ALL)
add_subdirectory("${DCRT_DEPS}/fmt" dcrt-fmt EXCLUDE_FROM_ALL)

set(DCRT_RECOMPILER "${DCRT_DEPS}/vita3k")
file(GLOB DCRT_SHADER_SOURCES
    "${DCRT_RECOMPILER}/shader/src/*.cpp"
    "${DCRT_RECOMPILER}/shader/src/translator/*.cpp")
add_library(osrt_dcrt_translator STATIC
    "${OSRT_DCRT_DIR}/src/shader/gxp_glsl.cpp"
    ${DCRT_SHADER_SOURCES}
    "${DCRT_RECOMPILER}/gxm/src/gxp.cpp"
    "${DCRT_RECOMPILER}/gxm/src/color.cpp"
    "${DCRT_RECOMPILER}/gxm/src/textures.cpp"
    "${DCRT_RECOMPILER}/gxm/src/attributes.cpp"
    "${DCRT_RECOMPILER}/gxm/src/stream.cpp"
    "${DCRT_RECOMPILER}/renderer/src/texture/format.cpp"
    "${DCRT_RECOMPILER}/renderer/src/texture/pvrt-dec.cpp")
target_include_directories(osrt_dcrt_translator PUBLIC
    "${OSRT_DCRT_DIR}/src/vita3k_shim"
    "${DCRT_RECOMPILER}/shader/include"
    "${DCRT_RECOMPILER}/gxm/include"
    "${DCRT_RECOMPILER}/features/include"
    "${DCRT_RECOMPILER}/util/include"
    "${DCRT_RECOMPILER}/renderer/include")
target_compile_options(osrt_dcrt_translator PRIVATE -include cassert)
target_compile_definitions(osrt_dcrt_translator PRIVATE DCRT_GLES=1 DCRT_GLSL_ES_VERSION=310)
set_target_properties(osrt_dcrt_translator PROPERTIES CXX_STANDARD 23 CXX_STANDARD_REQUIRED ON)
target_link_libraries(osrt_dcrt_translator PUBLIC fmt::fmt PRIVATE SPIRV spirv-cross-glsl)

add_library(osrt_dcrt_gxm STATIC
    "${PROJECT_SOURCE_DIR}/src/dcrt_gxm.cpp"
    "${PROJECT_SOURCE_DIR}/src/etc2_cache.cpp"
    "${OSRT_DCRT_DIR}/src/gxm/gl.cpp"
    "${OSRT_DCRT_DIR}/src/gxm/texture.cpp"
    "${OSRT_DCRT_DIR}/src/nid_lookup.c"
    "${OSRT_DCRT_DIR}/src/nid_db.c"
    "${OSRT_DCRT_DIR}/src/hle_audio.c"
    "${OSRT_DCRT_DIR}/src/hle_ngs.c"
    "${OSRT_DCRT_DIR}/src/video.c")
file(GLOB OSRT_ATRAC9_SOURCES CONFIGURE_DEPENDS "${DCRT_DEPS}/libatrac9/*.c")
target_sources(osrt_dcrt_gxm PRIVATE ${OSRT_ATRAC9_SOURCES})
target_include_directories(osrt_dcrt_gxm PRIVATE
    "${PROJECT_SOURCE_DIR}/src" "${OSRT_DCRT_DIR}/src"
    "${OSRT_SDL2_INCLUDE_DIR}" "${OSRT_GLES_INCLUDE_DIR}")
if(CMAKE_LIBRARY_ARCHITECTURE)
    target_include_directories(osrt_dcrt_gxm PRIVATE
        "/usr/include/${CMAKE_LIBRARY_ARCHITECTURE}/SDL2")
endif()
set_target_properties(osrt_dcrt_gxm PROPERTIES CXX_STANDARD 23 CXX_STANDARD_REQUIRED ON)
target_link_libraries(osrt_dcrt_gxm PRIVATE osrt_dcrt_translator Threads::Threads ${CMAKE_DL_LIBS} m)

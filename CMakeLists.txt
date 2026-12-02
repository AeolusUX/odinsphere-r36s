cmake_minimum_required(VERSION 3.16)
project(osrt LANGUAGES C)

if(CMAKE_SYSTEM_PROCESSOR MATCHES "^(arm|armv7.*|armhf)$")
    set(OSRT_DCRT_GXM_DEFAULT ON)
else()
    set(OSRT_DCRT_GXM_DEFAULT OFF)
endif()
option(OSRT_DCRT_GXM "Build with the dcrt GLES renderer and GXP translator" ${OSRT_DCRT_GXM_DEFAULT})
option(OSRT_STATIC_CXX_RUNTIME "Statically link the GNU C++ runtime in ARM diagnostic builds" ON)

find_library(OSRT_ZLIB_LIBRARY NAMES z libz.so.1
    PATHS "/usr/lib/${CMAKE_LIBRARY_ARCHITECTURE}"
    NO_DEFAULT_PATH NO_CMAKE_FIND_ROOT_PATH REQUIRED)

find_package(Threads REQUIRED)
add_library(osrt_elf STATIC src/elf.c src/loader.c src/hle.c src/module.c
    src/ult.c src/gxm.c src/gxp.c src/gles.c src/raster.c src/net.c src/thread.c src/io.c
    src/ngs.c)
target_include_directories(osrt_elf PUBLIC include)
target_compile_features(osrt_elf PUBLIC c_std_11)
target_link_libraries(osrt_elf PUBLIC ${OSRT_ZLIB_LIBRARY} Threads::Threads ${CMAKE_DL_LIBS})

if(OSRT_DCRT_GXM)
    enable_language(CXX)
    include(cmake/dcrt-gxm.cmake)
    target_compile_definitions(osrt_elf PRIVATE OSRT_DCRT_GXM=1)
    target_include_directories(osrt_elf PRIVATE "${OSRT_DCRT_DIR}/src")
    target_link_libraries(osrt_elf PRIVATE osrt_dcrt_gxm)
endif()

add_executable(osrt-audit tools/osrt-audit.c)
target_link_libraries(osrt-audit PRIVATE osrt_elf)
if(OSRT_STATIC_CXX_RUNTIME AND OSRT_DCRT_GXM AND CMAKE_SYSTEM_PROCESSOR MATCHES "^(arm|armv7.*|armhf)$"
   AND CMAKE_CXX_COMPILER_ID STREQUAL "GNU")
    target_link_options(osrt-audit PRIVATE -static-libstdc++ -static-libgcc)
endif()


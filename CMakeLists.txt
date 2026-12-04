cmake_minimum_required(VERSION 3.16)
project(osrt LANGUAGES C)

# As in dcrt: an unoptimised build is several times slower on the handheld.
if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
    set(CMAKE_BUILD_TYPE Release CACHE STRING "Build type" FORCE)
endif()

if(CMAKE_SYSTEM_PROCESSOR MATCHES "^(arm|armv7.*|armhf)$")
    set(OSRT_DCRT_GXM_DEFAULT ON)
else()
    set(OSRT_DCRT_GXM_DEFAULT OFF)
endif()
option(OSRT_DCRT_GXM "Build with the dcrt GLES renderer and GXP translator" ${OSRT_DCRT_GXM_DEFAULT})
option(OSRT_STATIC_CXX_RUNTIME "Statically link the GNU C++ runtime in ARM diagnostic builds" ON)
option(OSRT_ETC2_ENCODER "Build the separate ETC2 cache encoder for PortMaster" OFF)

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

add_executable(osrt-audit tools/osrt-audit.c src/ui_text.c)
target_link_libraries(osrt-audit PRIVATE osrt_elf)
# The build's git commit, printed at startup for bug reports (as in dcrt).
execute_process(COMMAND git describe --always --dirty --abbrev=7
    WORKING_DIRECTORY "${PROJECT_SOURCE_DIR}" OUTPUT_VARIABLE OSRT_GIT
    OUTPUT_STRIP_TRAILING_WHITESPACE ERROR_QUIET)
if(NOT OSRT_GIT)
    set(OSRT_GIT unknown)
endif()
target_compile_definitions(osrt-audit PRIVATE "OSRT_VERSION=\"${OSRT_GIT}\"")
if(OSRT_DCRT_GXM)
    target_sources(osrt-audit PRIVATE src/cache_notice.c)
    target_include_directories(osrt-audit PRIVATE "${OSRT_DCRT_DIR}/src")
    target_compile_definitions(osrt-audit PRIVATE OSRT_DCRT_GXM=1)
endif()
if(OSRT_STATIC_CXX_RUNTIME AND OSRT_DCRT_GXM AND CMAKE_SYSTEM_PROCESSOR MATCHES "^(arm|armv7.*|armhf)$"
   AND CMAKE_CXX_COMPILER_ID STREQUAL "GNU")
    target_link_options(osrt-audit PRIVATE -static-libstdc++ -static-libgcc)
endif()

if(OSRT_ETC2_ENCODER)
    enable_language(CXX)
    include(FetchContent)
    FetchContent_Declare(etc2comp
        GIT_REPOSITORY https://github.com/google/etc2comp.git
        GIT_TAG 39422c1aa2f4889d636db5790af1d0be6ff3a226
        SOURCE_SUBDIR EtcLib)
    FetchContent_MakeAvailable(etc2comp)
    configure_file("${etc2comp_SOURCE_DIR}/LICENSE" etc2comp-LICENSE.txt COPYONLY)

    set(ETCPAK_DIR "${PROJECT_SOURCE_DIR}/third_party/etcpak")
    add_library(etcpak_lite STATIC "${ETCPAK_DIR}/ProcessRGB.cpp" "${ETCPAK_DIR}/Decode.cpp"
        "${ETCPAK_DIR}/Tables.cpp" "${ETCPAK_DIR}/Dither.cpp" "${ETCPAK_DIR}/bcdec.c")
    target_compile_features(etcpak_lite PRIVATE cxx_std_17)
    target_compile_options(etcpak_lite PRIVATE -O3)
    target_include_directories(etcpak_lite PUBLIC "${ETCPAK_DIR}")
    # One encoder binary: the first-exit capture encoder and the pre-launch
    # build from the game archives (--from-game), both with etcpak; etc2comp
    # is kept for --from-game --bench comparisons.
    add_executable(osrt-etc2-build tools/osrt-etc2-build.cpp tools/osrt-etc2-prebuild.cpp src/etc2_cache.cpp)
    target_compile_features(osrt-etc2-build PRIVATE cxx_std_20)
    target_include_directories(osrt-etc2-build PRIVATE src
        "${etc2comp_SOURCE_DIR}/EtcLib/Etc" "${etc2comp_SOURCE_DIR}/EtcLib/EtcCodec")
    target_link_libraries(osrt-etc2-build PRIVATE EtcLib etcpak_lite Threads::Threads)
    configure_file("${ETCPAK_DIR}/LICENSE.txt" etcpak-LICENSE.txt COPYONLY)
endif()


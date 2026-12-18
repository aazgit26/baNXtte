# The GBA games: mGBA's core alone (gba/fetch.sh has put the widescreen renderer on it), and frontend/gba_player.cpp
# on top of it, as the library gba.
set(SSR_MGBA "${CMAKE_SOURCE_DIR}/build-switch/mgba" CACHE PATH "The mGBA source made by gba/fetch.sh")
if(NOT EXISTS "${SSR_MGBA}/.banxtte")
    message(FATAL_ERROR "No mGBA source in ${SSR_MGBA}: gba/fetch.sh makes it")
endif()
foreach(opt BUILD_QT BUILD_SDL BUILD_LIBRETRO BUILD_GL BUILD_GLES2 BUILD_GLES3 BUILD_SHARED BUILD_PYTHON
            BUILD_TEST BUILD_SUITE BUILD_CINEMA BUILD_EXAMPLE BUILD_PERF BUILD_UPDATER BUILD_DOCGEN BUILD_HEADLESS BUILD_ROM_TEST
            USE_FFMPEG USE_LUA USE_SQLITE3 USE_ELF USE_EPOXY USE_DISCORD_RPC USE_LIBZIP USE_MINIZIP USE_ZLIB USE_PNG
            USE_FREETYPE USE_LZMA USE_EDITLINE USE_JSON_C USE_GDB_STUB ENABLE_GDB_STUB ENABLE_DEBUGGERS ENABLE_SCRIPTING M_CORE_GB)
    set(${opt} OFF CACHE BOOL "" FORCE)
endforeach()
foreach(opt BUILD_STATIC M_CORE_GBA SKIP_GIT)
    set(${opt} ON CACHE BOOL "" FORCE)
endforeach()
if(SSR_SWITCH)
    set(SWITCH ON) # (mGBA's own name for it)
endif()
add_subdirectory("${SSR_MGBA}" mgba EXCLUDE_FROM_ALL)
target_compile_definitions(mgba PRIVATE crc32=ssr_mgba_crc32) # (zlib, which libcurl brings, has one too)

find_package(Python3 REQUIRED COMPONENTS Interpreter)
file(GLOB SSR_WIDE_PATCHES CONFIGURE_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/wide-patches/*")
file(MAKE_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/gen")
add_custom_command(OUTPUT "${CMAKE_CURRENT_BINARY_DIR}/gen/gba_patches.h"
    COMMAND Python3::Interpreter "${CMAKE_CURRENT_SOURCE_DIR}/embed_patches.py" "${CMAKE_CURRENT_SOURCE_DIR}/wide-patches"
        "${CMAKE_CURRENT_BINARY_DIR}/gen/gba_patches.h"
    DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/embed_patches.py" ${SSR_WIDE_PATCHES}
    VERBATIM)

add_library(gba STATIC "${CMAKE_SOURCE_DIR}/frontend/gba_player.cpp" "${CMAKE_CURRENT_BINARY_DIR}/gen/gba_patches.h")
target_include_directories(gba PRIVATE "${CMAKE_SOURCE_DIR}/frontend" "${CMAKE_CURRENT_BINARY_DIR}/gen")
# (mGBA's structures depend on how it was built.)
get_target_property(SSR_MGBA_DEFS mgba COMPILE_DEFINITIONS)
target_compile_definitions(gba PRIVATE ${SSR_MGBA_DEFS} SSR_RA_VERSION="${SSR_VERSION}")
target_link_libraries(gba PRIVATE mgba core)

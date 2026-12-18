cmake_minimum_required(VERSION 3.16)
# baNXtte: a Nintendo Switch program (build.sh). The same sources also build for Linux, only to test
# them (tests/): the game list and the .nro are the Switch's alone.
project(banxtte LANGUAGES C CXX ASM)

set(SSR_GENERATED_DIR "${CMAKE_CURRENT_SOURCE_DIR}/gen" CACHE PATH "The game tables (build.sh)")
set(SSR_VERSION "1.0.0")

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
if(NOT CMAKE_BUILD_TYPE)
    set(CMAKE_BUILD_TYPE Release)
endif()

# devkitPro's toolchain file ($DEVKITPRO/cmake/Switch.cmake) sets NINTENDO_SWITCH.
if(NINTENDO_SWITCH OR CMAKE_SYSTEM_NAME STREQUAL "NintendoSwitch")
    set(SSR_SWITCH ON)
    if(NOT DEVKITPRO)
        set(DEVKITPRO "$ENV{DEVKITPRO}")
    endif()
    if(NOT DEVKITPRO)
        set(DEVKITPRO /opt/devkitpro)
    endif()
    # (Before mGBA, gba/, looks for the computer's own.)
    if(NOT PKG_CONFIG_EXECUTABLE)
        find_program(PKG_CONFIG_EXECUTABLE NAMES aarch64-none-elf-pkg-config
            HINTS "${DEVKITPRO}/portlibs/switch/bin" NO_CMAKE_FIND_ROOT_PATH)
    endif()
else()
    set(SSR_SWITCH OFF)
endif()

# melonDS's core is the DS; its own frontend is not used.
set(BUILD_QT_SDL OFF CACHE BOOL "" FORCE)
option(SSR_GPU3D "OpenGL through EGL (needed by the Switch build)" ON)
set(ENABLE_OGLRENDERER ${SSR_GPU3D} CACHE BOOL "" FORCE)
option(SSR_JIT "melonDS's JIT" ON)
set(ENABLE_JIT ${SSR_JIT} CACHE BOOL "" FORCE)
set(ENABLE_GDBSTUB OFF CACHE BOOL "" FORCE)
set(ENABLE_LTO_RELEASE OFF CACHE BOOL "" FORCE)
add_subdirectory(melonDS EXCLUDE_FROM_ALL)
if(SSR_SWITCH)
    # (Its emulation thread is what limits busy places there: HeartGold's Goldenrod.)
    target_compile_options(core PRIVATE -O3)
endif()

# The games' tables (functions' addresses; no game code).
include("${SSR_GENERATED_DIR}/sources.cmake")
add_library(gamecode OBJECT ${RC_GENERATED_SOURCES})
target_include_directories(gamecode PRIVATE melonDS/src runtime "${SSR_GENERATED_DIR}")
target_compile_options(gamecode PRIVATE -O1 -g0 -fno-exceptions -fno-rtti "$<$<COMPILE_LANGUAGE:CXX>:-fno-stack-protector>"
    "$<$<COMPILE_LANGUAGE:ASM>:-Wa,-I${SSR_GENERATED_DIR}>")

# RetroAchievements' own library (MIT).
file(GLOB_RECURSE SSR_RCHEEVOS_SOURCES "${CMAKE_CURRENT_SOURCE_DIR}/frontend/thirdparty/rcheevos/src/*.c")
add_library(rcheevos STATIC ${SSR_RCHEEVOS_SOURCES})
target_include_directories(rcheevos PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/frontend/thirdparty/rcheevos/include")

# The GBA games.
add_subdirectory(gba)

add_executable(banxtte
    frontend/main.cpp
    frontend/achievements.cpp
    frontend/achievements_http.cpp
    frontend/platform.cpp
    runtime/recomp_rt.cpp
    runtime/recomp_mem.cpp
    "${SSR_GENERATED_DIR}/apps_table.cpp"
    $<TARGET_OBJECTS:gamecode>)
target_include_directories(banxtte PRIVATE melonDS/src frontend runtime "${SSR_GENERATED_DIR}")
target_compile_definitions(banxtte PRIVATE SSR_RA_VERSION="${SSR_VERSION}")
target_link_libraries(banxtte PRIVATE gba core rcheevos)
if(SSR_GPU3D)
    target_sources(banxtte PRIVATE frontend/glcontext.cpp)
    target_compile_definitions(banxtte PRIVATE SSR_GPU3D)
endif()

if(SSR_SWITCH)
    # SDL2 and libcurl from devkitPro's portlibs, linked statically with what their pkg-config files list.
    find_package(PkgConfig REQUIRED)
    pkg_check_modules(SDL2 REQUIRED sdl2)
    pkg_check_modules(SSR_SWITCH_CURL REQUIRED IMPORTED_TARGET libcurl)
    pkg_get_variable(SDL2_INCLUDEDIR sdl2 includedir)
    target_sources(banxtte PRIVATE frontend/switch_platform.cpp)
    target_include_directories(banxtte PRIVATE "${SDL2_INCLUDEDIR}" ${SDL2_STATIC_INCLUDE_DIRS})
    target_compile_options(banxtte PRIVATE ${SDL2_STATIC_CFLAGS_OTHER})
    target_compile_definitions(banxtte PRIVATE SSR_NO_PNG)
    target_include_directories(gba PRIVATE "${SDL2_INCLUDEDIR}" ${SDL2_STATIC_INCLUDE_DIRS})
    target_compile_options(gba PRIVATE ${SDL2_STATIC_CFLAGS_OTHER})
    target_link_directories(banxtte PRIVATE ${SDL2_STATIC_LIBRARY_DIRS})
    target_link_libraries(banxtte PRIVATE PkgConfig::SSR_SWITCH_CURL ${SDL2_STATIC_LIBRARIES} nx m)
    if(SSR_GPU3D)
        # (glad's loader includes <dlfcn.h>, which the Switch does not have; it is not used)
        target_include_directories(core BEFORE PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/frontend/switch_stub")
        target_include_directories(core PRIVATE ${SDL2_STATIC_INCLUDE_DIRS})
        # EGL and Mesa (SDL's OpenGL ES drawing uses them too; named here in case its
        # pkg-config file does not pass them on).
        foreach(lib EGL glapi drm_nouveau)
            find_library(SSR_SWITCH_${lib} ${lib} HINTS "${DEVKITPRO}/portlibs/switch/lib")
            if(SSR_SWITCH_${lib})
                target_link_libraries(banxtte PRIVATE "${SSR_SWITCH_${lib}}")
            endif()
        endforeach()
        target_link_libraries(banxtte PRIVATE nx)
    endif()

    # deko3D, the Switch's own graphics API (devkitPro's switch-dev has the library and uam,
    # which compiles its shaders, written in GLSL, at build time; they are then built into the
    # program as arrays): the widescreen world on the graphics chip (melonDS/src/GPU3D_WideGpu.h)
    # and a test of deko3D (frontend/dekoprobe.cpp).
    find_library(SSR_DEKO3D_LIB deko3d HINTS "${DEVKITPRO}/libnx/lib")
    find_program(SSR_UAM uam HINTS "${DEVKITPRO}/tools/bin" NO_CMAKE_FIND_ROOT_PATH)
    if(SSR_DEKO3D_LIB AND SSR_UAM)
        set(SSR_DEKO_OUT "${CMAKE_CURRENT_BINARY_DIR}/deko_shaders")
        file(MAKE_DIRECTORY "${SSR_DEKO_OUT}")
        set(SSR_DEKO_HEADERS)
        # folder:shader:stage:header[:DEFINE[,DEFINE]] (the header deko_shaders/<header>.h holds the array
        # <header>; with a DEFINE, the shader is compiled with it defined, as a variant: uam has
        # no option for that, so a copy with the #define after its first line is compiled)
        foreach(shader frontend/deko:probe_vsh:vert:probe_vsh frontend/deko:probe_fsh:frag:probe_fsh
                melonDS/src/wide_gpu:wide_vsh:vert:wide_vsh_dksh melonDS/src/wide_gpu:wide_fsh:frag:wide_fsh_dksh
                melonDS/src/wide_gpu:wide_fsh:frag:wide_fsh_texbuf_dksh:WIDE_TEXBUF
                melonDS/src/wide_gpu:wide_fsh:frag:wide_fsh_early_dksh:WIDE_EARLY
                melonDS/src/wide_gpu:wide_fsh:frag:wide_fsh_texbuf_early_dksh:WIDE_TEXBUF,WIDE_EARLY
                melonDS/src/wide_gpu:final_vsh:vert:final_vsh_dksh melonDS/src/wide_gpu:final_fsh:frag:final_fsh_dksh)
            string(REPLACE ":" ";" parts "${shader}")
            list(GET parts 0 folder)
            list(GET parts 1 name)
            list(GET parts 2 stage)
            list(GET parts 3 header)
            list(LENGTH parts nparts)
            set(src "${CMAKE_CURRENT_SOURCE_DIR}/${folder}/${name}.glsl")
            set(compiled "${src}")
            set(make_variant)
            set(compile COMMAND "${SSR_UAM}" -o "${SSR_DEKO_OUT}/${header}.dksh" -s ${stage} "${src}")
            if(nparts GREATER 4)
                list(GET parts 4 define)
                set(compiled "${SSR_DEKO_OUT}/${header}.glsl")
                set(make_variant COMMAND "${CMAKE_COMMAND}" "-DIN=${src}" "-DOUT=${compiled}" "-DDEFINE=${define}"
                    -P "${CMAKE_CURRENT_SOURCE_DIR}/tools/switch/glsl_define.cmake")
                # (A variant that does not compile leaves an empty shader, which the program
                # finds it cannot load, and does without, rather than stopping the build.)
                set(compile COMMAND sh -c "\"$0\" -o \"$1\" -s $2 \"$3\" || : > \"$1\""
                    "${SSR_UAM}" "${SSR_DEKO_OUT}/${header}.dksh" ${stage} "${compiled}")
            endif()
            add_custom_command(OUTPUT "${SSR_DEKO_OUT}/${header}.h"
                ${make_variant}
                ${compile}
                COMMAND "${CMAKE_COMMAND}" "-DIN=${SSR_DEKO_OUT}/${header}.dksh" "-DOUT=${SSR_DEKO_OUT}/${header}.h" "-DNAME=${header}"
                    -P "${CMAKE_CURRENT_SOURCE_DIR}/tools/switch/embed.cmake"
                DEPENDS "${src}" "${CMAKE_CURRENT_SOURCE_DIR}/tools/switch/embed.cmake"
                    "${CMAKE_CURRENT_SOURCE_DIR}/tools/switch/glsl_define.cmake"
                COMMENT "Compiling the shader ${header}"
                VERBATIM)
            list(APPEND SSR_DEKO_HEADERS "${SSR_DEKO_OUT}/${header}.h")
        endforeach()
        # (The core library is made in another folder, which cannot see that these headers are
        # generated here: both wait for a target that makes them instead.)
        add_custom_target(ssr_deko_shaders DEPENDS ${SSR_DEKO_HEADERS})
        target_sources(banxtte PRIVATE frontend/dekoprobe.cpp)
        add_dependencies(banxtte ssr_deko_shaders)
        target_include_directories(banxtte PRIVATE "${CMAKE_CURRENT_BINARY_DIR}")
        target_compile_definitions(banxtte PRIVATE SSR_DEKO3D)
        target_sources(core PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/melonDS/src/GPU3D_WideGpu_Deko.cpp")
        add_dependencies(core ssr_deko_shaders)
        target_include_directories(core PRIVATE "${CMAKE_CURRENT_BINARY_DIR}")
        target_compile_definitions(core PRIVATE SSR_DEKO3D)
        target_link_libraries(banxtte PRIVATE "${SSR_DEKO3D_LIB}" nx)
        message(STATUS "deko3D: ${SSR_DEKO3D_LIB}, shaders compiled by ${SSR_UAM}")
    else()
        message(STATUS "deko3D or uam not found (both come with switch-dev): the processor draws the 3D world")
    endif()


    # The .nro, with the function tables in its romfs.
    find_program(SSR_NACPTOOL nacptool HINTS "${DEVKITPRO}/tools/bin" NO_CMAKE_FIND_ROOT_PATH)
    find_program(SSR_ELF2NRO elf2nro HINTS "${DEVKITPRO}/tools/bin" NO_CMAKE_FIND_ROOT_PATH)
    if(NOT SSR_NACPTOOL OR NOT SSR_ELF2NRO)
        message(FATAL_ERROR "nacptool and elf2nro were not found in ${DEVKITPRO}/tools/bin: install switch-dev with dkp-pacman")
    endif()
    set(SSR_SWITCH_ROMFS "" CACHE PATH "Folder whose files go in the .nro's romfs")
    add_custom_target(banxtte_nro ALL
        COMMAND "${CMAKE_COMMAND}"
            "-DNACPTOOL=${SSR_NACPTOOL}" "-DELF2NRO=${SSR_ELF2NRO}"
            "-DELF=$<TARGET_FILE:banxtte>" "-DOUT=${CMAKE_CURRENT_BINARY_DIR}/baNXtte.nro"
            "-DNACP=${CMAKE_CURRENT_BINARY_DIR}/banxtte.nacp" "-DTITLE=baNXtte" "-DVERSION=${SSR_VERSION}"
            "-DICON=${CMAKE_CURRENT_SOURCE_DIR}/icon.jpg" "-DDEFAULT_ICON=${DEVKITPRO}/libnx/default_icon.jpg"
            "-DROMFS=${SSR_SWITCH_ROMFS}"
            -P "${CMAKE_CURRENT_SOURCE_DIR}/tools/switch/make_nro.cmake"
        DEPENDS banxtte
        COMMENT "Making baNXtte.nro"
        VERBATIM)
else()
    find_package(SDL2 REQUIRED)
    find_package(PNG REQUIRED)
    find_package(Threads REQUIRED)
    target_link_libraries(gba PRIVATE SDL2::SDL2)
    target_link_libraries(banxtte PRIVATE SDL2::SDL2 PNG::PNG Threads::Threads ${CMAKE_DL_LIBS})
    if(SSR_GPU3D)
        target_link_libraries(banxtte PRIVATE EGL)
    endif()
    add_executable(plain_ui EXCLUDE_FROM_ALL tests/plain_ui.cpp)
    target_include_directories(plain_ui PRIVATE frontend melonDS/src)
    target_link_libraries(plain_ui PRIVATE core Threads::Threads)
endif()

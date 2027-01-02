# NFSCVita - Need for Speed Carbon (static recompilation) -> PS Vita. ELF -> SELF -> VPK. Based on UG1VITA.
cmake_minimum_required(VERSION 3.16)

option(NFSU_RUNTIME_CHECK "Only compile the runtime sources that build without the generated code (CI)" OFF)
# gcc: VitaSDK's compiler, PGO (cmake/gcc.cmake). clang: clang and lld (cmake/vita-clang.cmake, LLVM from NFSU_LLVM),
# ThinLTO, PGO.
set(NFSU_COMPILER "gcc" CACHE STRING "Compiler: gcc (VitaSDK) or clang (LLVM)")
set_property(CACHE NFSU_COMPILER PROPERTY STRINGS gcc clang)

if(NOT DEFINED CMAKE_TOOLCHAIN_FILE)
  if(NFSU_COMPILER STREQUAL "clang")
    set(CMAKE_TOOLCHAIN_FILE "${CMAKE_SOURCE_DIR}/cmake/vita-clang.cmake" CACHE PATH "toolchain file")
  elseif(DEFINED ENV{VITASDK})
    set(CMAKE_TOOLCHAIN_FILE "$ENV{VITASDK}/share/vita.toolchain.cmake" CACHE PATH "toolchain file")
  else()
    message(FATAL_ERROR "Define the VITASDK environment variable (point at your VitaSDK root).")
  endif()
endif()

project(NFSCVita C CXX)
set(CMAKE_C_STANDARD 11)
set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
# GNU mode keeps newlib's POSIX declarations (ftruncate, strcasecmp) visible.
set(CMAKE_CXX_EXTENSIONS ON)

include("${VITASDK}/share/vita.cmake" REQUIRED)

if(NFSU_COMPILER STREQUAL "clang")
  if(NOT CMAKE_CXX_COMPILER_ID STREQUAL "Clang")
    message(FATAL_ERROR "NFSU_COMPILER=clang needs the toolchain file cmake/vita-clang.cmake")
  endif()
  set(NFSU_CLANG ON)
elseif(NFSU_COMPILER STREQUAL "gcc")
  set(NFSU_CLANG OFF)
else()
  message(FATAL_ERROR "NFSU_COMPILER must be gcc or clang")
endif()

set(VITA_APP_NAME "NFS Carbon")
set(VITA_TITLEID  "NFSCVITA0")
set(NFSU_VERSION  "0.9.3")
set(VITA_VERSION  "00.93")

option(NFSU_LOG_DEBUG        "Verbose runtime logging" OFF)
option(NFSC_CENSUS           "Memory census of the display call (include/census.h; slow, for analysis)" OFF)
option(NFSU_ASSERT_SOFT      "Log failed assertions instead of trapping" OFF)
# Profile-guided optimisation: cmake/gcc.cmake, cmake/clang.cmake.
option(NFSU_PGO_GENERATE "Instrument for a PGO profile" OFF)
option(NFSU_CSPGO_GENERATE "With NFSU_PGO_USE (clang): instrument for a context-sensitive profile" OFF)
set(NFSU_PGO_USE "" CACHE STRING "Profile to optimise with: nfsu.gcov files (gcc, a list) or an indexed .profdata (clang)")
if(NFSU_PGO_GENERATE AND NFSU_PGO_USE)
  message(FATAL_ERROR "NFSU_PGO_GENERATE and NFSU_PGO_USE exclude each other")
endif()

include(cmake/shaders.cmake)
include(cmake/sources.cmake)

nfsu_add_shaders(NFSU_SHADER_SOURCES)

# Native VP6 movies (src/nfsc/movies.cpp, vp6native.cpp from NFSUG2_VITA): the minimal FFmpeg that
# tools/vita/build_ffmpeg_vp6.py builds (LGPL, VP6 decoders only), linked when present.
set(NFSU_FFMPEG_DIR "${CMAKE_SOURCE_DIR}/build-ffmpeg-vp6/install" CACHE PATH "FFmpeg for VP6 (build_ffmpeg_vp6.py)")
set(NFSU_FFMPEG_LIBS "")
if(EXISTS "${NFSU_FFMPEG_DIR}/lib/libavcodec.a" AND EXISTS "${NFSU_FFMPEG_DIR}/lib/libavutil.a")
  # FFmpeg is built without short enums: this file uses libavcodec's structures directly, and stays out of LTO,
  # which refuses to merge modules with different enum sizes.
  set_source_files_properties(src/nfsc/vp6native.cpp PROPERTIES COMPILE_DEFINITIONS NFSU_VP6_NATIVE
                              COMPILE_OPTIONS "-I${NFSU_FFMPEG_DIR}/include;-fno-short-enums;-fno-lto")
  set(NFSU_FFMPEG_LIBS "${NFSU_FFMPEG_DIR}/lib/libavcodec.a" "${NFSU_FFMPEG_DIR}/lib/libavutil.a")
  message(STATUS "Native VP6 movies: FFmpeg from ${NFSU_FFMPEG_DIR}")
else()
  message(STATUS "Native VP6 movies: off (run tools/vita/build_ffmpeg_vp6.py to enable)")
endif()

if(NFSU_CLANG)
  set(NFSU_ARCH_FLAGS -mcpu=cortex-a9 -mfpu=neon -mfloat-abi=hard)
  # Every multiply and add rounded on its own, as in the gcc build (the VFPv3 unit has no fused multiply-add).
  set(NFSU_FP_FLAGS -ffp-contract=off)
else()
  set(NFSU_ARCH_FLAGS -march=armv7-a -mtune=cortex-a9 -mfpu=neon -mfloat-abi=hard)
  set(NFSU_FP_FLAGS "")
endif()
set(NFSU_COMMON_FLAGS
  ${NFSU_ARCH_FLAGS}
  ${NFSU_FP_FLAGS}
  # Math functions do not set errno: sqrt is a single vsqrt.f64.
  -fno-math-errno
  -fno-exceptions -fno-asynchronous-unwind-tables -fno-unwind-tables
  -ffunction-sections -fdata-sections
  -Wall -Wextra
  # __FILE__ in assertions and logs: paths relative to the repository, nothing from the build machine.
  -ffile-prefix-map=${CMAKE_SOURCE_DIR}/=
)
# Generated code only sees the stable defines; debug switches stay in the runtime to avoid full rebuilds.
set(NFSU_DEFINES VITA __vita__ WITH_MMX)
# The census hooks every guest access of the generated code too (its own build directory, tools/build.ps1 -Census).
if(NFSC_CENSUS)
  list(APPEND NFSU_DEFINES NFSC_CENSUS)
endif()
set(NFSU_RUNTIME_DEFINES ${NFSU_DEFINES} NFSU_VERSION="${NFSU_VERSION}")
if(NFSU_LOG_DEBUG)
  list(APPEND NFSU_RUNTIME_DEFINES NFSU_LOG_DEBUG)
endif()
if(NFSU_ASSERT_SOFT)
  list(APPEND NFSU_RUNTIME_DEFINES NFSU_ASSERT_SOFT)
endif()

set(NFSU_GENERATED_DIR "${CMAKE_SOURCE_DIR}/src/nfsc/generated" CACHE PATH "Generated game code (tools/generate.ps1)")
set(NFSU_INCLUDES
  ${CMAKE_SOURCE_DIR}/include
  ${CMAKE_SOURCE_DIR}/src/nfsc
  ${NFSU_GENERATED_DIR}
)

# Compiles the runtime sources that do not need the generated game code; no VPK (CI without game binaries).
if(NFSU_RUNTIME_CHECK)
  add_library(nfsu_runtime_check OBJECT ${NFSU_STANDALONE_SOURCES} ${NFSU_SHADER_SOURCES})
  target_compile_options(nfsu_runtime_check PRIVATE ${NFSU_COMMON_FLAGS} -O3 -Werror)
  target_compile_definitions(nfsu_runtime_check PRIVATE ${NFSU_RUNTIME_DEFINES})
  target_include_directories(nfsu_runtime_check PRIVATE ${NFSU_INCLUDES})
  return()
endif()

file(GLOB NFSU_GENERATED_SOURCES CONFIGURE_DEPENDS "${NFSU_GENERATED_DIR}/*.cpp")
if(NOT NFSU_GENERATED_SOURCES)
  message(FATAL_ERROR "${NFSU_GENERATED_DIR} is empty; run tools/generate.ps1 first.")
endif()

if(NFSU_CLANG)
  include(cmake/clang.cmake)
  set(NFSU_NO_SLP -fno-slp-vectorize)
else()
  include(cmake/gcc.cmake)
  set(NFSU_NO_SLP -fno-tree-slp-vectorize)
endif()

# Generated game code: large, optimise for size and compile time.
add_library(nfsu_game OBJECT ${NFSU_GENERATED_SOURCES})
# No SLP vectorisation: it packs guest stores into NEON stores through the stack (store forwarding stalls).
target_compile_options(nfsu_game PRIVATE ${NFSU_COMMON_FLAGS} -O2 ${NFSU_NO_SLP} -Wno-unused-label -Wno-unused-variable -Wno-unused-parameter ${NFSU_CLANG_GAME_FLAGS} ${NFSU_GCC_GAME_FLAGS})
# Start-up method registration (nfsu.cpp, runs once) gains nothing from -O2 and compiles much faster at -Og.
set(NFSU_LIGHT_SOURCES ${NFSU_GENERATED_SOURCES})
list(FILTER NFSU_LIGHT_SOURCES INCLUDE REGEX "/nfsc\\.cpp$")
set_source_files_properties(${NFSU_LIGHT_SOURCES} PROPERTIES COMPILE_OPTIONS -Og)
if(NFSU_CLANG)
  set_property(SOURCE ${NFSU_LIGHT_SOURCES} APPEND PROPERTY COMPILE_OPTIONS ${NFSU_CLANG_LIGHT_FLAGS})
endif()
# Experiments (tools/build.ps1 -GameFlags): extra options for the generated code, after the ones above.
if(NFSC_GAME_FLAGS)
  target_compile_options(nfsu_game PRIVATE ${NFSC_GAME_FLAGS})
endif()
target_compile_definitions(nfsu_game PRIVATE ${NFSU_DEFINES})
target_include_directories(nfsu_game PRIVATE ${NFSU_INCLUDES})

# Runtime and Vita backend.
add_library(nfsu_runtime OBJECT ${NFSU_RUNTIME_SOURCES} ${NFSU_SHADER_SOURCES})
target_compile_options(nfsu_runtime PRIVATE ${NFSU_COMMON_FLAGS} -O3 ${NFSU_CLANG_FLAGS} ${NFSU_GCC_FLAGS})
target_compile_definitions(nfsu_runtime PRIVATE ${NFSU_RUNTIME_DEFINES})
target_include_directories(nfsu_runtime PRIVATE ${NFSU_INCLUDES})
# The run-time helpers the code generator calls stay out of link-time optimisation, which would drop them.
set_source_files_properties(src/platform/memfuncs.cpp PROPERTIES COMPILE_OPTIONS -fno-lto)
# Copy profile (callers and bytes, logged by the sampler): cmake -DNFSU_COPY_PROFILE=ON.
if(NFSU_COPY_PROFILE)
  set_source_files_properties(src/platform/memfuncs.cpp PROPERTIES COMPILE_DEFINITIONS NFSU_COPY_PROFILE)
endif()

add_executable(NFSCVita.elf src/nfsc/main.cpp ${NFSU_CLANG_SOURCES} ${NFSU_GCC_SOURCES}
               $<TARGET_OBJECTS:nfsu_game> $<TARGET_OBJECTS:nfsu_runtime>)
target_compile_options(NFSCVita.elf PRIVATE ${NFSU_COMMON_FLAGS} -O2 ${NFSU_CLANG_FLAGS} ${NFSU_GCC_FLAGS})
target_compile_definitions(NFSCVita.elf PRIVATE ${NFSU_RUNTIME_DEFINES})
target_include_directories(NFSCVita.elf PRIVATE ${NFSU_INCLUDES})
# Nothing references the main thread's stack size; keep it from being collected so the loader sees it.
target_link_options(NFSCVita.elf PRIVATE -Wl,--gc-sections -Wl,--undefined=sceUserMainThreadStackSize)
# memcpy, memmove and memset go to the small-copy versions in src/platform/memfuncs.cpp (from NFSUG2_VITA: the
# system library's sceClibMemcpy costs ~190 ns per call before copying; it was 6-8 % of the game thread here).
target_link_options(NFSCVita.elf PRIVATE -Wl,--wrap=memcpy,--wrap=memmove,--wrap=memset)
# Guest functions 007a4680 and 007a0370 run under the track region lock (src/nfsc/display_thread.cpp).
target_link_options(NFSCVita.elf PRIVATE
  -Wl,--wrap=_ZN4nfsc10sub_7a4680EPN5win3214WinApplicationERN3x863CPUE
  -Wl,--wrap=_ZN4nfsc10sub_7a0370EPN5win3214WinApplicationERN3x863CPUE)
if(NFSU_CLANG)
  target_link_options(NFSCVita.elf PRIVATE ${NFSU_CLANG_LINK_FLAGS})
  target_link_libraries(NFSCVita.elf ${NFSU_CLANG_LIBRARIES})
  set_target_properties(NFSCVita.elf PROPERTIES LINK_DEPENDS "${NFSU_LLD_SCRIPT}")
else()
  target_link_options(NFSCVita.elf PRIVATE ${NFSU_GCC_LINK_FLAGS})
endif()
target_link_libraries(NFSCVita.elf
  ${NFSU_FFMPEG_LIBS}
  stdc++
  SceGxm_stub
  SceShaccCg_stub_weak
  SceKernelModulemgr_stub
  SceDisplay_stub
  SceCtrl_stub
  SceTouch_stub
  SceCommonDialog_stub
  SceAppUtil_stub
  SceAppMgr_stub
  SceAudio_stub
  ScePower_stub
  SceRtc_stub
  SceLibKernel_stub
  SceKernelThreadMgr_stub
  SceSysmem_stub
  SceProcessmgr_stub
  SceVideodec_stub
  SceKernelDmacMgr_stub
  SceSysmodule_stub
  c
  m
)

vita_create_self(NFSCVita.self NFSCVita.elf UNSAFE)

# The launcher (src/launcher, from NFSUG2_VITA): the start-up screen and settings manager, then the game as a fresh
# process. With NFSC_LAUNCHER the VPK ships it as eboot.bin and the game as game.bin; NFSCVita.self alone is still
# the whole game (tools/vita.ps1 test runs upload it as eboot.bin).
option(NFSC_LAUNCHER "VPK: the launcher as eboot.bin, the game as game.bin" ON)
add_executable(NFSCLaunch.elf
  src/launcher/main.cpp src/launcher/cfgui.cpp src/launcher/cfgui_draw.cpp src/launcher/cfgui_assets.cpp
  src/launcher/cfgui_sysfont.cpp src/launcher/save.cpp src/launcher/log.cpp
  src/launcher/unzip.cpp src/launcher/update.cpp src/launcher/promote.cpp
  src/platform/settings_table.cpp src/platform/cfgfile.cpp src/platform/textfile.cpp)
target_compile_options(NFSCLaunch.elf PRIVATE ${NFSU_COMMON_FLAGS} -O2 -Wno-unused-variable)
target_compile_definitions(NFSCLaunch.elf PRIVATE ${NFSU_RUNTIME_DEFINES})
target_include_directories(NFSCLaunch.elf PRIVATE ${CMAKE_SOURCE_DIR}/include ${CMAKE_SOURCE_DIR}/src/launcher)
target_link_options(NFSCLaunch.elf PRIVATE -Wl,--gc-sections)
if(NFSU_CLANG)
  target_link_options(NFSCLaunch.elf PRIVATE "-Wl,-T,${NFSU_LLD_SCRIPT}")
endif()
target_link_libraries(NFSCLaunch.elf
  stdc++
  SceAppMgr_stub
  SceAppUtil_stub
  SceCtrl_stub
  SceHttp_stub
  SceNet_stub
  SceNetCtl_stub
  SceSsl_stub
  ScePromoterUtil_stub
  SceDisplay_stub
  SceIofilemgr_stub
  SceKernelThreadMgr_stub
  SceLibKernel_stub
  ScePgf_stub
  ScePower_stub
  SceProcessmgr_stub
  SceSysmem_stub
  SceSysmodule_stub
  SceTouch_stub
  c
  m
)
vita_create_self(NFSCLaunch.self NFSCLaunch.elf UNSAFE)

# The updater app (src/updater, title NFSCUPDT0): installs a downloaded update, because an app cannot replace its own
# files. Shipped inside the VPK under updater/ (eboot, param.sfo, icon); the launcher installs it when needed.
add_executable(NFSCUpdater.elf
  src/updater/main.cpp src/launcher/promote.cpp src/launcher/cfgui.cpp src/launcher/cfgui_draw.cpp
  src/launcher/cfgui_assets.cpp src/launcher/cfgui_sysfont.cpp src/launcher/log.cpp
  src/platform/settings_table.cpp src/platform/cfgfile.cpp src/platform/textfile.cpp)
target_compile_options(NFSCUpdater.elf PRIVATE ${NFSU_COMMON_FLAGS} -O2 -Wno-unused-variable)
target_compile_definitions(NFSCUpdater.elf PRIVATE ${NFSU_RUNTIME_DEFINES})
target_include_directories(NFSCUpdater.elf PRIVATE ${CMAKE_SOURCE_DIR}/include ${CMAKE_SOURCE_DIR}/src/launcher)
target_link_options(NFSCUpdater.elf PRIVATE -Wl,--gc-sections)
if(NFSU_CLANG)
  target_link_options(NFSCUpdater.elf PRIVATE "-Wl,-T,${NFSU_LLD_SCRIPT}")
endif()
target_link_libraries(NFSCUpdater.elf stdc++ SceAppMgr_stub SceCtrl_stub SceDisplay_stub SceIofilemgr_stub
  SceKernelThreadMgr_stub SceLibKernel_stub ScePgf_stub ScePower_stub SceProcessmgr_stub SceSysmem_stub
  SceSysmodule_stub SceTouch_stub ScePromoterUtil_stub SceAppUtil_stub c m)
vita_create_self(NFSCUpdater.self NFSCUpdater.elf UNSAFE)
add_custom_command(OUTPUT ${CMAKE_BINARY_DIR}/updater_param.sfo
  COMMAND vita-mksfoex -s TITLE_ID=NFSCUPDT0 -s APP_VER=${VITA_VERSION} -d ATTRIBUTE2=0 "NFSC Updater"
          ${CMAKE_BINARY_DIR}/updater_param.sfo
  VERBATIM)
add_custom_target(NFSCUpdater-sfo DEPENDS ${CMAKE_BINARY_DIR}/updater_param.sfo)

if(NFSC_LAUNCHER)
  set(NFSC_VPK_EBOOT NFSCLaunch.self)
  set(NFSC_VPK_GAME FILE ${CMAKE_BINARY_DIR}/NFSCVita.self game.bin
    FILE ${CMAKE_BINARY_DIR}/NFSCUpdater.self updater/eboot.bin
    FILE ${CMAKE_BINARY_DIR}/updater_param.sfo updater/param.sfo
    FILE ${CMAKE_SOURCE_DIR}/sce_sys/icon0.png updater/icon0.png)
else()
  set(NFSC_VPK_EBOOT NFSCVita.self)
  set(NFSC_VPK_GAME "")
endif()

# ATTRIBUTE2=12: extended memory budget for the guest arena.
set(VITA_MKSFOEX_FLAGS "-d ATTRIBUTE2=12")
# Icon and LiveArea images made from the user's game files (tools/vita/livearea_art.py, into sce_sys/game/, never
# committed) replace the plain defaults. The LiveArea (template.xml.in) has the gate (Start, a 280x158 startup.png)
# and a Settings button (config.png) that opens the launcher's settings screen.
set(NFSC_ART_DIR "${CMAKE_SOURCE_DIR}/sce_sys")
set(NFSC_TEMPLATE_IN "${CMAKE_SOURCE_DIR}/sce_sys/livearea/contents/template.xml.in")
if(NOT NFSC_PLAIN_ART AND EXISTS "${NFSC_ART_DIR}/game/icon0.png" AND EXISTS "${NFSC_ART_DIR}/game/livearea/contents/bg.png"
   AND EXISTS "${NFSC_ART_DIR}/game/livearea/contents/startup.png")
  set(NFSC_ART_DIR "${NFSC_ART_DIR}/game")
endif()
set(NFSC_CONFIG_PNG "${CMAKE_SOURCE_DIR}/sce_sys/livearea/contents/config.png")
if(EXISTS "${NFSC_ART_DIR}/livearea/contents/config.png")   # the game-art Settings button, when there is one
  set(NFSC_CONFIG_PNG "${NFSC_ART_DIR}/livearea/contents/config.png")
endif()
message(STATUS "Icon and LiveArea images: ${NFSC_ART_DIR}")
configure_file(
  ${NFSC_TEMPLATE_IN}
  ${CMAKE_BINARY_DIR}/generated/livearea/template.xml
  @ONLY NEWLINE_STYLE LF)

vita_create_vpk(NFSCVita.vpk ${VITA_TITLEID} ${NFSC_VPK_EBOOT}
  VERSION ${VITA_VERSION}
  ${NFSC_VPK_GAME}
  NAME ${VITA_APP_NAME}
  FILE ${NFSC_ART_DIR}/icon0.png sce_sys/icon0.png
  FILE ${NFSC_ART_DIR}/livearea/contents/bg.png sce_sys/livearea/contents/bg.png
  FILE ${NFSC_ART_DIR}/livearea/contents/startup.png sce_sys/livearea/contents/startup.png
  FILE ${CMAKE_BINARY_DIR}/generated/livearea/template.xml sce_sys/livearea/contents/template.xml
  FILE ${NFSC_CONFIG_PNG} sce_sys/livearea/contents/config.png
)
if(NFSC_LAUNCHER)
  add_dependencies(NFSCVita.vpk-vpk NFSCVita.self-self NFSCUpdater.self-self NFSCUpdater-sfo)
endif()

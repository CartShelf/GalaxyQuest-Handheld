cmake_minimum_required(VERSION 3.24)
project(GalaxyQuest C CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_C_STANDARD 11)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

set(DECOMP ${CMAKE_SOURCE_DIR}/decomp)

# Profile-guided builds: "generate" counts (GALAXY_PROFILE_OUT=<file> at run
# time, platform/sp/prof_write.c), a .profdata file is used.
set(GALAXY_PGO "" CACHE STRING "generate, or the .profdata file to build with")
if(GALAXY_PGO STREQUAL "generate")
  add_compile_options(-fprofile-generate "SHELL:-mllvm -disable-vp=true")
elseif(GALAXY_PGO)
  add_compile_options(-fprofile-use=${GALAXY_PGO} -Wno-profile-instr-unprofiled -Wno-profile-instr-out-of-date -Wno-backend-plugin)
endif()
option(PORT_SP "Flat-screen Linux handheld build (RG34XX-SP): platform/sp, no VR" OFF)
# The game's step is spread thinly over thousands of small functions in hundreds of files (a vector
# product, "is this actor clipped"): optimised across files, the small ones go into their callers, and
# every function is placed by how hot it is.  NOT FOR PLAY: a recorded run (RP1, galaxy125) was exact for
# 50 s and then went another way, cause not found, and the game's step got hardly shorter.
option(GALAXY_LTO "PORT_SP: optimise across source files" OFF)
if(ANDROID)
  set(PORT_PLATFORM android)
elseif(PORT_SP)
  set(PORT_PLATFORM sp)
else()
  set(PORT_PLATFORM desktop)
endif()

# ---------------------------------------------------------------------------
# Decompiled game sources
# ---------------------------------------------------------------------------
file(GLOB_RECURSE GAME_SRCS CONFIGURE_DEPENDS ${DECOMP}/src/Game/*.cpp ${DECOMP}/src/Game/*.c)
file(GLOB_RECURSE JSYSTEM_SRCS CONFIGURE_DEPENDS ${DECOMP}/src/JSystem/*.cpp)
file(GLOB_RECURSE NW4R_SRCS CONFIGURE_DEPENDS ${DECOMP}/src/nw4r/*.cpp)

# SDK libraries that are pure software and are compiled from the decomp as-is.
set(SDK_MODULES gx gd mem arc tpl aralt)
set(SDK_SRCS)
foreach(m ${SDK_MODULES})
  file(GLOB_RECURSE _s CONFIGURE_DEPENDS ${DECOMP}/src/RVL_SDK/${m}/*.c)
  list(APPEND SDK_SRCS ${_s})
endforeach()

list(FILTER SDK_SRCS EXCLUDE REGEX "/gx/GXFifo\\.c$|/gx/GXPerf\\.c$")
# OS pieces that are pure software on top of the thread API.
list(APPEND SDK_SRCS ${DECOMP}/src/RVL_SDK/os/OSMutex.c ${DECOMP}/src/RVL_SDK/os/OSMessage.c)
# THP movie audio is plain C (the video decoder is replaced by platform/src/sdk/thp_video.cpp).
list(APPEND SDK_SRCS ${DECOMP}/src/RVL_SDK/thp/THPAudio.c)

set(DECOMP_INCLUDES
  ${CMAKE_SOURCE_DIR}/platform/include
  ${DECOMP}/include
  ${DECOMP}/libs/JSystem/include
  ${DECOMP}/libs/RVL_SDK/include
  ${DECOMP}/libs/nw4r/include
  ${DECOMP}/libs/RVLFaceLib/include
)

set(PORT_DEFS TARGET_PC=1 NDEBUG=1 VERSION=0)

# Paths in the binaries (__FILE__, debug info) relative to the repository
# and the NDK, not the machine that built them.
add_compile_options(-ffile-prefix-map=${CMAKE_SOURCE_DIR}/= -ffile-prefix-map=${CMAKE_SOURCE_DIR}=.)
if(ANDROID)
  add_compile_options(-ffile-prefix-map=${ANDROID_NDK}=ndk)
endif()

set(PORT_COMMON_FLAGS
  -fshort-wchar
  -fsigned-char
  -fno-strict-aliasing
  -fwrapv
  -ffp-contract=on
  -Wno-register
  -Wno-multichar
  -Wno-invalid-offsetof
  -Wno-c++11-narrowing
  -Wno-writable-strings
  -Wno-null-conversion
  -Wno-deprecated-declarations
  -Wno-int-to-pointer-cast
  -Wno-pointer-to-int-cast
  -Wno-invalid-source-encoding
  -Wno-unused-value
  -Wno-return-type
  -Wno-switch
  -Wno-parentheses
  -Wno-dangling-else
  -Wno-tautological-compare
  -Wno-tautological-undefined-compare
  -Wno-undefined-bool-conversion
  -Wno-constant-conversion
  -Wno-shift-negative-value
  -Wno-implicit-function-declaration
  -Wno-int-conversion
  -Wno-incompatible-pointer-types
  -Wno-incompatible-function-pointer-types
  -Wno-pointer-sign
  -Wno-unknown-pragmas
  -Wno-ignored-attributes
  -Wno-microsoft-template
  -fms-extensions
  -Wno-void-pointer-to-int-cast
  -Wno-microsoft-cast
  -Wno-microsoft-anon-tag
  -Wno-microsoft-include
  -Wno-language-extension-token
  -ferror-limit=0
  -include ${CMAKE_SOURCE_DIR}/platform/include/port/compat.h
)
set(PORT_CXX_FLAGS -fno-exceptions -fno-rtti)
if(PORT_SP)
  # frame records on every function: the crash report walks them (platform/sp/sp_main.cpp)
  if(GALAXY_LTO)
    # (functions that call nothing go without: the report names them and their caller by pc and lr)
    list(APPEND PORT_COMMON_FLAGS -fno-omit-frame-pointer -momit-leaf-frame-pointer -flto=thin -ffunction-sections -mno-outline-atomics)
  else()
    list(APPEND PORT_COMMON_FLAGS -fno-omit-frame-pointer -mno-omit-leaf-frame-pointer)
  endif()
endif()
set(PORT_C_FLAGS)

add_library(decomp OBJECT ${GAME_SRCS} ${JSYSTEM_SRCS} ${NW4R_SRCS} ${SDK_SRCS})
target_include_directories(decomp PRIVATE ${DECOMP_INCLUDES})
target_compile_definitions(decomp PRIVATE ${PORT_DEFS})
if(PORT_SP)
  # The game's code leaves values unset and returns missing where the console did not mind; clang takes
  # such paths for impossible and lets them run into whatever code comes next. Unset is zero, a missing
  # return returns, and what is still impossible stops with a crash report (tools_fallthrough.py lists it).
  target_compile_options(decomp PRIVATE -ftrivial-auto-var-init=zero -fno-strict-return
    "SHELL:-mllvm -trap-unreachable" "SHELL:-mllvm -no-trap-after-noreturn")
  if(GALAXY_LTO)
    # Seen across files, clang can take more for granted: that a pointer used once is never null, so the
    # game's later "if (p)" goes, and that every loop ends.  Neither holds for code written for the console.
    target_compile_options(decomp PRIVATE -fno-delete-null-pointer-checks -fno-finite-loops)
  endif()
endif()
target_compile_options(decomp PRIVATE ${PORT_COMMON_FLAGS} $<$<COMPILE_LANGUAGE:CXX>:${PORT_CXX_FLAGS}> $<$<COMPILE_LANGUAGE:C>:${PORT_C_FLAGS}>)

# ---------------------------------------------------------------------------
# Port platform layer + final game library
# ---------------------------------------------------------------------------
file(GLOB_RECURSE PLATFORM_SRCS CONFIGURE_DEPENDS
  ${CMAKE_SOURCE_DIR}/platform/src/*.c
  ${CMAKE_SOURCE_DIR}/platform/src/*.cpp)

if(PORT_SP)
  # The VR layer, the Quest's audio and the headless PNG renderer stay out; platform/sp has the flat frontend.
  list(FILTER PLATFORM_SRCS EXCLUDE REGEX "/platform/src/xr/|/audio/aaudio_out\\.cpp$|/gx/headless_render\\.cpp$")
  file(GLOB SP_SRCS CONFIGURE_DEPENDS ${CMAKE_SOURCE_DIR}/platform/sp/*.cpp ${CMAKE_SOURCE_DIR}/platform/sp/*.c)
  # One executable linked at the game library slot (0x98000000, port/port.h): the game's code and data get
  # 32-bit addresses, as on the Quest where libgame.so is loaded there.
  if(GALAXY_PGO STREQUAL "generate")
    set_source_files_properties(${CMAKE_SOURCE_DIR}/platform/sp/prof_write.c PROPERTIES
      COMPILE_DEFINITIONS GALAXY_PGO_GENERATE=1 COMPILE_OPTIONS -fno-profile-generate)
  endif()
  set_source_files_properties(${CMAKE_SOURCE_DIR}/platform/sp/glibc_compat.c PROPERTIES COMPILE_DEFINITIONS _GNU_SOURCE)
  add_executable(galaxy $<TARGET_OBJECTS:decomp> ${PLATFORM_SRCS} ${SP_SRCS})
  set_target_properties(galaxy PROPERTIES OUTPUT_NAME galaxy.aarch64 POSITION_INDEPENDENT_CODE OFF)
  target_include_directories(galaxy PRIVATE ${DECOMP_INCLUDES})
  target_compile_definitions(galaxy PRIVATE ${PORT_DEFS} PORT_PLATFORM_CODE=1 PORT_SP=1)
  target_compile_options(galaxy PRIVATE ${PORT_COMMON_FLAGS} $<$<COMPILE_LANGUAGE:CXX>:${PORT_CXX_FLAGS}> $<$<COMPILE_LANGUAGE:C>:${PORT_C_FLAGS}>)
  target_link_options(galaxy PRIVATE -no-pie -Wl,--image-base=0x98000000 -Wl,--error-limit=0 -Wl,--gc-sections
    -Wl,-z,max-page-size=0x10000)
  if(GALAXY_PGO STREQUAL "generate")
    target_link_options(galaxy PRIVATE -Wl,-z,nostart-stop-gc)
  endif()
  if(GALAXY_LTO)
    # The code is generated here, so the decomp's -mllvm switches (above) have to be given again.
    target_link_options(galaxy PRIVATE -flto=thin -Wl,--thinlto-jobs=4 -Wl,--lto-O3
      "LINKER:-mllvm,-trap-unreachable" "LINKER:-mllvm,-no-trap-after-noreturn")
  endif()
  target_link_libraries(galaxy PRIVATE SDL2 EGL GLESv2 pthread m dl rt)
  return()
endif()

add_library(game SHARED $<TARGET_OBJECTS:decomp> ${PLATFORM_SRCS})
target_include_directories(game PRIVATE ${DECOMP_INCLUDES})
target_compile_definitions(game PRIVATE ${PORT_DEFS} PORT_PLATFORM_CODE=1)
target_compile_options(game PRIVATE ${PORT_COMMON_FLAGS} $<$<COMPILE_LANGUAGE:CXX>:${PORT_CXX_FLAGS}> $<$<COMPILE_LANGUAGE:C>:${PORT_C_FLAGS}>)
target_link_options(game PRIVATE -Wl,--no-undefined -Wl,--error-limit=0)
if(ANDROID)
  # -Bsymbolic: game code must bind to the port's operator new/delete, not the
  # system C++ runtime's.
  target_link_options(game PRIVATE -Wl,-Bsymbolic -Wl,--gc-sections)
  target_link_libraries(game PRIVATE log android)
endif()

if(ANDROID)
  # The Khronos OpenXR loader (tools/fetch_openxr.sh puts it there).
  set(OPENXR_DIR ${CMAKE_SOURCE_DIR}/third_party/openxr/prefab/modules)
  set(GLUE_DIR ${ANDROID_NDK}/sources/android/native_app_glue)

  add_library(openxr_loader SHARED IMPORTED)
  set_target_properties(openxr_loader PROPERTIES IMPORTED_LOCATION ${OPENXR_DIR}/openxr_loader/libs/android.arm64-v8a/libopenxr_loader.so)

  target_include_directories(game PRIVATE ${OPENXR_DIR}/headers/include ${GLUE_DIR})
  target_link_libraries(game PRIVATE openxr_loader EGL GLESv3 aaudio)

  # Launcher: reserves the 32-bit game window and loads libgame.so into it.
  add_library(main SHARED platform/android/launcher.c ${GLUE_DIR}/android_native_app_glue.c)
  target_include_directories(main PRIVATE ${GLUE_DIR})
  target_link_libraries(main PRIVATE android log dl)
  target_link_options(main PRIVATE -u ANativeActivity_onCreate)

  # Preloaded into the app process by wrap.sh: reserves the game window before
  # ART lays out its heap.
  add_library(reserve SHARED platform/android/reserve.c)
  target_link_libraries(reserve PRIVATE log)

  # Bring-up tool: boots libgame.so from an adb shell without VR.
  add_executable(petari_headless platform/android/headless.c)
  target_link_libraries(petari_headless PRIVATE log dl m)
  target_include_directories(petari_headless PRIVATE platform/include)
endif()

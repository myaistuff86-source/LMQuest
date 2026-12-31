# LMQuest: Luigi's Mansion Recompiled 1.1.8 as a Meta Quest app (libmain.so). The game itself is
# module.so, made on the player's PC from their own disc; nothing of the game is in here.
cmake_minimum_required(VERSION 3.28)
project(luigiquest LANGUAGES C CXX ASM)
if (NOT ANDROID)
    message(FATAL_ERROR "Configure with the Android NDK toolchain")
endif ()
set(CMAKE_C_STANDARD 11)
set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_POSITION_INDEPENDENT_CODE ON)
set(BUILD_SHARED_LIBS OFF CACHE BOOL "" FORCE)
set(BUILD_TESTING OFF CACHE BOOL "" FORCE)
# NDK 27's libc++ has std::jthread only behind this switch (header-only).
add_compile_definitions("$<$<COMPILE_LANGUAGE:CXX>:_LIBCPP_ENABLE_EXPERIMENTAL>")
# PowerPC arithmetic: no fused multiply-adds; plain char is signed as on the PC build.
add_compile_options(-ffp-contract=off -fsigned-char)

# Plain ISO disc reader behind nod's API (from WakerQuest, MIT).
add_library(lq_nod STATIC nod/nod_gcn.cpp)
target_include_directories(lq_nod PUBLIC nod)
add_library(nod::nod ALIAS lq_nod)
# Never pick up libraries of the PC itself.
set(CMAKE_DISABLE_FIND_PACKAGE_PkgConfig ON CACHE BOOL "" FORCE)
set(AURORA_NOD_PROVIDER vendor CACHE STRING "" FORCE)
set(AURORA_NOD_LINKAGE static CACHE STRING "" FORCE)
set(AURORA_SDL3_PROVIDER vendor CACHE STRING "" FORCE)
set(AURORA_SDL3_LINKAGE static CACHE STRING "" FORCE)
set(AURORA_DAWN_PROVIDER package CACHE STRING "" FORCE)
set(AURORA_ENABLE_DVD ON CACHE BOOL "" FORCE)
set(AURORA_ENABLE_CARD ON CACHE BOOL "" FORCE)
set(AURORA_ENABLE_EXAMPLES OFF CACHE BOOL "" FORCE)
set(AURORA_ENABLE_TESTS OFF CACHE BOOL "" FORCE)
add_subdirectory(aurora EXCLUDE_FROM_ALL)
target_link_libraries(lq_nod PRIVATE zstd::libzstd)  # .rvz discs

file(GLOB LQ_7Z sevenzip/*.c)  # texture packs as .7z
set_source_files_properties(${LQ_7Z} PROPERTIES COMPILE_OPTIONS "-w;-O2")
file(GLOB LQ_RECOMP src/recomp/*.cpp)
add_library(main SHARED ${LQ_RECOMP} ${LQ_7Z} quest_main.cpp quest_setup.cpp quest_prof.cpp quest_input.cpp quest_xr.cpp quest_convert.cpp src/recompiler/recompiler.cpp convert/data.S
    src/port/crash_handler.cpp src/port/options.cpp src/port/dol.cpp src/port/settings.cpp src/port/install.cpp
    src/port/update.cpp src/port/recovery.cpp src/port/vcdiff.cpp src/port/zip.cpp src/port/mods.cpp
    src/setup/disc.cpp src/setup/arc.cpp src/setup/hm_overlay.cpp src/setup/mods_build.cpp src/setup/translation_accents.cpp)
set_source_files_properties(src/port/update.cpp PROPERTIES COMPILE_DEFINITIONS "LM_VERSION=\"1.1.8\"")
target_compile_definitions(main PRIVATE TARGET_PC=1)
set_source_files_properties(convert/data.S PROPERTIES COMPILE_OPTIONS "-I${CMAKE_CURRENT_SOURCE_DIR}"
    OBJECT_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/convert/symbols.txt;${CMAKE_CURRENT_SOURCE_DIR}/convert/hooks.txt;${CMAKE_CURRENT_SOURCE_DIR}/src/recomp/ctx.h")
# The headset layer (quest_xr.cpp): Khronos' OpenXR loader (openxr/lib, packed into the APK by build.ps1).
add_library(lq_openxr SHARED IMPORTED)
set_target_properties(lq_openxr PROPERTIES IMPORTED_LOCATION "${CMAKE_CURRENT_SOURCE_DIR}/openxr/lib/libopenxr_loader.so"
    IMPORTED_SONAME libopenxr_loader.so INTERFACE_INCLUDE_DIRECTORIES "${CMAKE_CURRENT_SOURCE_DIR}/openxr/include")
target_link_libraries(main PRIVATE lq_openxr EGL GLESv3 nativewindow)
target_include_directories(main PRIVATE . src aurora/include/dolphin aurora/include)
target_link_libraries(main PRIVATE aurora::core aurora::gx aurora::vi aurora::pad aurora::si aurora::os
    aurora::dvd aurora::card log android)
target_link_options(main PRIVATE "-Wl,-u,SDL_main" "-Wl,-z,max-page-size=16384")

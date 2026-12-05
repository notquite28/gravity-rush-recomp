cmake_minimum_required(VERSION 3.22.1)
project(gravityport C CXX)

set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)
set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

# ---- the real runtime + generated code: reuse the top-level port/CMakeLists.txt targets ----
# (rt_core, rt_gxm, rt_media, rt_input, grgen). Desktop host (SDL2/Windows) is not built here.
get_filename_component(GR_PORT_ROOT "${CMAKE_CURRENT_SOURCE_DIR}/../../../../.." ABSOLUTE)
set(GR_BUILD_DESKTOP OFF CACHE BOOL "" FORCE)
# Always an optimised build (the runtime incl. gxm/openh264/faad2 is CPU-bound; Gradle's "debug" variant would give -O0).
# -DGR_ANDROID_DEBUG=ON keeps CMAKE_BUILD_TYPE as given.
option(GR_ANDROID_DEBUG "Allow a non-Release native build" OFF)
option(GR_ANDROID_BOOTSTRAP "Load an on-device generated guest module on ARM64" OFF)
if(GR_ANDROID_BOOTSTRAP AND GR_ANDROID_BUILD_60)
  message(FATAL_ERROR "GR_ANDROID_BOOTSTRAP cannot be combined with GR_ANDROID_BUILD_60")
endif()
if(GR_ANDROID_BOOTSTRAP AND NOT CMAKE_ANDROID_ARCH_ABI STREQUAL "arm64-v8a")
  message(FATAL_ERROR "GR_ANDROID_BOOTSTRAP requires arm64-v8a")
endif()
if(NOT GR_ANDROID_DEBUG AND NOT CMAKE_BUILD_TYPE STREQUAL "Release")
  set(CMAKE_BUILD_TYPE Release CACHE STRING "" FORCE)
endif()
# every generated TU needs GBs of RAM: cap parallel gen compiles (override with -DGR_MAX_GEN_JOBS=N)
set(GR_MAX_GEN_JOBS 3 CACHE STRING "")
set(GR_GEN_OPT "-O2 -g0" CACHE STRING "")
if(NOT GR_GEN_OPT MATCHES ";")
  separate_arguments(GR_GEN_OPT UNIX_COMMAND "${GR_GEN_OPT}")
endif()
if(GR_ANDROID_BOOTSTRAP)
  # Only build the runtime dependencies we link below, even when gen/ is present.
  add_subdirectory("${GR_PORT_ROOT}" "${CMAKE_BINARY_DIR}/port" EXCLUDE_FROM_ALL)
  target_compile_definitions(rt_gxm PRIVATE GR_ANDROID_BOOTSTRAP=1)
else()
  add_subdirectory("${GR_PORT_ROOT}" "${CMAKE_BINARY_DIR}/port")
endif()

if(CMAKE_ANDROID_ARCH_ABI STREQUAL "arm64-v8a")
  include(FetchContent)
  # The commit's gitlink pins linkernsbypass to aa3975893d83ef1bc84c321ec60c65fbf1287887.
  FetchContent_Declare(adrenotools
    GIT_REPOSITORY https://github.com/bylaws/libadrenotools.git
    GIT_TAG 8fae8ce254dfc1344527e05301e43f37dea2df80
    GIT_SUBMODULES lib/linkernsbypass)
  FetchContent_MakeAvailable(adrenotools)
  set_target_properties(adrenotools linkernsbypass PROPERTIES POSITION_INDEPENDENT_CODE ON)
endif()

# ---- Android shell: window/input/sensors/audio/log (platform.h implementation) ----
set(NATIVE_APP_GLUE_DIR "${ANDROID_NDK}/sources/android/native_app_glue")
add_library(native_app_glue STATIC "${NATIVE_APP_GLUE_DIR}/android_native_app_glue.c")
target_include_directories(native_app_glue PUBLIC "${NATIVE_APP_GLUE_DIR}")
target_compile_options(native_app_glue PRIVATE -Wno-unused-parameter)

function(gr_add_android_game target)
  add_library(${target} SHARED main.cpp platform_android.cpp gr_log.c gr_crash.c gr_perfhint.cpp)
  target_include_directories(${target} PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}" "${GR_PORT_ROOT}/runtime")
  target_compile_options(${target} PRIVATE -O2 -fno-strict-aliasing)
  target_link_options(${target} PRIVATE "LINKER:-u,ANativeActivity_onCreate" "LINKER:--gc-sections")
  # Retain all runtime subsystem export tables and the generated module's runtime imports.
  target_link_libraries(${target} PRIVATE native_app_glue
    -Wl,--whole-archive rt_core rt_gxm rt_media rt_input -Wl,--no-whole-archive
    ${ARGN} android log aaudio dl m)
  if(TARGET adrenotools)
    target_link_libraries(${target} PRIVATE adrenotools)
    add_dependencies(${target} main_hook hook_impl)
    target_compile_definitions(${target} PRIVATE GR_HAVE_ADRENOTOOLS=1)
  endif()
endfunction()

if(GR_ANDROID_BOOTSTRAP)
  gr_add_android_game(gravityport)
  target_compile_definitions(gravityport PRIVATE GR_ANDROID_BOOTSTRAP=1)
else()
  set(gr_primary_fps 30)
  if(GR_GEN_DIR MATCHES "^gen60(s2)?$")
    set(gr_primary_fps 60)
  elseif(GR_GEN_DIR STREQUAL "gen120")
    set(gr_primary_fps 120)
  endif()
  gr_add_android_game(gravityport grgen)
  target_compile_definitions(gravityport PRIVATE GR_GAME_BUILD_FPS=${gr_primary_fps})
  if(GR_ANDROID_BUILD_60)
    gr_add_android_game(gravityport60 grgen60)
    target_compile_definitions(gravityport60 PRIVATE GR_GAME_BUILD_FPS=60)
  endif()
endif()

# ---- game importer (separate small lib for the launcher process) ----
# Bootstrap packages the importer built in isolation by stage_bootstrap.py.
if(NOT GR_ANDROID_BOOTSTRAP)
  add_subdirectory(import)
endif()

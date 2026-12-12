# Gravity Rush native port — top-level build (owner: runtime core).
#
#   cmake -S <repo> -B <repo>/build -G Ninja -DCMAKE_BUILD_TYPE=RelWithDebInfo
#   cmake --build <repo>/build          (full parallelism; caps: -DGR_MAX_JOBS / -DGR_MAX_GEN_JOBS)
#
# Pieces:
#   gen/                 generated C (recompiler). gen/CMakeLists.txt defining target `grgen` wins;
#                        otherwise all gen/*.c are globbed; otherwise runtime/core/gen_stub.c (empty table).
#   runtime/core         this file's owner: loader, kernel, libc, io, fios, fibers, stubs (static lib rt_core)
#   runtime/<sub>        gxm / media / input: if runtime/<sub>/CMakeLists.txt exists it must define a static
#                        library target `rt_<sub>` exporting `const RtExport rt_exports_<sub>[]`; it is linked
#                        and RT_HAVE_<SUB> is defined for the dispatcher. Missing subsystems -> UNIMPL logs.
#   desktop/             Windows and macOS hosts (SDL2 + Vulkan surface) -> grport
cmake_minimum_required(VERSION 3.20)
project(grport C CXX)

set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)
set(CMAKE_CXX_STANDARD 17)
if(NOT CMAKE_BUILD_TYPE)
  set(CMAKE_BUILD_TYPE RelWithDebInfo)
endif()

set(GR_PORT_ROOT ${CMAKE_CURRENT_SOURCE_DIR})
get_filename_component(GR_ROOT ${GR_PORT_ROOT}/.. ABSOLUTE)
option(GR_BUILD_DESKTOP "Build the SDL2 desktop host" ${WIN32})
option(GR_ANDROID_BUILD_60 "Package a separate Android stage-2 60 fps build" OFF)
set(GR_GEN_OPT "-O1" CACHE STRING "Optimisation flags for generated code (huge TU count)")

# Optional parallelism caps (default: none = full parallelism). If a build runs out of memory,
# reconfigure with e.g. -DGR_MAX_JOBS=6 -DGR_MAX_GEN_JOBS=2.
set(GR_MAX_JOBS "" CACHE STRING "Max parallel compile jobs (empty = unlimited)")
set(GR_MAX_GEN_JOBS "" CACHE STRING "Max parallel gen/ TU compiles (empty = unlimited)")
if(GR_MAX_JOBS)
  set_property(GLOBAL APPEND PROPERTY JOB_POOLS gr_compile=${GR_MAX_JOBS})
  set(CMAKE_JOB_POOL_COMPILE gr_compile)
endif()
if(GR_MAX_GEN_JOBS)
  set_property(GLOBAL APPEND PROPERTY JOB_POOLS gr_gen=${GR_MAX_GEN_JOBS})
endif()

add_compile_options(-fno-strict-aliasing -fwrapv -Wall -Wno-unused-function)
include_directories(${GR_PORT_ROOT}/runtime)

# ---------------- generated code ----------------
set(GR_GEN_DIR "gen" CACHE STRING "Generated code directory (relative to the source root or absolute)")
function(gr_add_generated_c target)
  add_library(${target} STATIC ${ARGN})
  target_compile_options(${target} PRIVATE ${GR_GEN_OPT} -w)
  target_compile_definitions(${target} PRIVATE GUEST_HAVE_FP=1)
  if(GR_MAX_GEN_JOBS)
    set_property(TARGET ${target} PROPERTY JOB_POOL_COMPILE gr_gen)
  endif()
endfunction()

if(GR_ANDROID_BUILD_60 AND NOT GR_GEN_DIR STREQUAL "gen")
  message(FATAL_ERROR "GR_ANDROID_BUILD_60 requires stock GR_GEN_DIR=gen")
endif()
get_filename_component(GR_GEN_PATH "${GR_GEN_DIR}" ABSOLUTE BASE_DIR "${GR_PORT_ROOT}")
if(GR_BUILD_DESKTOP AND APPLE AND NOT EXISTS "${GR_GEN_PATH}/func_table.c")
  message(FATAL_ERROR "macOS desktop build requires generated func_table.c in GR_GEN_DIR")
endif()
file(GLOB GR_GEN_SOURCES CONFIGURE_DEPENDS "${GR_GEN_PATH}/*.c")
if(EXISTS "${GR_GEN_PATH}/CMakeLists.txt")
  if(IS_ABSOLUTE "${GR_GEN_DIR}")
    add_subdirectory("${GR_GEN_PATH}" "${CMAKE_CURRENT_BINARY_DIR}/grgen")
  else()
    add_subdirectory("${GR_GEN_DIR}")
  endif()
  if(GR_MAX_GEN_JOBS)
    set_property(TARGET grgen PROPERTY JOB_POOL_COMPILE gr_gen)
  endif()
  set(GR_GEN_TARGET grgen)
  message(STATUS "gen: using ${GR_GEN_DIR}/CMakeLists.txt (target grgen)")
elseif(GR_GEN_SOURCES)
  gr_add_generated_c(grgen ${GR_GEN_SOURCES})
  set(GR_GEN_TARGET grgen)
  list(LENGTH GR_GEN_SOURCES _n)
  message(STATUS "gen: ${_n} generated C files")
else()
  add_library(grgen STATIC ${GR_PORT_ROOT}/runtime/core/gen_stub.c)
  set(GR_GEN_TARGET grgen)
  message(STATUS "gen: none yet - linking empty function table stub")
endif()

if(GR_ANDROID_BUILD_60)
  if(NOT EXISTS "${GR_PORT_ROOT}/gen60s2/func_table.c")
    message(FATAL_ERROR "GR_ANDROID_BUILD_60 requires gen60s2/func_table.c")
  endif()
  file(GLOB GR_GEN60_SOURCES CONFIGURE_DEPENDS "${GR_PORT_ROOT}/gen60s2/*.c")
  gr_add_generated_c(grgen60 ${GR_GEN60_SOURCES})
endif()

# ---------------- runtime subsystems ----------------
set(GR_SUBSYS_LIBS "")
set(GR_SUBSYS_DEFS "")
foreach(sub gxm media input)
  string(TOUPPER ${sub} SUBU)
  option(GR_ENABLE_${SUBU} "Link runtime/${sub} if present" ON)
  if(GR_ENABLE_${SUBU} AND EXISTS ${GR_PORT_ROOT}/runtime/${sub}/CMakeLists.txt)
    add_subdirectory(runtime/${sub})
    if(TARGET rt_${sub})
      list(APPEND GR_SUBSYS_LIBS rt_${sub})
      list(APPEND GR_SUBSYS_DEFS RT_HAVE_${SUBU}=1)
      message(STATUS "runtime/${sub}: linked (rt_${sub})")
    else()
      message(WARNING "runtime/${sub}/CMakeLists.txt does not define target rt_${sub}; skipped")
    endif()
  else()
    message(STATUS "runtime/${sub}: not present - its imports will log UNIMPL")
  endif()
endforeach()

# ---------------- runtime core ----------------
add_library(rt_core STATIC
  runtime/core/boot.c
  runtime/core/rt_imports.c
  runtime/core/rt_log.c
  runtime/core/mem.c
  runtime/core/loader.c
  runtime/core/kernel.c
  runtime/core/sync.c
  runtime/core/libc.c
  runtime/core/gfmt.c
  runtime/core/io.c
  runtime/core/fios.c
  runtime/core/psarc.c
  runtime/core/inflate.c
  runtime/core/fiber.c
  runtime/core/hostfiber.c
  runtime/core/stubs.c
  runtime/core/overrides.c
  runtime/core/framedump.cpp
)
target_compile_options(rt_core PRIVATE -O2)
target_compile_definitions(rt_core PRIVATE ${GR_SUBSYS_DEFS})
find_package(Threads REQUIRED)
target_link_libraries(rt_core PUBLIC Threads::Threads m)

# ---------------- desktop host ----------------
if(GR_BUILD_DESKTOP)
  add_executable(grport desktop/main.c desktop/platform_sdl.c)
  target_compile_definitions(grport PRIVATE
    GR_DEFAULT_APP_ROOT="${GR_ROOT}/vita/ux0/app/PCSA00011"
    GR_DEFAULT_EBOOT="${GR_ROOT}/reverse/PCSA00011/eboot.bin.elf"
    GR_DEFAULT_META="${GR_PORT_ROOT}/meta"
    GR_DEFAULT_DATA="${CMAKE_BINARY_DIR}/data")
  if(WIN32)
    set(SDL2_ROOT ${GR_PORT_ROOT}/third_party/SDL2-2.32.10/x86_64-w64-mingw32)
    target_include_directories(grport PRIVATE ${SDL2_ROOT}/include/SDL2)
    # Keep every subsystem's export table.
    target_link_libraries(grport PRIVATE
      -Wl,--whole-archive rt_core ${GR_SUBSYS_LIBS} -Wl,--no-whole-archive
      ${GR_GEN_TARGET} ${SDL2_ROOT}/lib/libSDL2.dll.a)
    target_link_libraries(grport PRIVATE -static-libgcc -Wl,-Bstatic -lwinpthread -Wl,-Bdynamic)
    add_custom_command(TARGET grport POST_BUILD
      COMMAND ${CMAKE_COMMAND} -E copy_if_different ${SDL2_ROOT}/bin/SDL2.dll $<TARGET_FILE_DIR:grport>)
  elseif(APPLE)
    if(CMAKE_VERSION VERSION_LESS 3.24)
      message(FATAL_ERROR "macOS desktop build requires CMake 3.24 or newer")
    endif()
    find_package(SDL2 2.32 CONFIG REQUIRED)
    target_include_directories(grport PRIVATE ${GR_PORT_ROOT}/third_party/Vulkan-Headers/include)
    foreach(lib IN ITEMS rt_core ${GR_SUBSYS_LIBS})
      target_link_libraries(grport PRIVATE "$<LINK_LIBRARY:WHOLE_ARCHIVE,${lib}>")
    endforeach()
    target_link_libraries(grport PRIVATE ${GR_GEN_TARGET} SDL2::SDL2)
  else()
    message(FATAL_ERROR "GR_BUILD_DESKTOP supports Windows and macOS")
  endif()
endif()

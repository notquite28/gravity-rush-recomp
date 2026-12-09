# libgrimport.so: game and savedata import, loaded by the launcher process only.
# Works standalone (cmake -S import) or as a subdirectory of app/src/main/cpp.
if(CMAKE_SOURCE_DIR STREQUAL CMAKE_CURRENT_SOURCE_DIR)
  cmake_minimum_required(VERSION 3.22.1)
  project(grimport C)
endif()
if(NOT GR_ANDROID_BOOTSTRAP AND NOT EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/keys_private.h")
  message(FATAL_ERROR "import/keys_private.h is missing. It holds console key material and is intentionally NOT in the repository.\n"
                      "Generate it from your local Vita3K reference tree:  python android/tools/gen_keys_private.py\n"
                      "(layout: import/keys_example.h)")
endif()
set(CMAKE_C_STANDARD 11)
add_library(grimport SHARED gr_import.c gr_crypto.c jni_import.c gr_save.c jni_save.c)
if(GR_ANDROID_BOOTSTRAP)
  target_compile_definitions(grimport PRIVATE GR_IMPORT_USER_KEYS=1)
endif()
target_include_directories(grimport PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}")
target_compile_options(grimport PRIVATE -O2 -fvisibility=hidden)
target_link_libraries(grimport PRIVATE log)
set_target_properties(grimport PROPERTIES LINK_FLAGS "-Wl,--gc-sections")

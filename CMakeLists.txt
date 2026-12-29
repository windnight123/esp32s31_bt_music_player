cmake_minimum_required(VERSION 3.22)
include($ENV{IDF_PATH}/tools/cmake/project.cmake)
project(esp32s31_bt_music_player)

# ESP-IDF 6.1 preview + GCC 15: Bluedroid's bta_dm_act.c emits
# -Wstringop-truncation for intentional fixed-size name copies. Keep the
# warning visible, but do not let this third-party warning stop the build.
if(CMAKE_C_COMPILER_ID STREQUAL "GNU" AND TARGET __idf_bt)
    target_compile_options(__idf_bt PRIVATE -Wno-error=stringop-truncation)
endif()

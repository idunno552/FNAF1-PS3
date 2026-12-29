cmake_minimum_required(VERSION 3.20)
project(fnaf1_ps3_core LANGUAGES C ASM)

include(ps3-self)

add_executable(fnaf1_ps3_frontend
    src/ps3/main.c
    src/ps3/audio_backend.c
    src/core/game.c
    src/core/perspective_mesh.c
    src/core/game_events.c
    src/core/camera_map.c
    src/core/scare_animation.c
    src/core/scene_engine.c
)

target_compile_features(fnaf1_ps3_frontend PRIVATE c_std_11)
target_include_directories(fnaf1_ps3_frontend PRIVATE
    src/core
    src/ps3
    generated
    "${PS3DEV}/portlibs/ppu/include"
)
target_link_directories(fnaf1_ps3_frontend PRIVATE "${PS3DEV}/portlibs/ppu/lib")
target_link_libraries(fnaf1_ps3_frontend PRIVATE
    dbgfont gcm_cmd gcm_sys io sysutil_audio_out_stub audio_stub sysutil sysmodule rt lv2 m png16 z
)

ps3_add_cg_shader_rsxcgc(fnaf1_ps3_frontend src/ps3/shaders/vpshader.vcg)
ps3_add_cg_shader_rsxcgc(fnaf1_ps3_frontend src/ps3/shaders/fpshader.fcg)
ps3_add_cg_shader_rsxcgc(fnaf1_ps3_frontend src/ps3/shaders/indexed.fcg)
ps3_add_self(fnaf1_ps3_frontend)
option(FNAF_PRELOAD_TEST "Install the preload test alongside the regular game" OFF)
option(FNAF_FRESH_START "Separate Night 1 profile with normal progression" OFF)
set(game_id FNAF10001)
set(game_title "five nights at freddy's")
if(FNAF_FRESH_START)
    set(game_id FNAF10059)
    target_compile_definitions(fnaf1_ps3_frontend PRIVATE FNAF_FRESH_START=1)
elseif(FNAF_PRELOAD_TEST)
    set(game_id FNAF10058)
    target_compile_definitions(fnaf1_ps3_frontend PRIVATE FNAF_PRELOAD_TEST=1)
endif()
target_compile_definitions(fnaf1_ps3_frontend PRIVATE FNAF_APP_ID="${game_id}")
ps3_add_pkg(fnaf1_ps3_frontend
    TITLE "${game_title}"
    APPID ${game_id}
    CONTENTID UP0001-${game_id}_00-FNAFPS3USER00000
    ICON "${CMAKE_CURRENT_SOURCE_DIR}/../Icon.png"
    PKGFILES "${CMAKE_CURRENT_BINARY_DIR}/pkg_files"
)

# Losslessly shrink staged RGBA image payloads before the pkg target gathers
# them. Keep the original private prepared assets untouched in work/prepared.
set(_asset_python "${CMAKE_CURRENT_SOURCE_DIR}/../fnaf-venv/Scripts/python.exe")
if(NOT EXISTS "${_asset_python}")
    find_package(Python3 COMPONENTS Interpreter REQUIRED)
    set(_asset_python "${Python3_EXECUTABLE}")
endif()
add_custom_target(fnaf1_compress_pkg_images
    COMMAND "${_asset_python}"
            "${CMAKE_CURRENT_SOURCE_DIR}/tools/compress_pkg_images.py"
            "${CMAKE_CURRENT_BINARY_DIR}/pkg_files/USRDIR/fnaf1"
    VERBATIM
)
add_dependencies(fnaf1_ps3_frontend_pkg fnaf1_compress_pkg_images)

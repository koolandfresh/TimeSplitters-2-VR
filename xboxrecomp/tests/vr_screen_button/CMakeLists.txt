# vr_screen_button -- the VR core alone, no game, headset or renderer: the
# VR menu's button beside the virtual screen is where it should be, lights
# when a hand aims at it, and that hand's trigger opens the menu
# (src/vr/vr_core.c, screen_button_update).

# Linked as vr_muzzle_sprite is: the renderer's library (vr_core.c is built
# into it), with nv2a_vsh.c built in.
add_executable(vr_screen_button_test test_main.c ${CMAKE_SOURCE_DIR}/src/kernel/nv2a_vsh.c)
target_link_libraries(vr_screen_button_test PRIVATE xbox_d3d8)
if(WIN32)
    target_link_libraries(vr_screen_button_test PRIVATE user32)
endif()
target_include_directories(vr_screen_button_test PRIVATE ${CMAKE_SOURCE_DIR}/src/vr)
if(NOT WIN32)
    target_include_directories(vr_screen_button_test PRIVATE ${CMAKE_SOURCE_DIR}/src/platform)
    target_link_libraries(vr_screen_button_test PRIVATE m)
endif()

add_test(NAME vr_screen_button COMMAND vr_screen_button_test ${CMAKE_CURRENT_BINARY_DIR}/user)

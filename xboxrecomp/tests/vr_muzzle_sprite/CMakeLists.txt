# vr_muzzle_sprite -- the VR core alone, no game, headset or renderer: a
# batch of the title's own screen sprites goes to the gun hand as a muzzle
# flash only when all of it is at the muzzle (src/vr/vr_core.c,
# muzzle_sprite_hand), not a fire whose middle happens to be.

# The renderer's library alone (vr_core.c is built into it), linked as the
# replay tool is (src/replay/CMakeLists.txt): nv2a_vsh.c built in, since
# xbox_d3d8 otherwise reaches it only through xbox_kernel.
add_executable(vr_muzzle_sprite_test test_main.c ${CMAKE_SOURCE_DIR}/src/kernel/nv2a_vsh.c)
target_link_libraries(vr_muzzle_sprite_test PRIVATE xbox_d3d8)
if(WIN32)
    target_link_libraries(vr_muzzle_sprite_test PRIVATE user32)
endif()
target_include_directories(vr_muzzle_sprite_test PRIVATE ${CMAKE_SOURCE_DIR}/src/vr)
if(NOT WIN32)
    target_include_directories(vr_muzzle_sprite_test PRIVATE ${CMAKE_SOURCE_DIR}/src/platform)
    target_link_libraries(vr_muzzle_sprite_test PRIVATE m)
endif()

add_test(NAME vr_muzzle_sprite COMMAND vr_muzzle_sprite_test)

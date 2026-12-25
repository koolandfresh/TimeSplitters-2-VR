# vr_gun_angle -- the VR core alone, no game, headset or renderer: GUN ANGLE
# tips the gun, its shots and its scope together and nothing else, and its
# row in the VR menu is kept (src/vr/vr_core.c, built into the test).

add_executable(vr_gun_angle_test test_main.c ${CMAKE_SOURCE_DIR}/src/kernel/nv2a_vsh.c)
target_link_libraries(vr_gun_angle_test PRIVATE xboxrecomp)
target_include_directories(vr_gun_angle_test PRIVATE ${CMAKE_SOURCE_DIR}/src/vr ${CMAKE_SOURCE_DIR}/src/d3d)
if(NOT WIN32)
    target_include_directories(vr_gun_angle_test PRIVATE ${CMAKE_SOURCE_DIR}/src/platform)
    target_link_libraries(vr_gun_angle_test PRIVATE m)
endif()

add_test(NAME vr_gun_angle COMMAND vr_gun_angle_test ${CMAKE_CURRENT_BINARY_DIR}/user)
add_test(NAME vr_gun_angle_limit COMMAND vr_gun_angle_test ${CMAKE_CURRENT_BINARY_DIR}/user_limit past)

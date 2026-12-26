# vr_pad_hold -- the VR core alone, no game, headset or renderer: a button
# pressed while a title draws faster than it steps its world is seen by one
# of its steps, once (xbox_vr_hold_pad; src/vr/vr_core.c, built into the test).

add_executable(vr_pad_hold_test test_main.c ${CMAKE_SOURCE_DIR}/src/kernel/nv2a_vsh.c)
target_link_libraries(vr_pad_hold_test PRIVATE xboxrecomp)
target_include_directories(vr_pad_hold_test PRIVATE ${CMAKE_SOURCE_DIR}/src/vr ${CMAKE_SOURCE_DIR}/src/d3d)
if(NOT WIN32)
    target_include_directories(vr_pad_hold_test PRIVATE ${CMAKE_SOURCE_DIR}/src/platform)
    target_link_libraries(vr_pad_hold_test PRIVATE m)
endif()

add_test(NAME vr_pad_hold COMMAND vr_pad_hold_test ${CMAKE_CURRENT_BINARY_DIR}/user)

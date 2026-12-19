# vr_eye_memo -- the VR core alone, no game, headset or renderer: the eyes'
# matrices it keeps from one world draw to the next (src/vr/vr_core.c,
# eye_k_3d) are the ones each draw would have worked out, through 40,000
# draws with the views, the camera, the scope and the projection changing
# between them as a session's do.

add_executable(vr_eye_memo_test test_main.c ${CMAKE_SOURCE_DIR}/src/kernel/nv2a_vsh.c)
target_link_libraries(vr_eye_memo_test PRIVATE xboxrecomp)
target_include_directories(vr_eye_memo_test PRIVATE ${CMAKE_SOURCE_DIR}/src/vr)
if(NOT WIN32)
    target_include_directories(vr_eye_memo_test PRIVATE ${CMAKE_SOURCE_DIR}/src/platform)
    target_link_libraries(vr_eye_memo_test PRIVATE m)
endif()

add_test(NAME vr_eye_memo COMMAND vr_eye_memo_test)

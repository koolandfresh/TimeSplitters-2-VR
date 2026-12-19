# vr_menu_lock -- the VR core alone, no game, headset or renderer: the VR
# menu's PAGE LOCK and PAGE DEFAULTS (src/vr/vr_core.c), driven by the
# controllers as a player drives them and read back as the menu is drawn.

add_executable(vr_menu_lock_test test_main.c ${CMAKE_SOURCE_DIR}/src/kernel/nv2a_vsh.c)
target_link_libraries(vr_menu_lock_test PRIVATE xboxrecomp)
target_include_directories(vr_menu_lock_test PRIVATE ${CMAKE_SOURCE_DIR}/src/vr)
if(NOT WIN32)
    target_include_directories(vr_menu_lock_test PRIVATE ${CMAKE_SOURCE_DIR}/src/platform)
    target_link_libraries(vr_menu_lock_test PRIVATE m)
endif()

add_test(NAME vr_menu_lock COMMAND vr_menu_lock_test ${CMAKE_CURRENT_BINARY_DIR}/user)

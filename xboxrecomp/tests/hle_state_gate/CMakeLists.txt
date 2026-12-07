# hle_state_gate -- one source file of the D3D8 replacements, compiled as it
# is beside a host that only remembers what it was told: the render and
# texture stage states that reach the host are the title's at every one of
# 300,000 draws, with the polling's whole-array comparison on, checking and
# off (src/hle/hle_d3d8_state.c, g_seen_rs). No game and no renderer.
#
# The file is the test's own (included by test_main.c, which reads its
# tables to know what is forwarded), not the library's copy: the library is
# linked for the guest registers and nothing of the replacements.

add_executable(hle_state_gate_test test_main.c)
target_include_directories(hle_state_gate_test PRIVATE
    ${CMAKE_SOURCE_DIR}/src/hle ${CMAKE_SOURCE_DIR}/src/d3d ${CMAKE_SOURCE_DIR}/src
    ${CMAKE_SOURCE_DIR}/src/kernel)
target_link_libraries(hle_state_gate_test PRIVATE xboxrecomp)
if(NOT WIN32)
    target_include_directories(hle_state_gate_test PRIVATE ${CMAKE_SOURCE_DIR}/src/platform)
endif()

add_test(NAME hle_state_gate COMMAND hle_state_gate_test)

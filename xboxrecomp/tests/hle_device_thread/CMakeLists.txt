# hle_device_thread -- the device thread (RECOMP_D3D8_DEVICE_THREAD): what the
# title queues runs in order on a thread of its own, waits return once it
# has, and a stretch the title's thread runs itself never overlaps it. A
# million calls, src/hle/hle_d3d8_record.c compiled as it is (test_main.c
# includes it); the rest of the runtime it names is stubs.c. No game, no
# renderer.

add_executable(hle_device_thread_test test_main.c stubs.c)
target_include_directories(hle_device_thread_test PRIVATE
    ${CMAKE_SOURCE_DIR}/include
    ${CMAKE_SOURCE_DIR}/src/hle ${CMAKE_SOURCE_DIR}/src/d3d ${CMAKE_SOURCE_DIR}/src
    ${CMAKE_SOURCE_DIR}/src/kernel ${CMAKE_SOURCE_DIR}/src/config)
if(NOT WIN32)
    target_include_directories(hle_device_thread_test PRIVATE ${CMAKE_SOURCE_DIR}/src/platform)
    target_link_libraries(hle_device_thread_test PRIVATE platform)
endif()

add_test(NAME hle_device_thread COMMAND hle_device_thread_test)

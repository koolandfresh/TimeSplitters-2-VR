# guest_lock_wake -- the guest lock alone, no game and no guest memory: a host
# thread that asks for it (as an interrupt's or the vblank's does) gets it
# when the holder lets go at a back edge, not at its next millisecond look
# (xbox_memory_layout.c, guest_wake_host). `guest_lock_wake_test polled` runs
# the old way, to compare by hand.

add_executable(guest_lock_wake_test test_main.c)
target_link_libraries(guest_lock_wake_test PRIVATE xboxrecomp)
if(NOT WIN32)
    target_include_directories(guest_lock_wake_test PRIVATE ${CMAKE_SOURCE_DIR}/src/platform)
endif()

add_test(NAME guest_lock_wake COMMAND guest_lock_wake_test)

# rhi_eyes -- the Vulkan backend's two-eye drawing, with no headset or title.
#
# Draws what a headset's frame is made of and a captured frame is not: a
# layered scene in one pass (multiview), the HUD's side list, a depth kept
# unstored, passes ended and resumed, visibility tests, targets made again.
# It checks the picture's own points and writes every layer to a file, so
# the two ways the backend draws can be compared byte for byte:
#
#   rhi_eyes a.bin
#   RECOMP_VK_API11=1 rhi_eyes b.bin        (then compare a.bin and b.bin)
#
# It needs a Vulkan device with multiview, so ctest does not run it.
if(XBOXRECOMP_VULKAN AND NOT ANDROID)
    add_executable(rhi_eyes test_main.c ${CMAKE_CURRENT_SOURCE_DIR}/../../src/kernel/nv2a_vsh.c)
    target_include_directories(rhi_eyes PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/../../src/d3d
        ${CMAKE_CURRENT_SOURCE_DIR}/../../src/kernel)
    target_link_libraries(rhi_eyes PRIVATE xbox_d3d8)
    if(WIN32)
        target_link_libraries(rhi_eyes PRIVATE user32)
    endif()
endif()

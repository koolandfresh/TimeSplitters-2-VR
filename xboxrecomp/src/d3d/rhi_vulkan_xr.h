/*
 * rhi_vulkan_xr.h -- what an OpenXR runtime needs from the Vulkan backend.
 *
 * XR_KHR_vulkan_enable2 has the runtime make the Vulkan instance and device
 * (it adds the extensions it needs and picks the GPU the headset is on), and
 * hands back swap chain images that the application draws into. So, when a
 * VR session is wanted (src/vr), the backend:
 *
 *   - makes its instance, physical device and device through the hooks
 *     below instead of directly, and reports the queue it chose;
 *   - makes no window swap chain: nothing is shown in a window, and on a
 *     headset presenting to one would only compete with the compositor;
 *   - wraps each XrSwapchain image as an RhiImage the renderer can draw
 *     into and resolve onto, without owning it.
 *
 * Everything here is Vulkan-only and compiled only where the Vulkan backend
 * is (rhi_vulkan.c). Handles are passed as uint64_t / void * so this header
 * does not need the Vulkan headers to be read by src/vr.
 */
#ifndef RHI_VULKAN_XR_H
#define RHI_VULKAN_XR_H

#include <stdint.h>
#include "rhi.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Each title frame's GPU time (ms) finished since the last call, oldest
 * first, at most `max`: how many. As soon as its submissions finish, for
 * dynamic resolution (src/vr). */
int rhi_vulkan_gpu_frames(double *ms, int max);
/* ... none waiting: what is in flight is waited for and dropped (the VR
 * menu's frames). */
void rhi_vulkan_gpu_frames_reset(void);
void rhi_vulkan_cache_checkpoint(void);

typedef struct RhiVulkanXrHooks {
    void *ctx;
    /* vkCreateInstance's arguments: (const VkInstanceCreateInfo *, gipa) ->
     * VkInstance. 0 on success. */
    int (*create_instance)(void *ctx, const void *instance_ci, void *gipa, void **out_instance);
    /* -> the VkPhysicalDevice the headset is on. */
    int (*physical_device)(void *ctx, void *instance, void **out_pd);
    /* vkCreateDevice's arguments for that device -> VkDevice. */
    int (*create_device)(void *ctx, void *pd, const void *device_ci, void *gipa, void **out_device);
    /* The device is made: the session can be created now. */
    void (*device_ready)(void *ctx, void *instance, void *pd, void *device,
                         uint32_t queue_family, uint32_t queue_index);
} RhiVulkanXrHooks;

/* Set before the device is created (rhi_device_create). NULL clears. */
void rhi_vulkan_set_xr_hooks(const RhiVulkanXrHooks *hooks);
int  rhi_vulkan_xr_mode(void);

/* An image the runtime owns (an XrSwapchainImageVulkan2KHR's image) as an
 * RhiImage: drawable as a render target and resolvable onto. Destroying the
 * RhiImage frees only the wrapper. vk_format is a VkFormat. */
RhiImage *rhi_vulkan_wrap_image(uint64_t vk_image, uint32_t vk_format, RhiFormat format,
                                uint32_t width, uint32_t height, uint32_t array_layers);

/* A wrapped image the runtime made with
 * VK_IMAGE_CREATE_MULTISAMPLED_RENDER_TO_SINGLE_SAMPLED_BIT_EXT (asked for
 * through XR_META_vulkan_swapchain_create_info): drawn with `samples`
 * samples and resolved into itself as each scope ends, as an image the
 * renderer made with render_samples is. 0 when the device cannot. */
int rhi_vulkan_image_set_msrtss(RhiImage *img, uint32_t samples);

/* Foveation in anti-aliased scopes too (1), or only in scopes drawn with
 * one sample (0, the default: the two together were untried). */
void rhi_vulkan_set_foveation_msaa(int on);

/* After xrWaitSwapchainImage: the image's contents are undefined, and it is
 * ours to draw into until it is released. */
void rhi_vulkan_external_acquired(RhiImage *img);

/* Before xrReleaseSwapchainImage: moves the image to the layout the runtime
 * expects (COLOR_ATTACHMENT_OPTIMAL) and submits everything recorded so far,
 * so the runtime's own queue submission comes after it. */
void rhi_vulkan_external_release(RhiImage *img);

/* Submits what has been recorded (no present, no frame advance). */
void rhi_vulkan_flush(void);

/* The barrier half of rhi_vulkan_external_release, without its submit: for
 * several images handed back at once, each made ready and then one
 * rhi_vulkan_flush_frame before their xrReleaseSwapchainImage. Submitting
 * per image made the next image's recording wait for the GPU to finish the
 * one before (each submission is the same frame's, which begin_recording
 * waits for). */
void rhi_vulkan_external_ready(RhiImage *img);

/* Submits what has been recorded and moves on to the next frame of
 * commands, so what is recorded next does not wait for this. */
void rhi_vulkan_flush_frame(void);

/* The GPU's time over every submission so far, ms (0 where it cannot be
 * measured): the difference between two title frames is the GPU's work
 * for one, a frame or two late. */
double rhi_vulkan_gpu_ms_total(void);

/* Whether the device draws multiview (two layers of a target in one pass):
 * what a headset's single-pass stereo needs. */
int  rhi_vulkan_multiview(void);

/* At most this many views (layers) are drawn of a layered target from the
 * next rendering scope on; 0 draws every layer it has. A layer past the
 * limit is neither drawn, cleared, loaded nor stored: a headset's scene
 * keeps its scope layer for when a scope is up and pays nothing for it
 * otherwise. Set between frames. */
void rhi_vulkan_set_view_limit(uint32_t views);

/* Fixed foveated rendering of a layered (multiview) target, through a
 * fragment density map (VK_EXT_fragment_density_map, asked for only when an
 * XR runtime makes the device): 0 off, 1 low, 2 medium, 3 high -- how far
 * from each layer's centre the picture is shaded at half and at a quarter of
 * its resolution. cx, cy: each layer's centre (where the eye looks straight
 * ahead), 0..1 across and down the image; a layer past n is drawn whole
 * (a scope's). Applied from the next scope. 1 if the device can. */
int  rhi_vulkan_set_foveation(int level, const float *cx, const float *cy, uint32_t n);

#ifdef __cplusplus
}
#endif

#endif

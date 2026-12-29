/**
 * rhi_vulkan.c -- the Vulkan backend of rhi.h.
 *
 * docs/technical/vulkan-backend.md is the design; the section numbers below
 * are its. The shape, in short:
 *
 *  - Vulkan 1.3 core: dynamic rendering (no render passes or framebuffers),
 *    extended dynamic state (cull, winding, depth, stencil and topology are
 *    not in the pipeline key), synchronization2, maintenance4 (a vertex
 *    program writes float4 texture coordinates that some pixel shaders read
 *    as float3), and one small descriptor set (rhi_vulkan_bindings.h):
 *    sets cached for the frame with the constant buffers as dynamic
 *    offsets (bind_descriptors), or push descriptors
 *    (RECOMP_VK_PUSH_DESCRIPTORS=1, the old way).
 *  - A Vulkan 1.1 driver with the extensions those came from is taken too
 *    (V.vk11, "Vulkan 1.1" below): the Quest 2's and the Quest Pro's, which
 *    have all of it but dynamic rendering, so there a scope is a render
 *    pass and a framebuffer. RECOMP_VK_API11=1 draws that way on any device.
 *  - HLSL goes to SPIR-V through DXC (rhi_vulkan_dxc.cpp), after the same
 *    d3d8_hlsl_note the D3D11 backend calls.
 *  - The RHI's binding model looks immediate; the pipeline is found or
 *    built at draw time from what is bound (section 4.5).
 *  - Y is flipped with a negative viewport height, and the one winding
 *    inversion that pays for it is in raster_front_face() (section 4.4).
 *  - Barriers are deliberately coarse for bring-up: every image that can be
 *    a target lives in GENERAL, every image that can only be sampled lives
 *    in SHADER_READ_ONLY_OPTIMAL, and every operation outside a rendering
 *    scope is followed by a full memory barrier (section 4.7). Correct
 *    first; section 4.8's batching is a later step.
 *  - Buffers the CPU rewrites are renamed, the way D3D11 renames a
 *    WRITE_DISCARD map: vertex and index buffers get a new version when the
 *    current one is still in flight, and constant buffers are a CPU copy
 *    snapshotted into a per-frame ring when a draw needs them (section 4.6).
 *
 * Reading pixels back (rhi_image_readback) submits and waits, so every probe
 * that looks at pixels works here unchanged.
 */

#if defined(RHI_HAVE_VULKAN)

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#else
#include <dlfcn.h>
#include <unistd.h>
#if defined(__APPLE__)
#include <mach-o/dyld.h>
#endif
#endif
#include "volk.h"
#include "vk_mem_alloc.h"
#if !defined(_WIN32) && !defined(__APPLE__)
/* Linux's two window systems, as RhiNativeWindow describes them. Their
 * surface structs are declared by these two Vulkan headers, which want only
 * the handle types below; X11's own headers would bring macros (None, Bool,
 * Status, Success) into this file. The entry points are looked up from the
 * instance (create_native_surface), since volk loads only what its own build
 * enabled. */
typedef struct _XDisplay Display;
typedef unsigned long Window;
typedef unsigned long VisualID;
struct wl_display;
struct wl_surface;
#include <vulkan/vulkan_xlib.h>
#include <vulkan/vulkan_wayland.h>
#if defined(__ANDROID__)
#include <android/native_window.h>
#include <pthread.h>
#include <vulkan/vulkan_android.h>
#endif
#endif

#include <ctype.h>
#include <float.h>
#include <math.h>
#include <time.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "rhi_backend.h"
#include "rhi_vulkan_bindings.h"
#include "rhi_shader_cache.h"
#include "rhi_vulkan_xr.h"

/* d3d8_compile.c: every backend shows each HLSL source to it first. */
void d3d8_hlsl_note(const char *src, size_t len, const char *name,
                    const RhiMacro *macros, const char *entry, const char *target);
/* rhi_vulkan_dxc.cpp */
int rhi_vk_dxc_compile(uint32_t stage, const RhiShaderSource *src,
                       uint32_t **spirv, size_t *spirv_bytes, char *err, size_t err_len);

/* Frames of commands in flight: two for a window, three for a headset. On a
 * headset a title frame submits twice (its own draws at its present, then
 * the copies onto the XR images), so with two the next title frame recorded
 * into the frame the copies had just gone to, and waited for the GPU to
 * finish the whole of the frame before. */
#define FRAMES          5
/* GPU time by pass: passes timed in one recording (a timestamp before and
 * one after each, beside the recording's own two); any past it are told as
 * not timed. A headset's title frame has 4-8. */
#define PT_MAX          32
#define TS_SLOT         (2u + 2u * PT_MAX)
#define FRAMES_WINDOW   2
/* A headset frame submits twice (the title's draws at its present, then the
 * copies onto the XR images: next_frame each), so with three slots the next
 * title frame waited at its first draw for the GPU to finish the whole of
 * the one before: the CPU never got a frame ahead. Five keep two title
 * frames in flight. RECOMP_VK_XR_FRAMES=3 for the old count. */
#define MAX_SC_IMAGES   8
#define RING_CHUNK      (8u << 20)
#define MAX_VB          16
#define MAX_TEX         16
#define OCCL_QUERIES 8192u   /* rhi_occlusion_*: one a counted draw */
#define MAX_UBO         8
#define MAX_REFL        32

/* ---- objects ------------------------------------------------------------------ */

typedef struct {
    VkBuffer      b;
    VmaAllocation a;
    uint8_t      *p;
    uint64_t      used;             /* the submission that last read it */
} BufVer;

struct RhiBuffer {
    RhiBufferDesc desc;
    int           uniform;
    /* constant buffers: the CPU copy and where the last snapshot went */
    uint8_t      *shadow;
    int           dirty;
    uint64_t      snap_frame;
    VkBuffer      snap_b;
    VkDeviceSize  snap_off, snap_range;
    /* everything else: versions, renamed on a discard */
    BufVer       *ver;
    uint32_t      nver, cap, cur;
};

struct RhiImage {
    RhiImageDesc       desc;
    volatile long      refs;
    int                swapchain;   /* stands for the acquired swap chain image */
    int                external;    /* another owner's VkImage (an XR swap chain's) */
    VkImage            image;
    VmaAllocation      alloc;
    VkFormat           format;
    VkImageAspectFlags aspect;
    VkImageLayout      layout;      /* the whole image */
    VkImageLayout      steady;      /* the layout it lives in between operations */
    uint32_t           msrtss;      /* desc.render_samples, where given (V.feat_msrtss) */
    uint32_t           area_w, area_h;  /* rhi_image_set_render_extent: drawn within (0: whole) */
    /* A depth's passes that load it, counted from its last clear (the
     * depth kept, begin_rendering): bit k of dk_cur, the k-th wrote to it;
     * dk_prev, the same before that clear. */
    uint32_t           dk_cur, dk_prev, dk_n;
    /* The pass count: MB of it a pass stored that nothing has read since,
     * and what ended that pass. */
    double             ps_unread_mb;
    const char        *ps_unread_why;
};

struct RhiView {
    uint32_t     kind;
    RhiImage    *image;
    int          swapchain;
    VkImageView  view;
    VkImageViewType type;
    uint32_t     base_mip, base_layer, layers;
    uint32_t     width, height;     /* of the viewed mip */
    VkFormat     format;            /* its own: a pipeline drawing to it is made for this */
};

/* The part of a view that is drawn to: the whole of it, or the part of its
 * image's first mip given by rhi_image_set_render_extent (dynamic
 * resolution: the scene drawn into its top-left corner). */
static uint32_t view_w(const RhiView *v)
{
    return v->image && v->image->area_w && !v->base_mip && v->image->area_w < v->width ? v->image->area_w
                                                                                     : v->width;
}

static uint32_t view_h(const RhiView *v)
{
    return v->image && v->image->area_h && !v->base_mip && v->image->area_h < v->height ? v->image->area_h
                                                                                      : v->height;
}

typedef struct {
    uint32_t binding;
    uint32_t kind;                  /* 1 uniform buffer, 2 sampled image, 3 sampler */
    uint32_t dim, arrayed, ms;      /* images: SPIR-V Dim, Arrayed, MS */
    uint32_t block_size;            /* uniform buffers: bytes the shader declares */
} Refl;

typedef struct {
    char     sem[40];
    uint32_t index;
    uint32_t location;
    uint32_t loc_word;              /* where the Location literal sits, for patching */
} ReflIO;

struct RhiShader {
    uint32_t       stage;
    uint64_t       id;
    VkShaderModule module;
    uint32_t      *code;
    size_t         words;
    char           entry[64];
    Refl           b[MAX_REFL];
    uint32_t       nb;
    ReflIO         in[32], out[32];
    uint32_t       nin, nout;
};

struct RhiVertexLayout {
    uint64_t         id;
    RhiVertexElement e[32];
    char             names[32][40];
    uint32_t         n;
};

struct RhiBlendState   { RhiBlendDesc d; };
struct RhiDepthState   { RhiDepthDesc d; };
struct RhiRasterState  { RhiRasterDesc d; };
struct RhiSampler      { VkSampler s; RhiSamplerDesc d; };

/* ---- the device ------------------------------------------------------------------ */

typedef struct {
    VkBuffer      b;
    VmaAllocation a;
    uint8_t      *p;
    VkDeviceSize  size;
} Chunk;

typedef struct {
    Chunk        *c;
    uint32_t      n, cap, cur;
    VkDeviceSize  off;
} Ring;

/* The descriptor sets one frame slot has made (bind_descriptors), found by
 * what they hold; all of them go when the slot comes round again. */
#define DS_BUCKETS 1024
#define DS_POOL_SETS 1024
typedef struct {
    uint32_t        hash, key_at, key_n;
    int32_t         next;
    VkDescriptorSet set;
} DsEntry;
typedef struct {
    VkDescriptorPool *pool;
    uint32_t          npool, cur;
    DsEntry          *e;
    uint32_t          ne, cap_e;
    uint64_t         *key;
    uint32_t          nkey, cap_key;
    int32_t           head[DS_BUCKETS];
    int               ready;
    uint32_t          made, hits;   /* this slot's last frame, for the stats line */
} DsCache;

typedef struct {
    VkCommandPool   pool;
    VkCommandBuffer cmd;
    VkSemaphore     acquire;
    uint64_t        last_serial;
    Ring            ring;
    DsCache         ds;
    int             ts_pending;     /* its two timestamps were written (gpu time) */
    int             ts_copies;      /* ... by a submission of rhi_vulkan_flush_frame's */
    int             ts_present;     /* ... by a present's */
    /* GPU time by pass (pt_begin): how many passes this recording timed,
     * and the tag each was begun under. */
    uint32_t        pt_n;
    const char     *pt_tag[PT_MAX];
    /* The side list (rhi_side): secondary command buffers, the next one
     * nside, begun while side_begun; each is played into cmd once. */
    VkCommandBuffer side[2];
    uint32_t        nside;
    int             side_begun;
    /* Vulkan 1.1 (V.vk11): a render pass cannot begin in a secondary
     * command buffer, so there the side lists are primaries and the frame's
     * own commands are cut where one is played: `cmd` is the part being
     * recorded, `done` what goes before it, in order. One part otherwise. */
    VkCommandBuffer part[3];
    uint32_t        npart;
    VkCommandBuffer done[4];
    uint32_t        ndone;
} Frame;

enum { T_BUFFER, T_IMAGE, T_VIEW, T_SAMPLER, T_MODULE, T_FRAMEBUFFER };
typedef struct {
    int      kind;
    uint64_t serial;
    uint64_t h;                     /* the Vulkan handle */
    VmaAllocation a;
} Trash;

typedef struct {
    uint64_t    vs, ps, layout;
    RhiBlendDesc blend;
    uint32_t    sample_mask;
    uint32_t    fill, depth_clamp;
    VkFormat    color, depth;
    uint32_t    samples;
    uint32_t    topo_class;
    uint32_t    view_mask;      /* multiview: a pipeline is built for its view mask */
    uint32_t    fdm;            /* drawn with a fragment density map (foveation) */
    uint32_t    msrtss;         /* drawn in a multisampled-to-single-sampled scope */
} PipeKey;

typedef struct {
    PipeKey    key;
    VkPipeline pipe;
    Refl       b[MAX_REFL * 2];
    uint32_t   nb;
    uint32_t   vb_slots[MAX_VB];
    uint32_t   nvb;
} Pipe;

static struct {
    VkInstance               instance;
    VkDebugUtilsMessengerEXT messenger;
    VkSurfaceKHR             surface;
#if defined(__ANDROID__)
    const RhiNativeWindow   *native;    /* the host's handles, kept by the host */
    ANativeWindow           *awin;      /* the window V.surface was made on (a reference) */
#endif
    VkPhysicalDevice         pd;
    VkPhysicalDeviceProperties props;
    VkDevice                 dev;
    VkQueue                  queue;
    uint32_t                 qfamily;
    VmaAllocator             vma;
    VkFormat                 depth24;       /* D24S8, or D32S8 where there is none */
    int feat_depth_clamp, feat_fill, feat_bias_clamp, feat_aniso, feat_border, feat_lod_bias;
    int feat_query_reset, feat_precise, feat_multiview;
    /* Fixed foveation (rhi_vulkan_set_foveation): a density map, made for
     * the layered target it is used with; the level and centres asked. */
    int                      feat_fdm;
    VkExtent2D               fdm_texel;     /* the device's smallest density texel */
    struct {
        VkImage        image;
        VmaAllocation  alloc;
        VkImageView    view;
        uint32_t       w, h, layers;        /* of the part drawn it was made for */
        uint32_t       full_w, full_h;      /* ... and of the whole attachment it covers */
        int            level;               /* what it holds */
        float          cx[4], cy[4];
        uint32_t       n;
    } fdm;
    struct { int level; float cx[4], cy[4]; uint32_t n; } fdm_want;
    int                      scope_fdm;     /* the open scope has the map */
    /* GPU time by pass: the tag passes are begun under (rhi_pass_tag), and
     * the open scope's timestamp pair on the frame's own commands, plus
     * one (0 none: a side list's scope, or past PT_MAX). */
    const char              *tag;
    uint32_t                 scope_pt;
    int                      vk11;          /* driven through Vulkan 1.1 and extensions */
    int                      feat_store_none;   /* a pass may leave an attachment unstored */
    int                      feat_msrtss;   /* VK_EXT_multisampled_render_to_single_sampled */
    uint32_t                 scope_msaa;    /* the open scope's samples, so drawn; 0 none */
    int                      validation;

    VkDescriptorSetLayout    set_layout;
    VkPipelineLayout         pipe_layout;
    VkPipelineCache          pcache;

    VkSemaphore              timeline;
    uint64_t                 submitted, completed;
    Frame                    frames[FRAMES];
    uint32_t                 fi, nframes;
    uint64_t                 frame_no;
    int                      recording, rendering;
    VkExtent2D               area;
    uint32_t                 view_mask;     /* of the open rendering scope: multiview */
    /* The open scope's attachments. Binding other targets does not end it:
     * the next draw or clear on them does (begin_rendering), so a target
     * bound and put back with nothing drawn on it in between costs no
     * second scope -- on a tiled GPU, no store and reload of the first. */
    RhiView                 *scope_c, *scope_d;
    /* The open scope's depth is kept as it was, not stored (begin_rendering,
     * "the depth kept"), and which of its depth's loading passes it is
     * (RhiImage.dk_*; -1, a pass that clears it). */
    int                      scope_keep_d, scope_dk;
    /* A clear of the bound target made while no scope is open: the next
     * scope begins with it as its load (CLEAR), instead of loading the old
     * contents only to clear them. On a tiled GPU that load is a read of
     * the whole attachment; a headset's layered scene is tens of MB. Any
     * end of a scope that finds one waiting begins a scope for it first
     * (end_rendering_at), so it is never lost or reordered. */
    struct {
        RhiView           *c, *d;
        float              rgba[4];
        VkImageAspectFlags aspect;          /* of d's */
        float              z;
        uint32_t           s;
    } pend;

    Trash                   *trash;
    uint32_t                 ntrash, trash_cap;

    Pipe                   **pipes;
    uint32_t                 pipe_cap, npipes, checkpoint_pipes;
    Pipe                    *recent[64];  /* non-owning, stable through table growth */
    uint64_t                 next_id;

    /* dummies for what a draw leaves unbound */
    RhiImage                *dummy_img[5];  /* 2D, 2D array, cube, 3D, 2D MS */
    RhiView                 *dummy_view[5];
    VkBuffer                 zero_b;
    VmaAllocation            zero_a;
    VkSampler                default_sampler;
    VkBuffer                 read_b;
    VmaAllocation            read_a;
    uint8_t                 *read_p;
    VkDeviceSize             read_size;

    /* bound state */
    RhiView         *rt_color, *rt_depth;
    RhiViewport      vp[16];
    uint32_t         nvp;
    RhiRect          scissor;
    uint32_t         topology;
    RhiVertexLayout *layout;
    struct { RhiBuffer *b; uint32_t stride, offset; } vb[MAX_VB];
    RhiBuffer       *ib;
    uint32_t         ib_bits, ib_offset;
    /* What the command buffer being recorded has bound, so a draw binds a
     * vertex or index buffer only when it differs (prepare_draw,
     * v_draw_indexed): forgotten with each new command buffer. */
    struct { VkBuffer b; VkDeviceSize off, stride; int set; } cmd_vb[MAX_VB];
    VkBuffer         cmd_ib;
    VkDeviceSize     cmd_ib_off;
    uint32_t         cmd_ib_bits;
    RhiShader       *vs, *ps;
    RhiBuffer       *ubo[2][MAX_UBO];
    RhiView         *tex[MAX_TEX];
    RhiSampler      *smp[MAX_TEX];
    RhiBlendState   *blend;
    float            blend_factor[4];
    uint32_t         sample_mask;
    RhiDepthState   *depth;
    uint32_t         stencil_ref;
    RhiRasterState  *raster;
    VkPipeline       cur_pipe;
    /* Descriptor sets (bind_descriptors) rather than push descriptors, and
     * the set and constant buffer offsets the command buffer holds. */
    int              use_sets;
    VkDescriptorSet  cur_set;
    uint32_t         cur_offs[16];
    /* The dynamic state the command buffer currently holds, so a draw sets
     * only what changed. Dynamic state lives in the command buffer and
     * persists across pipeline binds (every pipeline here declares the
     * same dynamic states), so this is valid from the first draw of a
     * recording until submit; begin_recording clears it. Setting all of
     * it on every draw was some twenty driver calls a draw, measured at a
     * few percent of Outrun 2's guest thread in a race. */
    struct {
        int                  valid;
        VkViewport           vp;
        VkRect2D             sc;
        VkCullModeFlags      cull;
        VkFrontFace          front_face;
        VkPrimitiveTopology  topo;
        VkBool32             bias_enable;
        float                bias[3];
        VkBool32             depth_test, depth_write;
        VkCompareOp          depth_cmp;
        VkBool32             stencil_test;
        struct { VkStencilOp fail, pass, depth_fail; VkCompareOp cmp; } front, back;
        uint32_t             read_mask, write_mask, ref;
        float                blend_const[4];
    } dyn;

    /* Occlusion counting (rhi_occlusion_*): one query a draw while a test is
     * open, taken in order from the pool and reset from the host when the
     * pool is used up. A generation tells a test whose queries were reused. */
    VkQueryPool      occl_pool;
    /* GPU time a submission takes (the pass count's line): two timestamps a
     * frame slot, read back when the slot comes round again. */
    VkQueryPool      ts_pool;
    double           ts_period;     /* ns a tick */
    uint32_t         occl_next, occl_first, occl_gen;
    int              occl_counting, occl_overflow;
} V;

static struct {
    VkSwapchainKHR   sc;
    VkFormat         format;
    VkExtent2D       extent;
    uint32_t         count, index;
    VkImage          images[MAX_SC_IMAGES];
    VkImageView      views[MAX_SC_IMAGES];
    VkImageLayout    layouts[MAX_SC_IMAGES];
    VkSemaphore      done[MAX_SC_IMAGES];
    int              acquired, wait_pending, stale;
    /* The swap chain was made without the surface's rotation (create_swapchain),
     * so Android calls every acquire and present suboptimal; that is not a
     * reason to make it again. */
    int              unrotated;
    VkPresentModeKHR mode;
    uint32_t         interval;
    int              vrr;               /* rhi_swapchain_set_vrr */
    RhiImage         proxy_image;
    RhiView          proxy_view;
} SC;

static void full_barrier(VkCommandBuffer cb);
static void end_rendering_at(const char *why);
/* Every end of a rendering scope names its caller, for the pass count
 * (pass_note). */
#define end_rendering() end_rendering_at(__func__)
static void pass_begun(const RhiView *c, const RhiView *d, int load_c, int load_d);
static void pass_ended(const char *why, int store_c, int store_d);
static int  begin_rendering(void);
static int  fdm_ready(uint32_t w, uint32_t h, uint32_t full_w, uint32_t full_h, uint32_t layers);
static uint32_t g_view_limit;           /* rhi_vulkan_set_view_limit; 0 none */
static uint32_t g_fdm_n, g_fdm_whole;   /* two-eye passes foveated; left whole as they load (pass_frame) */
static int      g_fdm_msaa;             /* rhi_vulkan_set_foveation_msaa */

/* An OpenXR runtime making the instance and device (rhi_vulkan_xr.h). Kept
 * outside V, which device creation clears. */
static RhiVulkanXrHooks g_xr;
static int              g_xr_set;

/* The render thread (rhi_thread.c): every call queued for it has been made
 * when this returns. The entry points below that are not in the backend's
 * table -- a headset's frame calls them directly (src/vr/vr_openxr.c) --
 * begin with it, as the table's own waited-for calls do in the wrapper. */
void rhi_thread_sync(void);

void rhi_vulkan_set_xr_hooks(const RhiVulkanXrHooks *hooks)
{
    g_xr_set = hooks != NULL;
    if (hooks)
        g_xr = *hooks;
    else
        memset(&g_xr, 0, sizeof g_xr);
}

int rhi_vulkan_xr_mode(void)
{
    return g_xr_set;
}

#define VKCHECK(call, what) do { VkResult r_ = (call); if (r_ != VK_SUCCESS) { \
    fprintf(stderr, "[RHI] vulkan: %s failed (%d)\n", what, (int)r_); return -1; } } while (0)

/* ---- formats (section 4.9) -------------------------------------------------------- */

static VkFormat vk_format(RhiFormat f)
{
    switch (f) {
    case RHI_FORMAT_R32G32B32A32_FLOAT: return VK_FORMAT_R32G32B32A32_SFLOAT;
    case RHI_FORMAT_R32G32B32A32_SINT:  return VK_FORMAT_R32G32B32A32_SINT;
    case RHI_FORMAT_R32G32B32_FLOAT:    return VK_FORMAT_R32G32B32_SFLOAT;
    case RHI_FORMAT_R16G16B16A16_FLOAT: return VK_FORMAT_R16G16B16A16_SFLOAT;
    case RHI_FORMAT_R16G16B16A16_UNORM: return VK_FORMAT_R16G16B16A16_UNORM;
    case RHI_FORMAT_R16G16B16A16_SNORM: return VK_FORMAT_R16G16B16A16_SNORM;
    case RHI_FORMAT_R32G32_FLOAT:       return VK_FORMAT_R32G32_SFLOAT;
    /* DXGI names packed formats from the low bits up and Vulkan from the
     * high bits down: the layouts agree where the names disagree. */
    case RHI_FORMAT_R10G10B10A2_UNORM:  return VK_FORMAT_A2B10G10R10_UNORM_PACK32;
    case RHI_FORMAT_R11G11B10_FLOAT:    return VK_FORMAT_B10G11R11_UFLOAT_PACK32;
    case RHI_FORMAT_R8G8B8A8_UNORM:     return VK_FORMAT_R8G8B8A8_UNORM;
    case RHI_FORMAT_R8G8B8A8_SNORM:     return VK_FORMAT_R8G8B8A8_SNORM;
    case RHI_FORMAT_R16G16_FLOAT:       return VK_FORMAT_R16G16_SFLOAT;
    case RHI_FORMAT_R16G16_UNORM:       return VK_FORMAT_R16G16_UNORM;
    case RHI_FORMAT_R16G16_SNORM:       return VK_FORMAT_R16G16_SNORM;
    case RHI_FORMAT_D32_FLOAT:          return VK_FORMAT_D32_SFLOAT;
    case RHI_FORMAT_R32_FLOAT:          return VK_FORMAT_R32_SFLOAT;
    case RHI_FORMAT_R32_UINT:           return VK_FORMAT_R32_UINT;
    case RHI_FORMAT_D24_UNORM_S8_UINT:  return V.depth24 ? V.depth24 : VK_FORMAT_D24_UNORM_S8_UINT;
    case RHI_FORMAT_R8G8_UNORM:         return VK_FORMAT_R8G8_UNORM;
    case RHI_FORMAT_R8G8_SNORM:         return VK_FORMAT_R8G8_SNORM;
    case RHI_FORMAT_R16_FLOAT:          return VK_FORMAT_R16_SFLOAT;
    case RHI_FORMAT_D16_UNORM:          return VK_FORMAT_D16_UNORM;
    case RHI_FORMAT_R16_UNORM:          return VK_FORMAT_R16_UNORM;
    case RHI_FORMAT_R16_UINT:           return VK_FORMAT_R16_UINT;
    case RHI_FORMAT_R16_SNORM:          return VK_FORMAT_R16_SNORM;
    case RHI_FORMAT_R8_UNORM:           return VK_FORMAT_R8_UNORM;
    case RHI_FORMAT_A8_UNORM:           return VK_FORMAT_R8_UNORM;         /* swizzled in views */
    case RHI_FORMAT_BC1_UNORM:          return VK_FORMAT_BC1_RGBA_UNORM_BLOCK;
    case RHI_FORMAT_BC2_UNORM:          return VK_FORMAT_BC2_UNORM_BLOCK;
    case RHI_FORMAT_BC3_UNORM:          return VK_FORMAT_BC3_UNORM_BLOCK;
    case RHI_FORMAT_BC5_UNORM:          return VK_FORMAT_BC5_UNORM_BLOCK;
    case RHI_FORMAT_B5G6R5_UNORM:       return VK_FORMAT_R5G6B5_UNORM_PACK16;
    case RHI_FORMAT_B5G5R5A1_UNORM:     return VK_FORMAT_A1R5G5B5_UNORM_PACK16;
    case RHI_FORMAT_B8G8R8A8_UNORM:     return VK_FORMAT_B8G8R8A8_UNORM;
    case RHI_FORMAT_B8G8R8X8_UNORM:     return VK_FORMAT_B8G8R8A8_UNORM;   /* alpha forced in views */
    /* Core only in 1.3, and the Quest 2 has no VK_EXT_4444_formats: there the
     * same bits under a 1.0 name, put in order in views. */
    case RHI_FORMAT_B4G4R4A4_UNORM:     return V.vk11 ? VK_FORMAT_R4G4B4A4_UNORM_PACK16
                                                      : VK_FORMAT_A4R4G4B4_UNORM_PACK16;
    default:                            return VK_FORMAT_UNDEFINED;
    }
}

static int is_depth_format(VkFormat f)
{
    return f == VK_FORMAT_D16_UNORM || f == VK_FORMAT_D32_SFLOAT ||
           f == VK_FORMAT_D24_UNORM_S8_UINT || f == VK_FORMAT_D32_SFLOAT_S8_UINT;
}

static int has_stencil(VkFormat f)
{
    return f == VK_FORMAT_D24_UNORM_S8_UINT || f == VK_FORMAT_D32_SFLOAT_S8_UINT;
}

static VkImageAspectFlags aspect_of(VkFormat f)
{
    if (!is_depth_format(f))
        return VK_IMAGE_ASPECT_COLOR_BIT;
    return VK_IMAGE_ASPECT_DEPTH_BIT | (has_stencil(f) ? VK_IMAGE_ASPECT_STENCIL_BIT : 0);
}

static int format_ok(VkFormat f, VkFormatFeatureFlags need)
{
    VkFormatProperties p;
    vkGetPhysicalDeviceFormatProperties(V.pd, f, &p);
    return (p.optimalTilingFeatures & need) == need;
}

/* Section 4.9's other half: the format table is the same on every device,
 * what a device can do with each entry is not. Said once at device creation,
 * and only what is missing: a format a title's texture maps to that cannot
 * be sampled draws nothing and fails no call, which is the hardest kind of
 * picture bug to trace back. Vertex-only formats are checked as vertex
 * input, and depth formats as depth attachments. RECOMP_VK_FORMATS=1 lists
 * every entry. */
static int env_on(const char *name);

static void audit_formats(void)
{
    static const RhiFormat vertex_only[] = { RHI_FORMAT_R32G32B32_FLOAT, RHI_FORMAT_R32G32B32A32_SINT };
    char missing[512] = "", no_target[512] = "";
    int all = env_on("RECOMP_VK_FORMATS");
    int f;

    for (f = 1; f < 128; f++) {
        VkFormat vf = vk_format((RhiFormat)f);
        VkFormatProperties p;
        VkFormatFeatureFlags need = VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT;
        int vertex = 0;
        size_t k;
        char item[16];

        if (vf == VK_FORMAT_UNDEFINED)
            continue;
        for (k = 0; k < sizeof vertex_only / sizeof vertex_only[0]; k++)
            vertex |= vertex_only[k] == (RhiFormat)f;
        if (vertex)
            need = VK_FORMAT_FEATURE_VERTEX_BUFFER_BIT;
        else if (is_depth_format(vf))
            need = VK_FORMAT_FEATURE_DEPTH_STENCIL_ATTACHMENT_BIT;
        vkGetPhysicalDeviceFormatProperties(V.pd, vf, &p);
        if (all)
            fprintf(stderr, "[RHI] vulkan: format %d -> VkFormat %d: optimal 0x%X buffer 0x%X\n",
                    f, (int)vf, (unsigned)p.optimalTilingFeatures, (unsigned)p.bufferFeatures);
        snprintf(item, sizeof item, " %d", f);
        if (((vertex ? p.bufferFeatures : p.optimalTilingFeatures) & need) != need) {
            if (strlen(missing) + strlen(item) < sizeof missing)
                strcat(missing, item);
        } else if (!vertex && !is_depth_format(vf) && vf != VK_FORMAT_BC1_RGBA_UNORM_BLOCK &&
                   vf != VK_FORMAT_BC2_UNORM_BLOCK && vf != VK_FORMAT_BC3_UNORM_BLOCK &&
                   vf != VK_FORMAT_BC5_UNORM_BLOCK &&
                   vf != VK_FORMAT_R32_UINT && vf != VK_FORMAT_R16_UINT &&     /* never blended */
                   !(p.optimalTilingFeatures & VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BLEND_BIT)) {
            if (strlen(no_target) + strlen(item) < sizeof no_target)
                strcat(no_target, item);
        }
    }
    if (*missing)
        fprintf(stderr, "[RHI] vulkan: %s cannot use these formats (DXGI numbers) at all:%s\n",
                V.props.deviceName, missing);
    if (*no_target)
        fprintf(stderr, "[RHI] vulkan: %s cannot render and blend into (DXGI numbers):%s\n",
                V.props.deviceName, no_target);
}

/* ---- deferred destruction ---------------------------------------------------------- */

/* A handle the GPU may still be reading goes here with the serial of the
 * next submission; it is destroyed once that submission has finished. */
static void fb_forget(VkImageView v);

static void trash(int kind, uint64_t h, VmaAllocation a)
{
    Trash *t;
    if (!h)
        return;
    if (kind == T_VIEW)
        fb_forget((VkImageView)h);      /* Vulkan 1.1: the framebuffers made with it */
    if (V.ntrash == V.trash_cap) {
        uint32_t cap = V.trash_cap ? V.trash_cap * 2 : 256;
        Trash *n = realloc(V.trash, cap * sizeof *n);
        if (!n)
            return;
        V.trash = n;
        V.trash_cap = cap;
    }
    t = &V.trash[V.ntrash++];
    t->kind = kind;
    t->serial = V.submitted + 1;
    t->h = h;
    t->a = a;
}

static void destroy_now(const Trash *t)
{
    switch (t->kind) {
    case T_BUFFER:  vmaDestroyBuffer(V.vma, (VkBuffer)t->h, t->a); break;
    case T_IMAGE:   vmaDestroyImage(V.vma, (VkImage)t->h, t->a); break;
    case T_VIEW:    vkDestroyImageView(V.dev, (VkImageView)t->h, NULL); break;
    case T_SAMPLER: vkDestroySampler(V.dev, (VkSampler)t->h, NULL); break;
    case T_MODULE:  vkDestroyShaderModule(V.dev, (VkShaderModule)t->h, NULL); break;
    case T_FRAMEBUFFER: vkDestroyFramebuffer(V.dev, (VkFramebuffer)t->h, NULL); break;
    }
}

static void update_completed(void)
{
    uint64_t v = 0;
    if (V.timeline && vkGetSemaphoreCounterValue(V.dev, V.timeline, &v) == VK_SUCCESS)
        V.completed = v;
}

static void trash_collect(void)
{
    uint32_t i, k = 0;
    update_completed();
    for (i = 0; i < V.ntrash; i++) {
        if (V.trash[i].serial <= V.completed)
            destroy_now(&V.trash[i]);
        else
            V.trash[k++] = V.trash[i];
    }
    V.ntrash = k;
}

/* GPU time and the CPU's waits for it, for the pass count's line. */
static struct {
    double   wait_ms[3];                /* at next_frame, begin_recording, flush_wait */
    uint32_t drains, submits;
    double   gpu_ms;
    uint32_t gpu_n;
    double   kind_ms[2];                /* the same by who submitted: a present, rhi_vulkan_flush_frame */
    uint32_t kind_n[2];
} TS;

/* The GPU's time over every submission since the start, ms (the same
 * measure as the line's): what a headset's runtime follows frame by frame
 * to tell whether a frame's work fits its display's rate. 0 where the
 * queue keeps no timestamps. */
static double g_gpu_ms_total;
double rhi_vulkan_gpu_ms_total(void) { return g_gpu_ms_total; }

/* Each title frame's GPU time on a headset, as soon as its submissions
 * have finished: the scene's (at its present, and any before it) plus the
 * copies of rhi_vulkan_flush_frame that end it. Read only when a slot was
 * reused, it came 2-3 title frames late (FRAMES), too late for dynamic
 * resolution to act on. */
static struct {
    double   ms[32];
    uint32_t head, n;
    double   scene;                     /* this title frame's so far */
    unsigned presents;                  /* ... and its presents: one, or it is not one frame's */
} GF;

static void gpu_frame_add(double ms, int copies, int present)
{
    if (!copies) {
        GF.scene += ms;
        GF.presents += present ? 1u : 0u;
        return;
    }
    /* 0: not one title frame's (none presented, or several before one set
     * of copies -- a frame that never reached the headset), not to be used. */
    GF.ms[(GF.head + GF.n) % 32u] = GF.presents == 1 ? GF.scene + ms : 0.0;
    if (GF.n < 32)
        GF.n++;
    else
        GF.head = (GF.head + 1) % 32u;
    GF.scene = 0.0;
    GF.presents = 0;
}

static void harvest_completed(void);
static void wait_serial(uint64_t s);

/* After frames that were no title frame's (the VR menu's): their work is
 * waited for and forgotten. */
void rhi_vulkan_gpu_frames_reset(void)
{
    rhi_thread_sync();
    if (V.dev && V.submitted)
        wait_serial(V.submitted);
    harvest_completed();
    GF.head = GF.n = 0;
    GF.scene = 0.0;
    GF.presents = 0;
}

int rhi_vulkan_gpu_frames(double *ms, int max)
{
    rhi_thread_sync();
    int k = 0;

    harvest_completed();
    while (GF.n && k < max) {
        ms[k++] = GF.ms[GF.head];
        GF.head = (GF.head + 1) % 32u;
        GF.n--;
    }
    return k;
}
static int g_submit_copies;     /* submit: made by rhi_vulkan_flush_frame (a headset's copies), not a present */
static int g_submit_present;    /* submit: made by a present */

static double stats_now_ms(void)
{
#if defined(_WIN32)
    static LARGE_INTEGER f;
    LARGE_INTEGER c;
    if (!f.QuadPart)
        QueryPerformanceFrequency(&f);
    QueryPerformanceCounter(&c);
    return (double)c.QuadPart * 1000.0 / (double)f.QuadPart;
#else
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (double)t.tv_sec * 1000.0 + (double)t.tv_nsec * 1e-6;
#endif
}

static void wait_serial_raw(uint64_t s);
static int g_wait_where;                /* 0 next_frame, 1 begin_recording, 2 flush_wait */

static void wait_serial(uint64_t s)
{
    double t0;
    if (!s || s <= V.completed)
        return;
    t0 = stats_now_ms();
    wait_serial_raw(s);
    TS.wait_ms[g_wait_where] += stats_now_ms() - t0;
}

static void wait_serial_raw(uint64_t s)
{
    VkSemaphoreWaitInfo wi = { VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO };
    if (!s || s <= V.completed)
        return;
    wi.semaphoreCount = 1;
    wi.pSemaphores = &V.timeline;
    wi.pValues = &s;
    {
        int h = rhi_wait_begin();
        vkWaitSemaphores(V.dev, &wi, UINT64_MAX);
        rhi_wait_end(h);
    }
    update_completed();
}

/* ---- memory ------------------------------------------------------------------------ */

static int host_buffer(VkDeviceSize size, VkBufferUsageFlags usage, int readback,
                       VkBuffer *b, VmaAllocation *a, uint8_t **p)
{
    VkBufferCreateInfo bi = { VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO };
    VmaAllocationCreateInfo ai;
    VmaAllocationInfo info;

    memset(&ai, 0, sizeof ai);
    bi.size = size ? size : 16;
    bi.usage = usage;
    bi.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    ai.usage = VMA_MEMORY_USAGE_AUTO;
    ai.flags = VMA_ALLOCATION_CREATE_MAPPED_BIT |
               (readback ? VMA_ALLOCATION_CREATE_HOST_ACCESS_RANDOM_BIT
                         : VMA_ALLOCATION_CREATE_HOST_ACCESS_SEQUENTIAL_WRITE_BIT);
    if (vmaCreateBuffer(V.vma, &bi, &ai, b, a, &info) != VK_SUCCESS)
        return 0;
    *p = (uint8_t *)info.pMappedData;
    return 1;
}

#define RING_USAGE (VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT | \
                    VK_BUFFER_USAGE_VERTEX_BUFFER_BIT | VK_BUFFER_USAGE_INDEX_BUFFER_BIT)

static uint8_t *ring_alloc(VkDeviceSize size, VkDeviceSize align, VkBuffer *buf, VkDeviceSize *off)
{
    Ring *r = &V.frames[V.fi].ring;

    if (align < 16)
        align = 16;
    for (;;) {
        if (r->cur < r->n) {
            Chunk *c = &r->c[r->cur];
            VkDeviceSize o = (r->off + align - 1) & ~(align - 1);
            if (o + size <= c->size) {
                *buf = c->b;
                *off = o;
                r->off = o + size;
                return c->p + o;
            }
            r->cur++;
            r->off = 0;
            continue;
        }
        if (r->n == r->cap) {
            uint32_t cap = r->cap ? r->cap * 2 : 4;
            Chunk *n = realloc(r->c, cap * sizeof *n);
            if (!n)
                return NULL;
            r->c = n;
            r->cap = cap;
        }
        {
            Chunk *c = &r->c[r->n];
            c->size = size > RING_CHUNK ? size : RING_CHUNK;
            if (!host_buffer(c->size, RING_USAGE, 0, &c->b, &c->a, &c->p))
                return NULL;
            r->n++;
        }
    }
}

static void ring_flush(Ring *r)
{
    uint32_t i;
    for (i = 0; i < r->n && i <= r->cur; i++)
        vmaFlushAllocation(V.vma, r->c[i].a, 0, VK_WHOLE_SIZE);
}

/* A frame slot's descriptor sets, all freed: the slot's last submission
 * has finished (next_frame waited for it), so nothing in flight holds
 * them. A handle in a key cannot have been reused meanwhile either: what is
 * destroyed while recording goes to the trash, which is emptied only in
 * next_frame, after this. */
/* How many of the draws since the last report bound a vertex buffer, an
 * index buffer and a descriptor set: what each draw still asks of the
 * driver beyond the draw itself. */
static struct { unsigned long draws, vb, ib, sets; } g_bind_stat;

static void ds_reset(DsCache *c)
{
    static uint32_t resets;
    uint32_t i;

    if (c->ready && ++resets % 2000 == 0) {
        fprintf(stderr, "[RHI] vulkan: descriptor sets a frame: %u made, %u reused\n", c->made, c->hits);
        if (g_bind_stat.draws)
            fprintf(stderr, "[RHI] vulkan: of %lu draws, %lu bound a vertex buffer, %lu an index buffer, "
                    "%lu a descriptor set\n", g_bind_stat.draws, g_bind_stat.vb, g_bind_stat.ib,
                    g_bind_stat.sets);
        memset(&g_bind_stat, 0, sizeof g_bind_stat);
    }
    c->made = c->hits = 0;
    for (i = 0; i <= c->cur && i < c->npool; i++)
        vkResetDescriptorPool(V.dev, c->pool[i], 0);
    c->cur = 0;
    c->ne = 0;
    c->nkey = 0;
    for (i = 0; i < DS_BUCKETS; i++)
        c->head[i] = -1;
    c->ready = 1;
}

/* ---- GPU time by pass ------------------------------------------------------------------ */

/* Where a title frame's GPU time goes, by what each pass is for, so the
 * scene's share can be told from the lights' and the pass after them (Ice
 * Station with every bot: 48-55 frames a second, its GPU 15.5-18 ms a
 * title frame at the floor of dynamic resolution). A timestamp goes on the frame's own commands before each scope begins
 * and after it ends, and around each side list played (the HUD), both
 * waiting for everything before them (ALL_COMMANDS): on a tiled GPU a
 * scope is binned and drawn whole between the two, so the difference is
 * the pass, its loads and stores included. What lies between passes
 * (copies, blits, a resolve) is the recording's time less its passes'.
 * Each pass is summed under the tag it was begun under (rhi_pass_tag:
 * the device layer names the scene, the lights, the heat haze ...). A
 * scope inside a side list is not timed on its own; the list is, as one.
 * Every 600 frames, one line beside the passes' (pass_frame);
 * RECOMP_VK_PASS_TIMES=0 writes none of the timestamps. */
static struct {
    int         state;                  /* 0 unread, 1 on, -1 off */
    struct { const char *tag; double ms; uint32_t n; } t[16];
    uint32_t    nt;
    double      outside_ms, copies_ms;  /* between passes; recordings of copies, whole */
    uint32_t    untimed, unread;        /* past PT_MAX; a recording whose passes' times were not ready */
} PT;

static int pass_stats_on(void);

static int pt_on(void)
{
    if (!PT.state) {
        const char *v = getenv("RECOMP_VK_PASS_TIMES");
        PT.state = v && *v && strcmp(v, "0") == 0 ? -1 : 1;
    }
    return PT.state > 0 && V.ts_pool && pass_stats_on();
}

/* A timestamp before a pass on the frame's own commands `cb`: its pair's
 * number plus one, 0 when none was written. */
static uint32_t pt_begin(VkCommandBuffer cb, const char *tag)
{
    Frame *f = &V.frames[V.fi];

    if (!pt_on())
        return 0;
    if (f->pt_n >= PT_MAX) {
        PT.untimed++;
        return 0;
    }
    vkCmdWriteTimestamp2(cb, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, V.ts_pool,
                         V.fi * TS_SLOT + 2u + 2u * f->pt_n);
    f->pt_tag[f->pt_n] = tag ? tag : "untagged";
    return ++f->pt_n;
}

static void pt_end(VkCommandBuffer cb, uint32_t k)
{
    if (k)
        vkCmdWriteTimestamp2(cb, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, V.ts_pool,
                             V.fi * TS_SLOT + 2u + 2u * (k - 1u) + 1u);
}

static void pt_add(const char *tag, double ms)
{
    uint32_t i;

    for (i = 0; i < PT.nt; i++)
        if (PT.t[i].tag == tag || !strcmp(PT.t[i].tag, tag))
            break;
    if (i == PT.nt) {
        if (PT.nt == sizeof PT.t / sizeof PT.t[0])
            i = PT.nt - 1;              /* the last takes what does not fit */
        else
            PT.t[PT.nt++].tag = tag;
    }
    PT.t[i].ms += ms;
    PT.t[i].n++;
}

/* A finished recording's passes (harvest_completed), `ms` its whole time.
 * A recording of a headset's copies (rhi_vulkan_flush_frame) is counted
 * whole as such. */
static void pt_harvest(Frame *f, uint32_t slot, double ms)
{
    uint64_t t[2u * PT_MAX];
    double sum = 0.0;
    uint32_t k;

    if (!pt_on())
        return;
    if (f->ts_copies) {
        PT.copies_ms += ms;
        return;
    }
    if (!f->pt_n) {
        PT.outside_ms += ms;
        return;
    }
    if (vkGetQueryPoolResults(V.dev, V.ts_pool, slot * TS_SLOT + 2u, 2u * f->pt_n,
                              sizeof(uint64_t) * 2u * f->pt_n, t, sizeof t[0],
                              VK_QUERY_RESULT_64_BIT) != VK_SUCCESS) {
        PT.unread++;
        return;
    }
    for (k = 0; k < f->pt_n; k++) {
        double p = t[2 * k + 1] >= t[2 * k] ? (double)(t[2 * k + 1] - t[2 * k]) * V.ts_period * 1e-6 : 0.0;
        pt_add(f->pt_tag[k], p);
        sum += p;
    }
    if (ms > sum)
        PT.outside_ms += ms - sum;
}

/* The line, per title frame (`n` of them), and the totals cleared. */
static void pt_report(double n)
{
    char line[1024];
    size_t o = 0;
    uint32_t i;
    double all = PT.outside_ms + PT.copies_ms;

    if (PT.state <= 0 || n <= 0.0)
        return;
    for (i = 0; i < PT.nt; i++)
        all += PT.t[i].ms;
    for (i = 0; i < PT.nt && o + 96 < sizeof line; i++)
        o += (size_t)snprintf(line + o, sizeof line - o, "%s%s %.2f ms (%.1f passes)", i ? ", " : "",
                              PT.t[i].tag, PT.t[i].ms / n, PT.t[i].n / n);
    if (all > 0.0)
        fprintf(stderr, "[RHI] vulkan GPU time by pass, a title frame: %s%sbetween passes %.2f ms, "
                "the copies onto the headset's images %.2f ms; %.2f ms in all; %.1f passes past the "
                "%u timed in a recording and %.1f recordings unread, counted between passes\n",
                o ? line : "", o ? "; " : "", PT.outside_ms / n, PT.copies_ms / n, all / n,
                PT.untimed / n, (unsigned)PT_MAX, PT.unread / n);
    memset(&PT.t, 0, sizeof PT.t);
    PT.nt = 0;
    PT.outside_ms = PT.copies_ms = 0.0;
    PT.untimed = PT.unread = 0;
}

static void v_pass_tag(const char *tag)
{
    V.tag = tag;
}

/* ---- command recording and submission ------------------------------------------------ */

/* Every slot whose submission has finished and whose GPU time is not read
 * yet, oldest first: into the totals, the line's figures and the title
 * frames' (gpu_frame_add). Once each (ts_pending). */
static void harvest_completed(void)
{
    for (;;) {
        Frame *f = NULL;
        uint32_t i, slot = 0;
        uint64_t t[2];

        if (!V.ts_pool)
            return;
        update_completed();
        for (i = 0; i < FRAMES; i++)
            if (V.frames[i].ts_pending && V.frames[i].last_serial <= V.completed &&
                (!f || V.frames[i].last_serial < f->last_serial)) {
                f = &V.frames[i];
                slot = i;
            }
        if (!f)
            return;
        if (vkGetQueryPoolResults(V.dev, V.ts_pool, slot * TS_SLOT, 2, sizeof t, t, sizeof t[0],
                                  VK_QUERY_RESULT_64_BIT) == VK_SUCCESS && t[1] >= t[0]) {
            double ms = (double)(t[1] - t[0]) * V.ts_period * 1e-6;
            pt_harvest(f, slot, ms);
            TS.gpu_ms += ms;
            TS.gpu_n++;
            TS.kind_ms[f->ts_copies ? 1 : 0] += ms;
            TS.kind_n[f->ts_copies ? 1 : 0]++;
            g_gpu_ms_total += ms;
            gpu_frame_add(ms, f->ts_copies, f->ts_present);
        }
        f->ts_pending = 0;
    }
}

static void begin_recording(void)
{
    Frame *f = &V.frames[V.fi];
    VkCommandBufferBeginInfo bi = { VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO };

    g_wait_where = 1;
    wait_serial(f->last_serial);
    g_wait_where = 0;
    /* This slot's last submission has finished (waited for above), and so
     * has every one before it. */
    harvest_completed();
    vkResetCommandPool(V.dev, f->pool, 0);
    f->nside = 0;                       /* the side lists went with the pool */
    f->side_begun = 0;
    f->npart = f->ndone = 0;
    f->cmd = f->part[0];
    bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    vkBeginCommandBuffer(f->cmd, &bi);
    if (V.ts_pool) {
        vkCmdResetQueryPool(f->cmd, V.ts_pool, V.fi * TS_SLOT, TS_SLOT);
        vkCmdWriteTimestamp2(f->cmd, VK_PIPELINE_STAGE_2_NONE, V.ts_pool, V.fi * TS_SLOT);
    }
    f->pt_n = 0;
    V.scope_pt = 0;
    V.recording = 1;
    V.rendering = 0;
    V.cur_pipe = VK_NULL_HANDLE;
    V.cur_set = VK_NULL_HANDLE;         /* ... nor descriptor set */
    V.dyn.valid = 0;                    /* a new command buffer holds no dynamic state */
    memset(V.cmd_vb, 0, sizeof V.cmd_vb);   /* ... nor vertex or index buffer */
    V.cmd_ib = VK_NULL_HANDLE;
}

/* The side list (rhi_side, "the side list" below): while it is on, every
 * command goes to it. */
static int g_side_on;
static VkCommandBuffer side_cmd(void);
static void side_play(void);
static void side_leave(void);

static VkCommandBuffer cmd(void)
{
    if (g_side_on)
        return side_cmd();
    if (!V.recording)
        begin_recording();
    return V.frames[V.fi].cmd;
}

/* Ends the recording and submits it. The swap chain image's acquire is
 * waited on by the first submission after it; `signal` is the semaphore a
 * present waits on. */
static void submit(VkSemaphore signal)
{
    Frame *f = &V.frames[V.fi];
    VkSemaphoreSubmitInfo waits[1], signals[2];
    VkCommandBufferSubmitInfo cbi[5];
    VkSubmitInfo2 si = { VK_STRUCTURE_TYPE_SUBMIT_INFO_2 };
    uint32_t i, ncb = 0;

    if (!V.recording)
        begin_recording();
    if (g_side_on) {
        /* Inside the side list: not something it is for (rhi.h). What is
         * left of it goes to the frame's own. */
        static int said;
        if (!said++)
            fprintf(stderr, "[RHI] vulkan: a submit inside the side list; the rest of it is "
                    "recorded in the frame's own commands\n");
        side_leave();
    }
    side_play();
    end_rendering();
    if (V.ts_pool) {
        vkCmdWriteTimestamp2(f->cmd, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, V.ts_pool, V.fi * TS_SLOT + 1u);
        f->ts_pending = 1;
        f->ts_copies = g_submit_copies;
        f->ts_present = g_submit_present;
    }
    TS.submits++;
    vkEndCommandBuffer(f->cmd);
    ring_flush(&f->ring);

    memset(waits, 0, sizeof waits);
    memset(signals, 0, sizeof signals);
    memset(cbi, 0, sizeof cbi);
    for (i = 0; i < f->ndone; i++)
        cbi[ncb++].commandBuffer = f->done[i];
    cbi[ncb++].commandBuffer = f->cmd;
    for (i = 0; i < ncb; i++)
        cbi[i].sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO;
    si.commandBufferInfoCount = ncb;
    si.pCommandBufferInfos = cbi;
    if (SC.wait_pending) {
        waits[0].sType = VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO;
        waits[0].semaphore = f->acquire;
        waits[0].stageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
        si.waitSemaphoreInfoCount = 1;
        si.pWaitSemaphoreInfos = waits;
        SC.wait_pending = 0;
    }
    signals[0].sType = VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO;
    signals[0].semaphore = V.timeline;
    signals[0].value = ++V.submitted;
    signals[0].stageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
    si.signalSemaphoreInfoCount = 1;
    if (signal) {
        signals[1].sType = VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO;
        signals[1].semaphore = signal;
        signals[1].stageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
        si.signalSemaphoreInfoCount = 2;
    }
    si.pSignalSemaphoreInfos = signals;
    if (vkQueueSubmit2(V.queue, 1, &si, VK_NULL_HANDLE) != VK_SUCCESS)
        fprintf(stderr, "[RHI] vulkan: vkQueueSubmit2 failed\n");
    f->last_serial = V.submitted;
    V.recording = 0;
}

/* Everything recorded so far, finished: what a synchronous readback needs. */
static void flush_wait(void)
{
    if (V.recording)
        submit(VK_NULL_HANDLE);
    TS.drains++;
    g_wait_where = 2;
    wait_serial(V.submitted);
    g_wait_where = 0;
    trash_collect();
    /* What the trash held is gone, so its handles may come back as new
     * objects: the slot's descriptor sets, keyed by handles, go too (the
     * GPU has finished all of them). */
    ds_reset(&V.frames[V.fi].ds);
}

static void full_barrier(VkCommandBuffer cb)
{
    VkMemoryBarrier2 mb = { VK_STRUCTURE_TYPE_MEMORY_BARRIER_2 };
    VkDependencyInfo d = { VK_STRUCTURE_TYPE_DEPENDENCY_INFO };

    mb.srcStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
    mb.srcAccessMask = VK_ACCESS_2_MEMORY_WRITE_BIT;
    mb.dstStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT | VK_PIPELINE_STAGE_2_HOST_BIT;
    mb.dstAccessMask = VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT |
                       VK_ACCESS_2_HOST_READ_BIT;
    d.memoryBarrierCount = 1;
    d.pMemoryBarriers = &mb;
    vkCmdPipelineBarrier2(cb, &d);
}

static void layout_barrier(VkCommandBuffer cb, VkImage img, VkImageAspectFlags aspect,
                           VkImageLayout from, VkImageLayout to)
{
    VkImageMemoryBarrier2 b = { VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2 };
    VkDependencyInfo d = { VK_STRUCTURE_TYPE_DEPENDENCY_INFO };

    b.srcStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
    b.srcAccessMask = VK_ACCESS_2_MEMORY_WRITE_BIT;
    b.dstStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
    b.dstAccessMask = VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT;
    b.oldLayout = from;
    b.newLayout = to;
    b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b.image = img;
    b.subresourceRange.aspectMask = aspect;
    b.subresourceRange.levelCount = VK_REMAINING_MIP_LEVELS;
    b.subresourceRange.layerCount = VK_REMAINING_ARRAY_LAYERS;
    d.imageMemoryBarrierCount = 1;
    d.pImageMemoryBarriers = &b;
    vkCmdPipelineBarrier2(cb, &d);
}

/* ---- the swap chain (section 4.10) ------------------------------------------------------ */

static const char *mode_name(VkPresentModeKHR m)
{
    switch (m) {
    case VK_PRESENT_MODE_IMMEDIATE_KHR:    return "IMMEDIATE";
    case VK_PRESENT_MODE_MAILBOX_KHR:      return "MAILBOX";
    case VK_PRESENT_MODE_FIFO_KHR:         return "FIFO";
    case VK_PRESENT_MODE_FIFO_RELAXED_KHR: return "FIFO_RELAXED";
    default:                               return "other";
    }
}

/* Interval 0 must not block: a title paces its loader on frames presented,
 * and a vsync wait here once throttled Burnout 2 from 136 frames a second
 * to 27. So MAILBOX, then IMMEDIATE, then FIFO_RELAXED, and FIFO only when
 * there is nothing else -- said, because it is that regression again. */
static VkPresentModeKHR choose_mode(uint32_t interval)
{
    static const VkPresentModeKHR order[] = {
        VK_PRESENT_MODE_MAILBOX_KHR, VK_PRESENT_MODE_IMMEDIATE_KHR,
        VK_PRESENT_MODE_FIFO_RELAXED_KHR, VK_PRESENT_MODE_FIFO_KHR
    };
    /* For a variable-refresh display (rhi_swapchain_set_vrr): IMMEDIATE
     * hands each frame to the display as it is made, which is what lets the
     * display refresh when a frame arrives -- a 60 fps title shown at an
     * even 60 on a 144 Hz screen rather than for two refreshes, then three.
     * MAILBOX holds the frame for the display's next fixed refresh, which is
     * the judder variable refresh exists to remove, so it comes after.
     * Still none that blocks, for the reason above. */
    static const VkPresentModeKHR order_vrr[] = {
        VK_PRESENT_MODE_IMMEDIATE_KHR, VK_PRESENT_MODE_FIFO_RELAXED_KHR,
        VK_PRESENT_MODE_MAILBOX_KHR, VK_PRESENT_MODE_FIFO_KHR
    };
    const VkPresentModeKHR *pick = SC.vrr ? order_vrr : order;
    VkPresentModeKHR modes[16];
    uint32_t n = 16, i, k;

    if (interval)
        return VK_PRESENT_MODE_FIFO_KHR;
    vkGetPhysicalDeviceSurfacePresentModesKHR(V.pd, V.surface, &n, modes);
    /* RECOMP_VK_PRESENT=immediate|mailbox|fifo_relaxed|fifo puts that mode
     * first. On Windows a windowed MAILBOX swap chain is paced by the
     * compositor at the display's refresh rate, so measuring what a frame
     * costs, rather than what the screen shows, wants IMMEDIATE. */
    {
        const char *want = getenv("RECOMP_VK_PRESENT");
        VkPresentModeKHR m = VK_PRESENT_MODE_MAX_ENUM_KHR;
        if (want && !strcmp(want, "immediate"))    m = VK_PRESENT_MODE_IMMEDIATE_KHR;
        if (want && !strcmp(want, "mailbox"))      m = VK_PRESENT_MODE_MAILBOX_KHR;
        if (want && !strcmp(want, "fifo_relaxed")) m = VK_PRESENT_MODE_FIFO_RELAXED_KHR;
        if (want && !strcmp(want, "fifo"))         m = VK_PRESENT_MODE_FIFO_KHR;
        for (i = 0; i < n; i++)
            if (modes[i] == m)
                return m;
    }
    for (k = 0; k < sizeof order / sizeof order[0]; k++)
        for (i = 0; i < n; i++)
            if (modes[i] == pick[k])
                return pick[k];
    return VK_PRESENT_MODE_FIFO_KHR;
}

static void v_swapchain_set_vrr(int on)
{
    on = on ? 1 : 0;
    if (on == SC.vrr)
        return;
    SC.vrr = on;
    if (!V.dev)
        return;
    SC.mode = choose_mode(SC.interval);
    SC.stale = 1;                       /* the next acquire recreates it */
    fprintf(stderr, "[RHI] vulkan: variable refresh %s, present mode %s\n",
            on ? "on" : "off", mode_name(SC.mode));
    fflush(stderr);
}

static void destroy_swapchain_views(void)
{
    uint32_t i;
    for (i = 0; i < SC.count; i++) {
        fb_forget(SC.views[i]);
        if (SC.views[i]) vkDestroyImageView(V.dev, SC.views[i], NULL);
        if (SC.done[i]) vkDestroySemaphore(V.dev, SC.done[i], NULL);
        SC.views[i] = VK_NULL_HANDLE;
        SC.done[i] = VK_NULL_HANDLE;
    }
    SC.count = 0;
}

static int create_swapchain(uint32_t w, uint32_t h)
{
    VkSurfaceCapabilitiesKHR caps;
    VkSwapchainCreateInfoKHR ci = { VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR };
    VkSemaphoreCreateInfo sci = { VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO };
    VkSwapchainKHR old = SC.sc;
    VkExtent2D ext;
    uint32_t i;

    VKCHECK(vkGetPhysicalDeviceSurfaceCapabilitiesKHR(V.pd, V.surface, &caps), "surface capabilities");
    ext = caps.currentExtent;
    if (ext.width == 0xFFFFFFFFu) {
        ext.width = w;
        ext.height = h;
    }
    if (!ext.width || !ext.height)
        return -1;                      /* minimised: nothing to draw into */
    ci.surface = V.surface;
    ci.minImageCount = caps.minImageCount + 1;
    if (caps.maxImageCount && ci.minImageCount > caps.maxImageCount)
        ci.minImageCount = caps.maxImageCount;
    ci.imageFormat = SC.format;
    ci.imageColorSpace = VK_COLOR_SPACE_SRGB_NONLINEAR_KHR;
    ci.imageExtent = ext;
    ci.imageArrayLayers = 1;
    /* TRANSFER as well: clears, and the readback behind replay --present. */
    ci.imageUsage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT |
                    ((VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT) &
                     caps.supportedUsageFlags);
    ci.imageSharingMode = VK_SHARING_MODE_EXCLUSIVE;
    ci.preTransform = caps.currentTransform;
    /* A handheld whose panel is portrait underneath (the AYANEO Pocket Fit,
     * most phones) reports a 90 or 270 degree transform, and with it the
     * frame would have to be drawn rotated to match. Nothing here draws
     * rotated, so ask for no transform: the system rotates the finished
     * frame. Adreno's extent is already the window's (landscape) one. */
    if ((caps.currentTransform & (VK_SURFACE_TRANSFORM_ROTATE_90_BIT_KHR |
                                  VK_SURFACE_TRANSFORM_ROTATE_270_BIT_KHR)) &&
        (caps.supportedTransforms & VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR))
        ci.preTransform = VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR;
    SC.unrotated = ci.preTransform != caps.currentTransform;
    ci.compositeAlpha = VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR;
    ci.presentMode = SC.mode;
    ci.clipped = VK_TRUE;
    ci.oldSwapchain = old;
    fprintf(stderr, "[RHI] vulkan: swap chain %ux%u (asked %ux%u; surface %ux%u, transform 0x%x -> 0x%x)\n",
            ext.width, ext.height, w, h, caps.currentExtent.width, caps.currentExtent.height,
            (unsigned)caps.currentTransform, (unsigned)ci.preTransform);
    VKCHECK(vkCreateSwapchainKHR(V.dev, &ci, NULL, &SC.sc), "vkCreateSwapchainKHR");
    destroy_swapchain_views();
    if (old)
        vkDestroySwapchainKHR(V.dev, old, NULL);
    SC.extent = ext;
    SC.count = MAX_SC_IMAGES;
    VKCHECK(vkGetSwapchainImagesKHR(V.dev, SC.sc, &SC.count, SC.images), "swap chain images");
    for (i = 0; i < SC.count; i++) {
        VkImageViewCreateInfo vci = { VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO };
        vci.image = SC.images[i];
        vci.viewType = VK_IMAGE_VIEW_TYPE_2D;
        vci.format = SC.format;
        vci.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
        vci.subresourceRange.levelCount = 1;
        vci.subresourceRange.layerCount = 1;
        VKCHECK(vkCreateImageView(V.dev, &vci, NULL, &SC.views[i]), "swap chain view");
        VKCHECK(vkCreateSemaphore(V.dev, &sci, NULL, &SC.done[i]), "semaphore");
        SC.layouts[i] = VK_IMAGE_LAYOUT_UNDEFINED;
    }
    SC.proxy_image.desc.width = SC.proxy_view.width = ext.width;
    SC.proxy_image.desc.height = SC.proxy_view.height = ext.height;
    SC.stale = 0;
    return 0;
}

static int recreate_swapchain(void)
{
    if (SC.acquired) {
        /* An acquired image may be dropped unpresented once the queue has
         * finished with it. */
        flush_wait();
        SC.acquired = 0;
    }
    {
        int h = rhi_wait_begin();
        vkDeviceWaitIdle(V.dev);
        rhi_wait_end(h);
    }
    update_completed();
    return create_swapchain(SC.extent.width, SC.extent.height);
}

static int acquire(void)
{
    VkResult r;
    int tries;

    if (SC.acquired)
        return 1;
    if (!SC.sc)
        return 0;
    for (tries = 0; tries < 2; tries++) {
        if (SC.stale && recreate_swapchain() != 0)
            return 0;
        /* The frame's acquire semaphore is free: its last wait was in a
         * submission begin_recording has already waited for. */
        cmd();
        {
            /* Can sleep until the window system hands an image back: on
             * macOS, at the display's rate even in IMMEDIATE mode. */
            int h = rhi_wait_begin();
            r = vkAcquireNextImageKHR(V.dev, SC.sc, UINT64_MAX, V.frames[V.fi].acquire,
                                      VK_NULL_HANDLE, &SC.index);
            rhi_wait_end(h);
        }
        if (r == VK_ERROR_OUT_OF_DATE_KHR) {
            SC.stale = 1;
            continue;
        }
        if (r != VK_SUCCESS && r != VK_SUBOPTIMAL_KHR)
            return 0;
        if (r == VK_SUBOPTIMAL_KHR && !SC.unrotated)
            SC.stale = 1;               /* after this frame is presented */
        SC.acquired = 1;
        SC.wait_pending = 1;
        /* DXGI's DISCARD swap effect: the old contents are not kept. */
        layout_barrier(cmd(), SC.images[SC.index], VK_IMAGE_ASPECT_COLOR_BIT,
                       VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL);
        SC.layouts[SC.index] = VK_IMAGE_LAYOUT_GENERAL;
        return 1;
    }
    return 0;
}

/* The Vulkan objects behind a handle that may stand for the swap chain. */
static VkImage image_handle(const RhiImage *img)
{
    if (img->swapchain)
        return acquire() ? SC.images[SC.index] : VK_NULL_HANDLE;
    return img->image;
}

static VkImageView view_handle(const RhiView *v)
{
    if (v->swapchain)
        return acquire() ? SC.views[SC.index] : VK_NULL_HANDLE;
    return v->view;
}

static VkFormat image_format(const RhiImage *img)
{
    return img->swapchain ? SC.format : img->format;
}

/* ---- Vulkan 1.1: render passes and framebuffers ----------------------------------------------
 *
 * The Quest 2's and the Quest Pro's drivers are Vulkan 1.1 (1.1.295, driver
 * 512.819) with extensions for all this renderer takes from later versions
 * but dynamic rendering. There a scope is a render pass (VK_KHR_create_
 * renderpass2) and a framebuffer, both made on first use and kept. The
 * scope itself is decided in begin_rendering as ever: these only say it
 * another way, so the two ways draw the same.
 *
 * A pipeline is made with the pass that loads and stores everything; it may
 * be used in any pass that differs from it only in how it loads and stores
 * (render pass compatibility), which is what RpKey's last fields are. */
typedef struct {
    VkFormat color, depth;              /* VK_FORMAT_UNDEFINED: none */
    uint32_t samples, view_mask, fdm;
    uint32_t clear_c, clear_d, clear_s; /* cleared as the pass begins; loaded otherwise */
    uint32_t keep_d;                    /* the depth and stencil not stored */
} RpKey;

static struct { RpKey k; VkRenderPass rp; } g_rp[128];
static uint32_t g_nrp;

typedef struct {
    VkImageView   c, d, m;              /* colour, depth, density map */
    VkRenderPass  rp;                   /* the pass it was made with: the compatible one */
    uint32_t      w, h;
    VkFramebuffer fb;
} FbEntry;

static FbEntry *g_fb;
static uint32_t g_nfb, g_fb_cap;

static VkRenderPass rp_make(const RpKey *k)
{
    VkAttachmentDescription2 a[3];
    VkAttachmentReference2 rc = { VK_STRUCTURE_TYPE_ATTACHMENT_REFERENCE_2 };
    VkAttachmentReference2 rd = { VK_STRUCTURE_TYPE_ATTACHMENT_REFERENCE_2 };
    VkSubpassDescription2 sp = { VK_STRUCTURE_TYPE_SUBPASS_DESCRIPTION_2 };
    VkRenderPassCreateInfo2 ci = { VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO_2 };
    VkRenderPassFragmentDensityMapCreateInfoEXT fi = {
        VK_STRUCTURE_TYPE_RENDER_PASS_FRAGMENT_DENSITY_MAP_CREATE_INFO_EXT };
    VkRenderPass rp = VK_NULL_HANDLE;
    uint32_t n = 0;
    VkResult r;

    memset(a, 0, sizeof a);
    if (k->color) {
        a[n].sType = VK_STRUCTURE_TYPE_ATTACHMENT_DESCRIPTION_2;
        a[n].format = k->color;
        a[n].samples = (VkSampleCountFlagBits)k->samples;
        a[n].loadOp = k->clear_c ? VK_ATTACHMENT_LOAD_OP_CLEAR : VK_ATTACHMENT_LOAD_OP_LOAD;
        a[n].storeOp = VK_ATTACHMENT_STORE_OP_STORE;
        a[n].stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
        a[n].stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
        a[n].initialLayout = a[n].finalLayout = VK_IMAGE_LAYOUT_GENERAL;
        rc.attachment = n++;
        rc.layout = VK_IMAGE_LAYOUT_GENERAL;
        rc.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
        sp.colorAttachmentCount = 1;
        sp.pColorAttachments = &rc;
    }
    if (k->depth) {
        VkAttachmentStoreOp store = k->keep_d ? VK_ATTACHMENT_STORE_OP_NONE : VK_ATTACHMENT_STORE_OP_STORE;
        int st = has_stencil(k->depth);
        a[n].sType = VK_STRUCTURE_TYPE_ATTACHMENT_DESCRIPTION_2;
        a[n].format = k->depth;
        a[n].samples = (VkSampleCountFlagBits)k->samples;
        a[n].loadOp = k->clear_d ? VK_ATTACHMENT_LOAD_OP_CLEAR : VK_ATTACHMENT_LOAD_OP_LOAD;
        a[n].storeOp = store;
        a[n].stencilLoadOp = !st ? VK_ATTACHMENT_LOAD_OP_DONT_CARE
                           : k->clear_s ? VK_ATTACHMENT_LOAD_OP_CLEAR : VK_ATTACHMENT_LOAD_OP_LOAD;
        a[n].stencilStoreOp = st ? store : VK_ATTACHMENT_STORE_OP_DONT_CARE;
        a[n].initialLayout = a[n].finalLayout = VK_IMAGE_LAYOUT_GENERAL;
        rd.attachment = n++;
        rd.layout = VK_IMAGE_LAYOUT_GENERAL;
        rd.aspectMask = aspect_of(k->depth);
        sp.pDepthStencilAttachment = &rd;
    }
    if (k->fdm) {
        a[n].sType = VK_STRUCTURE_TYPE_ATTACHMENT_DESCRIPTION_2;
        a[n].format = VK_FORMAT_R8G8_UNORM;
        a[n].samples = VK_SAMPLE_COUNT_1_BIT;
        a[n].loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
        a[n].storeOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
        a[n].stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
        a[n].stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
        a[n].initialLayout = a[n].finalLayout = VK_IMAGE_LAYOUT_FRAGMENT_DENSITY_MAP_OPTIMAL_EXT;
        fi.fragmentDensityMapAttachment.attachment = n++;
        fi.fragmentDensityMapAttachment.layout = VK_IMAGE_LAYOUT_FRAGMENT_DENSITY_MAP_OPTIMAL_EXT;
        ci.pNext = &fi;
    }
    sp.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
    sp.viewMask = k->view_mask;
    ci.attachmentCount = n;
    ci.pAttachments = a;
    ci.subpassCount = 1;
    ci.pSubpasses = &sp;
    r = vkCreateRenderPass2(V.dev, &ci, NULL, &rp);
    if (r != VK_SUCCESS) {
        static int said;
        if (said++ < 10)
            fprintf(stderr, "[RHI] vulkan: a render pass could not be made (%d): colour %d, depth %d, "
                    "%u samples, views 0x%X, foveation %u\n", (int)r, (int)k->color, (int)k->depth,
                    k->samples, k->view_mask, k->fdm);
        return VK_NULL_HANDLE;
    }
    return rp;
}

static VkRenderPass rp_get(const RpKey *k)
{
    static uint32_t last;
    uint32_t i;

    if (last < g_nrp && !memcmp(&g_rp[last].k, k, sizeof *k))
        return g_rp[last].rp;
    for (i = 0; i < g_nrp; i++)
        if (!memcmp(&g_rp[i].k, k, sizeof *k)) {
            last = i;
            return g_rp[i].rp;
        }
    if (g_nrp == sizeof g_rp / sizeof g_rp[0]) {
        static int said;
        if (!said++)
            fprintf(stderr, "[RHI] vulkan: more kinds of render pass than there is room for; "
                    "their draws are skipped\n");
        return VK_NULL_HANDLE;
    }
    g_rp[g_nrp].k = *k;
    if ((g_rp[g_nrp].rp = rp_make(k)) == VK_NULL_HANDLE)
        return VK_NULL_HANDLE;
    last = g_nrp++;
    return g_rp[last].rp;
}

/* The pass a pipeline or framebuffer is made with: everything loaded and
 * stored, compatible with every other way of beginning and ending it. */
static VkRenderPass rp_plain(VkFormat color, VkFormat depth, uint32_t samples, uint32_t view_mask,
                             uint32_t fdm)
{
    RpKey k;
    memset(&k, 0, sizeof k);
    k.color = color;
    k.depth = depth;
    k.samples = samples ? samples : 1;
    k.view_mask = view_mask;
    k.fdm = fdm ? 1 : 0;
    return rp_get(&k);
}

/* A view is going: the framebuffers made with it go after the last
 * submission that can have used them. */
static void fb_forget(VkImageView v)
{
    uint32_t i = 0;

    if (v == VK_NULL_HANDLE)
        return;
    while (i < g_nfb) {
        if (g_fb[i].c == v || g_fb[i].d == v || g_fb[i].m == v) {
            VkFramebuffer fb = g_fb[i].fb;
            g_fb[i] = g_fb[--g_nfb];
            trash(T_FRAMEBUFFER, (uint64_t)fb, NULL);
        } else {
            i++;
        }
    }
}

static VkFramebuffer fb_get(VkRenderPass rp, VkImageView c, VkImageView d, VkImageView m,
                            uint32_t w, uint32_t h)
{
    static uint32_t last;
    VkFramebufferCreateInfo ci = { VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO };
    VkImageView at[3];
    FbEntry *e;
    uint32_t i, n = 0;

#define FB_IS(e_) ((e_)->c == c && (e_)->d == d && (e_)->m == m && (e_)->rp == rp && \
                   (e_)->w == w && (e_)->h == h)
    if (last < g_nfb && FB_IS(&g_fb[last]))
        return g_fb[last].fb;
    for (i = 0; i < g_nfb; i++)
        if (FB_IS(&g_fb[i])) {
            last = i;
            return g_fb[i].fb;
        }
#undef FB_IS
    if (g_nfb == g_fb_cap) {
        uint32_t cap = g_fb_cap ? g_fb_cap * 2 : 64;
        FbEntry *p = realloc(g_fb, cap * sizeof *p);
        if (!p)
            return VK_NULL_HANDLE;
        g_fb = p;
        g_fb_cap = cap;
    }
    if (c) at[n++] = c;
    if (d) at[n++] = d;
    if (m) at[n++] = m;
    ci.renderPass = rp;
    ci.attachmentCount = n;
    ci.pAttachments = at;
    ci.width = w;
    ci.height = h;
    ci.layers = 1;                      /* with multiview, the view mask says which */
    e = &g_fb[g_nfb];
    e->c = c;
    e->d = d;
    e->m = m;
    e->rp = rp;
    e->w = w;
    e->h = h;
    if (vkCreateFramebuffer(V.dev, &ci, NULL, &e->fb) != VK_SUCCESS) {
        static int said;
        if (said++ < 10)
            fprintf(stderr, "[RHI] vulkan: a %ux%u framebuffer could not be made\n", w, h);
        return VK_NULL_HANDLE;
    }
    last = g_nfb++;
    return e->fb;
}

static void rp_destroy_all(void)
{
    uint32_t i;
    for (i = 0; i < g_nfb; i++)
        vkDestroyFramebuffer(V.dev, g_fb[i].fb, NULL);
    for (i = 0; i < g_nrp; i++)
        vkDestroyRenderPass(V.dev, g_rp[i].rp, NULL);
    free(g_fb);
    g_fb = NULL;
    g_nfb = g_fb_cap = g_nrp = 0;
    memset(g_rp, 0, sizeof g_rp);
}

/* The format a view is drawn in: its own (an sRGB image of a headset's is
 * drawn through a UNORM view), or its image's. */
static VkFormat target_format(const RhiView *v)
{
    return v->format ? v->format : image_format(v->image);
}

/* begin_rendering's scope as a render pass. The framebuffer is as large as
 * the attachments, whatever part is drawn, so dynamic resolution makes no
 * new ones. */
static int rp_begin(const RhiView *c, const RhiView *d, VkImageView cv, VkImageView dv,
                    const VkRenderingInfo *ri, VkImageAspectFlags clear_d)
{
    VkRenderPassBeginInfo bi = { VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO };
    VkSubpassBeginInfo sb = { VK_STRUCTURE_TYPE_SUBPASS_BEGIN_INFO };
    VkClearValue cl[3];
    VkImageView map = V.scope_fdm ? V.fdm.view : VK_NULL_HANDLE;
    VkRenderPass plain;
    RpKey k;
    uint32_t n = 0, w, h;

    memset(&k, 0, sizeof k);
    memset(cl, 0, sizeof cl);
    k.samples = c ? c->image->desc.samples : d->image->desc.samples;
    if (!k.samples)
        k.samples = 1;
    k.view_mask = ri->viewMask;
    k.fdm = V.scope_fdm ? 1 : 0;
    if (c) {
        k.color = target_format(c);
        k.clear_c = ri->pColorAttachments[0].loadOp == VK_ATTACHMENT_LOAD_OP_CLEAR;
        cl[n++] = ri->pColorAttachments[0].clearValue;
    }
    if (d) {
        k.depth = d->image->format;
        k.clear_d = (clear_d & VK_IMAGE_ASPECT_DEPTH_BIT) != 0;
        k.clear_s = has_stencil(k.depth) && (clear_d & VK_IMAGE_ASPECT_STENCIL_BIT) != 0;
        k.keep_d = V.scope_keep_d ? 1 : 0;
        cl[n++] = ri->pDepthAttachment->clearValue;
    }
    if (map)
        n++;
    w = c ? c->width : d->width;
    h = c ? c->height : d->height;
    if (c && d) {
        if (d->width < w) w = d->width;
        if (d->height < h) h = d->height;
    }
    plain = rp_plain(k.color, k.depth, k.samples, k.view_mask, k.fdm);
    if (plain == VK_NULL_HANDLE || (bi.renderPass = rp_get(&k)) == VK_NULL_HANDLE ||
        (bi.framebuffer = fb_get(plain, cv, dv, map, w, h)) == VK_NULL_HANDLE)
        return 0;
    bi.renderArea = ri->renderArea;
    bi.clearValueCount = n;
    bi.pClearValues = cl;
    sb.contents = VK_SUBPASS_CONTENTS_INLINE;
    vkCmdBeginRenderPass2(cmd(), &bi, &sb);
    return 1;
}

static void rp_end(void)
{
    VkSubpassEndInfo se = { VK_STRUCTURE_TYPE_SUBPASS_END_INFO };
    vkCmdEndRenderPass2(cmd(), &se);
}

/* ---- rendering scopes (section 4.8) -------------------------------------------------------- */

/* Ends the open scope, if there is one, and nothing else. */
static void scope_close(const char *why)
{
    int kept;

    if (!V.rendering)
        return;
    if (V.vk11)
        rp_end();
    else
        vkCmdEndRendering(cmd());
    if (!g_side_on) {
        pt_end(cmd(), V.scope_pt);
        V.scope_pt = 0;
    }
    full_barrier(cmd());
    kept = V.scope_keep_d;
    V.rendering = 0;
    V.scope_c = V.scope_d = NULL;
    V.scope_keep_d = 0;
    V.scope_dk = -1;
    pass_ended(why, 1, !kept);
}

/* ---- the depth kept ----------------------------------------------------------------------------
 *
 * A scope whose draws write no depth or stencil leaves its depth as it was
 * loaded, so it ends with no store (VK_ATTACHMENT_STORE_OP_NONE, core in
 * 1.3): the image keeps what the pass before stored. On a tiled GPU a store
 * is a write of the whole attachment over the scope's area -- a headset's
 * two-layer depth is 16 to 24 MB -- and on the headset most such stores
 * were read by nothing: after the lights (d3d8_lights.c), which read the
 * scene's depth as a texture, the draws that only test against it (markers
 * the game puts at the world's depths) open a scope with the depth again,
 * and that scope ran to the frame's end and stored the depth, which the
 * next frame clears.
 *
 * The scope is begun so only when the draw that begins it writes nothing
 * (prepare_draw says, g_begin_writes). A later draw that writes depth or
 * stencil in it, or a clear of the depth, ends it first and begins another
 * that stores (keep_break), so the rule never loses a write: guessing wrong
 * costs only that second scope (its colour stored and both loaded again).
 * To guess well, a depth remembers which of the passes that load it since
 * its last clear wrote to it, the k-th as bit k (RhiImage.dk_*); the k-th
 * pass is kept only when the k-th last time wrote nothing. A pass that
 * clears the depth on load writes it. RECOMP_VK_DEPTH_KEEP=0 stores every
 * depth, as before. */
static int g_begin_writes = 1;          /* the draw beginning a scope writes depth or stencil; 1 for any other */

/* Foveation on a pass that loads what is there: off unless
 * RECOMP_VK_FDM_LOADS=1. The map is drawn into a target as big as the
 * image (non-subsampled), so a foveated pass's coarse texels are spread
 * back out to the whole picture as it stores, and a foveated pass that
 * loads takes the whole picture in first. The scene's first pass clears
 * and gains; the lights, the pass after them and a scene split by a change
 * of target load colour and depth, and with the map on them as well the
 * headset was slower with Foveation Low than Off (measured: at equal
 * draws, 2 to 4 ms more GPU a title frame, "the lights" 0.2 -> 1.3 ms and
 * "after the lights" 0.7 -> 1.4, the present 0.2 -> 1.1 ms on the game's
 * thread). Those passes are drawn whole now. */
static int fdm_on_loads(void)
{
    static int on = -1;
    if (on < 0) {
        const char *v = getenv("RECOMP_VK_FDM_LOADS");
        on = v && *v && strcmp(v, "1") == 0;
        fprintf(stderr, "[RHI] vulkan: foveation on %s\n", on ? "every two-eye pass, those that load too "
                "(RECOMP_VK_FDM_LOADS=1)" : "the two-eye passes that begin with a clear; those that load "
                "what is there are drawn whole (RECOMP_VK_FDM_LOADS=1 puts it on them too)");
    }
    return on;
}

static int depth_keep_on(void)
{
    static int on = -1;
    if (on < 0) {
        const char *v = getenv("RECOMP_VK_DEPTH_KEEP");
        on = !(v && *v && strcmp(v, "0") == 0);
        fprintf(stderr, "[RHI] vulkan: %s\n", on ? "a pass that writes no depth keeps it as it was, "
                "with no store (RECOMP_VK_DEPTH_KEEP=0 stores it)" : "every pass stores its depth "
                "(RECOMP_VK_DEPTH_KEEP=0)");
    }
    return on;
}

/* What the draw about to be made does to the bound depth. */
static int draw_writes_depth(const RhiDepthDesc *d)
{
    return (d->depth_enable && d->depth_write) || d->stencil_enable;
}

/* The open scope wrote to its depth: its place among the depth's loading
 * passes is remembered as one that writes. */
static void depth_written(void)
{
    if (V.scope_d && V.scope_dk >= 0 && V.scope_dk < 32)
        V.scope_d->image->dk_cur |= 1u << V.scope_dk;
}

/* A depth cleared whole: its loading passes are counted afresh, and what
 * they wrote this time is the guide for the next. */
static void dk_epoch(RhiImage *di)
{
    di->dk_prev = di->dk_cur;
    di->dk_cur = 0;
    di->dk_n = 0;
}

static uint32_t g_keep_breaks;          /* the pass count's: kept scopes ended for a write */

/* A write to the depth of a scope that keeps it: the scope ends (its depth
 * still as it was loaded) and the next begins with a store. */
static void keep_break(const char *why)
{
    if (!V.rendering || !V.scope_keep_d)
        return;
    depth_written();
    g_keep_breaks++;
    scope_close(why);
}

/* Before anything outside a scope (a copy, an upload, a readback, a
 * submit): the open scope ends, and a clear still waiting for one gets a
 * scope of its own now, so it lands before whatever comes next. */
static void end_rendering_at(const char *why)
{
    scope_close(why);
    if (!V.pend.c && !V.pend.d)
        return;
    if (!begin_rendering()) {
        V.pend.c = V.pend.d = NULL;
        V.pend.aspect = 0;
        return;
    }
    scope_close("a clear alone");
}

static int begin_rendering(void)
{
    VkRenderingAttachmentInfo ca = { VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO };
    VkRenderingAttachmentInfo da = { VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO };
    VkRenderingAttachmentInfo sa;
    VkRenderingInfo ri = { VK_STRUCTURE_TYPE_RENDERING_INFO };
    RhiView *c = V.rt_color, *d = V.rt_depth;
    VkImageView cv = VK_NULL_HANDLE, dv = VK_NULL_HANDLE;
    uint32_t w = 0, h = 0;
    int clear_c;
    VkImageAspectFlags clear_d;

    if (V.rendering) {
        if (V.scope_c == c && V.scope_d == d)
            return 1;
        /* Other targets were bound since it began: only now does it end,
         * leaving a clear waiting for the new ones in place (V.pend). */
        scope_close("a change of target");
    }
    if (!c && !d)
        return 0;
    cmd();
    if (c && (cv = view_handle(c)) == VK_NULL_HANDLE)
        return 0;
    if (d)
        dv = d->view;
    /* The colour's part when there is a colour (a title's own scene-sized
     * target drawn with the device's depth keeps its whole), else the
     * depth's; never past either attachment. */
    if (c) {
        w = view_w(c);
        h = view_h(c);
    }
    if (d) {
        uint32_t dw = c ? d->width : view_w(d), dh = c ? d->height : view_h(d);
        if (!c || dw < w) w = dw;
        if (!c || dh < h) h = dh;
    }
    ri.renderArea.extent.width = w;
    ri.renderArea.extent.height = h;
    ri.layerCount = 1;
    /* Multiview (a headset's two eyes in one pass): when every bound
     * attachment is a view of two or more layers, each draw goes to all of
     * them at once, the vertex stage told which by its view index. A
     * layered colour with a one-layer depth (or the other way round) is
     * drawn the ordinary way, into the first layer only. */
    V.view_mask = 0;
    if (V.feat_multiview && (!c || c->layers > 1) && (!d || d->layers > 1)) {
        uint32_t n = c ? c->layers : d->layers;
        if (d && d->layers < n)
            n = d->layers;
        if (g_view_limit >= 2 && n > g_view_limit)
            n = g_view_limit;           /* rhi_vulkan_set_view_limit */
        if (n > 1)
            V.view_mask = (n >= 32) ? 0xFFFFFFFFu : ((1u << n) - 1u);
    }
    ri.viewMask = V.view_mask;
    /* A clear waiting for these attachments is their load (V.pend). */
    clear_c = c && V.pend.c == c;
    clear_d = d && V.pend.d == d ? V.pend.aspect : 0;
    V.pend.c = V.pend.d = NULL;
    V.pend.aspect = 0;
    /* The depth kept (above): loaded, not cleared, and the draw beginning
     * the scope writes none, nor did this pass of the depth's last time. */
    V.scope_keep_d = 0;
    V.scope_dk = -1;
    if (d) {
        RhiImage *di = d->image;
        if (clear_d) {
            dk_epoch(di);
        } else {
            if (di->dk_n >= 32)
                dk_epoch(di);
            V.scope_dk = (int)di->dk_n++;
            V.scope_keep_d = !g_begin_writes && !(di->dk_prev & (1u << V.scope_dk)) &&
                             V.feat_store_none && depth_keep_on();
        }
    }
    if (c) {
        ca.imageView = cv;
        ca.imageLayout = VK_IMAGE_LAYOUT_GENERAL;
        ca.loadOp = clear_c ? VK_ATTACHMENT_LOAD_OP_CLEAR : VK_ATTACHMENT_LOAD_OP_LOAD;
        ca.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
        if (clear_c)
            memcpy(ca.clearValue.color.float32, V.pend.rgba, sizeof ca.clearValue.color.float32);
        ri.colorAttachmentCount = 1;
        ri.pColorAttachments = &ca;
    }
    if (d) {
        da.imageView = dv;
        da.imageLayout = VK_IMAGE_LAYOUT_GENERAL;
        da.loadOp = (clear_d & VK_IMAGE_ASPECT_DEPTH_BIT) ? VK_ATTACHMENT_LOAD_OP_CLEAR
                                                          : VK_ATTACHMENT_LOAD_OP_LOAD;
        /* (The stencil, below, is a copy: kept with it.) */
        da.storeOp = V.scope_keep_d ? VK_ATTACHMENT_STORE_OP_NONE : VK_ATTACHMENT_STORE_OP_STORE;
        da.clearValue.depthStencil.depth = V.pend.z;
        da.clearValue.depthStencil.stencil = V.pend.s;
        ri.pDepthAttachment = &da;
        if (has_stencil(d->image->format)) {
            /* The same view, loaded on its own: a clear of depth alone
             * keeps the stencil, and the other way round. */
            sa = da;
            sa.loadOp = (clear_d & VK_IMAGE_ASPECT_STENCIL_BIT) ? VK_ATTACHMENT_LOAD_OP_CLEAR
                                                                : VK_ATTACHMENT_LOAD_OP_LOAD;
            ri.pStencilAttachment = &sa;
        }
    }
    {
        /* Anti-aliasing (render_samples): when every attachment asked for
         * the same samples, the scope draws with them and resolves them into
         * the single-sampled images as it ends -- on a tiled GPU inside the
         * tile, so the multisampled data is never written out. Every reader
         * of those images (screen copies, depth sampled by the lights and the
         * laser, the resolve onto the headset) still sees one sample a
         * pixel: the scope's own resolve made it. A scope loads the image
         * into every sample, so edges drawn in an earlier scope keep the
         * smoothing they were resolved with. Colour averages its samples;
         * depth and stencil keep sample 0. */
        static VkMultisampledRenderToSingleSampledInfoEXT mi;
        uint32_t n = c ? c->image->msrtss : d->image->msrtss;
        V.scope_msaa = 0;
        if (n > 1 && (!c || c->image->msrtss == n) && (!d || d->image->msrtss == n)) {
            memset(&mi, 0, sizeof mi);
            mi.sType = VK_STRUCTURE_TYPE_MULTISAMPLED_RENDER_TO_SINGLE_SAMPLED_INFO_EXT;
            mi.multisampledRenderToSingleSampledEnable = VK_TRUE;
            mi.rasterizationSamples = (VkSampleCountFlagBits)n;
            mi.pNext = ri.pNext;
            ri.pNext = &mi;
            if (c)
                ca.resolveMode = VK_RESOLVE_MODE_AVERAGE_BIT;
            if (d) {
                da.resolveMode = VK_RESOLVE_MODE_SAMPLE_ZERO_BIT;
                if (ri.pStencilAttachment)
                    sa.resolveMode = VK_RESOLVE_MODE_SAMPLE_ZERO_BIT;
            }
            V.scope_msaa = n;
        }
    }
    {
        /* Foveation: a layered scope drawn with multiview, the map made for
         * its size (fdm_ready), chained to the scope. In an anti-aliased
         * scope only when asked (rhi_vulkan_set_foveation_msaa): the two
         * together were untried, then tried on the Quest 3. Both
         * are pipeline state of their own (build_pipeline: the density
         * map's flag, the samples' info). */
        static VkRenderingFragmentDensityMapAttachmentInfoEXT fi;
        /* ... and only on a pass that begins with a clear (fdm_on_loads):
         * its colour cleared, or with no colour its depth. */
        int starts = c ? clear_c : (clear_d & VK_IMAGE_ASPECT_DEPTH_BIT) != 0;
        V.scope_fdm = 0;
        if (V.view_mask && (!V.scope_msaa || g_fdm_msaa) && !(c ? c->image : d->image)->desc.whole &&
            V.fdm_want.level > 0 && V.feat_fdm && !starts && !fdm_on_loads()) {
            g_fdm_whole++;
        } else if (V.view_mask && (!V.scope_msaa || g_fdm_msaa) && !(c ? c->image : d->image)->desc.whole &&
            fdm_ready(w, h, c ? c->width : d->width, c ? c->height : d->height,
                      c ? c->layers : d->layers)) {
            g_fdm_n++;
            memset(&fi, 0, sizeof fi);
            fi.sType = VK_STRUCTURE_TYPE_RENDERING_FRAGMENT_DENSITY_MAP_ATTACHMENT_INFO_EXT;
            fi.imageView = V.fdm.view;
            fi.imageLayout = VK_IMAGE_LAYOUT_FRAGMENT_DENSITY_MAP_OPTIMAL_EXT;
            fi.pNext = ri.pNext;
            ri.pNext = &fi;
            V.scope_fdm = 1;
        }
    }
    if (!g_side_on)
        V.scope_pt = pt_begin(cmd(), V.tag ? V.tag : "the scene");
    if (!V.vk11) {
        vkCmdBeginRendering(cmd(), &ri);
    } else if (!rp_begin(c, d, cv, dv, &ri, clear_d)) {
        if (!g_side_on) {
            pt_end(cmd(), V.scope_pt);
            V.scope_pt = 0;
        }
        V.scope_keep_d = 0;
        V.scope_dk = -1;
        V.scope_fdm = 0;
        return 0;
    }
    V.rendering = 1;
    V.scope_c = c;
    V.scope_d = d;
    V.area.width = w;
    V.area.height = h;
    pass_begun(c, d, !clear_c, !(clear_d & VK_IMAGE_ASPECT_DEPTH_BIT));
    return 1;
}

/* ---- the device ------------------------------------------------------------------------------ */

static int g_validation_errors;

static VKAPI_ATTR VkBool32 VKAPI_CALL on_debug(VkDebugUtilsMessageSeverityFlagBitsEXT sev,
                                               VkDebugUtilsMessageTypeFlagsEXT types,
                                               const VkDebugUtilsMessengerCallbackDataEXT *data,
                                               void *user)
{
    (void)types; (void)user;
    if ((sev & VK_DEBUG_UTILS_MESSAGE_SEVERITY_ERROR_BIT_EXT) && g_validation_errors++ < 50)
        fprintf(stderr, "[VKVAL] %s\n", data->pMessage);
    else if ((sev & VK_DEBUG_UTILS_MESSAGE_SEVERITY_WARNING_BIT_EXT) && g_validation_errors < 50)
        fprintf(stderr, "[VKVAL warning] %s\n", data->pMessage);
    return VK_FALSE;
}

static int has_instance_layer(const char *name)
{
    uint32_t n = 0, i;
    VkLayerProperties *p;
    int found = 0;
    vkEnumerateInstanceLayerProperties(&n, NULL);
    p = calloc(n ? n : 1, sizeof *p);
    if (!p)
        return 0;
    vkEnumerateInstanceLayerProperties(&n, p);
    for (i = 0; i < n; i++)
        if (!strcmp(p[i].layerName, name))
            found = 1;
    free(p);
    return found;
}

static int has_device_ext(const char *name)
{
    uint32_t n = 0, i;
    VkExtensionProperties *p;
    int found = 0;
    vkEnumerateDeviceExtensionProperties(V.pd, NULL, &n, NULL);
    p = calloc(n ? n : 1, sizeof *p);
    if (!p)
        return 0;
    vkEnumerateDeviceExtensionProperties(V.pd, NULL, &n, p);
    for (i = 0; i < n; i++)
        if (!strcmp(p[i].extensionName, name))
            found = 1;
    free(p);
    return found;
}

static int env_on(const char *name)
{
    const char *v = getenv(name);
    return v && *v && strcmp(v, "0") != 0;
}

/* ---- the pass count -------------------------------------------------------------------------- */

/* How many rendering scopes a frame has, what ended each and what its
 * attachments cost to load and store. On a tiled GPU (a headset's) every
 * scope reads its attachments in and writes them out whole, so the count
 * of scopes on the big targets is most of the frame's memory traffic.
 * Every 600 frames, one line; RECOMP_VK_PASS_STATS=0 is quiet. */
typedef struct {
    const char *why;
    uint32_t    ends, draws, empty, big;
} PassSite;

static struct {
    int         state;                  /* 0 unread, 1 on, -1 off */
    PassSite    site[24];
    uint32_t    nsite;
    uint32_t    scopes, big, loads, clears, draws, joined;
    uint32_t    unjoined[5];            /* why not: depth test, stencil, views/size/samples, a clear, off */
    double      mb_loaded, mb_stored;
    uint32_t    frames;
    /* The depth kept (scopes, MB not stored), and depth that was stored and
     * then cleared with nothing reading it in between, by what ended the
     * pass that stored it. */
    uint32_t    keeps;
    double      mb_kept, mb_unread;
    struct { const char *why; double mb; } unread[6];
    uint32_t    nunread;
    /* the open scope */
    uint32_t    cur_draws, cur_big, cur_clears;
    double      cur_mb_c, cur_mb_d;
    RhiImage   *cur_dimg;
    /* RECOMP_VK_PASS_STATS=2: every scope of one frame in 600, a line each */
    int         detail, detail_frame;
    char        cur_desc[128];
} PS;

static int pass_stats_on(void)
{
    if (!PS.state) {
        const char *v = getenv("RECOMP_VK_PASS_STATS");
        PS.state = v && *v && strcmp(v, "0") == 0 ? -1 : 1;
        PS.detail = v && atoi(v) >= 2;
    }
    return PS.state > 0;
}

static double attachment_mb(const RhiView *v)
{
    /* Under multiview only the layers in the view mask are loaded and
     * stored (a headset's scene: 2 of its 3 while the scope's is not
     * drawn); counted by its view count, the stats were 1.5x too high. */
    uint32_t layers = v->layers ? v->layers : 1;
    if (V.view_mask && layers > 1) {
        uint32_t m = V.view_mask, n = 0;
        while (m) {
            n += m & 1u;
            m >>= 1;
        }
        if (n && n < layers)
            layers = n;
    }
    uint32_t bpp = 4;
    if (v->image) {
        RhiFormat f = v->image->desc.format;
        uint32_t row = rhi_format_row_pitch(f, 1);
        if (row)
            bpp = row;
        if (v->image->desc.samples > 1)
            bpp *= v->image->desc.samples;
    }
    /* Over the scope's render area (begin_rendering sets it first): what a
     * tiler loads and stores. */
    return (double)V.area.width * V.area.height * layers * bpp / (1024.0 * 1024.0);
}

static void pass_begun(const RhiView *c, const RhiView *d, int load_c, int load_d)
{
    if (!pass_stats_on())
        return;
    PS.scopes++;
    PS.cur_draws = 0;
    PS.cur_clears = 0;
    if (PS.detail_frame)
        snprintf(PS.cur_desc, sizeof PS.cur_desc, "colour %ux%ux%u %s, depth %ux%ux%u %s, area %ux%u",
                 c ? c->width : 0, c ? c->height : 0, c ? (c->layers ? c->layers : 1) : 0,
                 c ? (load_c ? "loaded" : "cleared") : "-",
                 d ? d->width : 0, d ? d->height : 0, d ? (d->layers ? d->layers : 1) : 0,
                 d ? (load_d ? "loaded" : "cleared") : "-", V.area.width, V.area.height);
    PS.cur_mb_c = c ? attachment_mb(c) : 0.0;
    PS.cur_mb_d = d ? attachment_mb(d) : 0.0;
    /* "Big": as large as a headset eye or a 720p window, the targets whose
     * traffic matters. */
    PS.cur_big = (c && (double)c->width * c->height >= 1280.0 * 720.0) ||
                 (d && (double)d->width * d->height >= 1280.0 * 720.0);
    PS.big += PS.cur_big;
    PS.loads += (c && load_c) + (d && load_d);
    PS.clears += (c && !load_c) + (d && !load_d);
    PS.mb_loaded += (load_c ? PS.cur_mb_c : 0.0) + (load_d ? PS.cur_mb_d : 0.0);
    PS.cur_dimg = d ? d->image : NULL;
    if (d && !load_d && d->image->ps_unread_mb > 0.0) {
        /* A depth cleared that was stored and not read since: that store
         * was for nothing. */
        const char *why = d->image->ps_unread_why;
        uint32_t i;
        PS.mb_unread += d->image->ps_unread_mb;
        for (i = 0; i < PS.nunread; i++)
            if (PS.unread[i].why == why)
                break;
        if (i == PS.nunread && PS.nunread < sizeof PS.unread / sizeof PS.unread[0])
            PS.unread[PS.nunread++].why = why;
        if (i < PS.nunread)
            PS.unread[i].mb += d->image->ps_unread_mb;
    }
    if (d)
        d->image->ps_unread_mb = 0.0;   /* loaded, or cleared */
}

/* A depth read as a texture: what was stored of it was wanted. */
static void pass_read(const RhiView *v)
{
    if (v && v->image && PS.state > 0)
        v->image->ps_unread_mb = 0.0;
}

static void pass_ended(const char *why, int store_c, int store_d)
{
    PassSite *s = NULL;
    uint32_t i;

    if (!pass_stats_on())
        return;
    PS.draws += PS.cur_draws;
    if (PS.detail_frame)
        fprintf(stderr, "[RHI] vulkan pass: %s; %u draws, %u clears inside; ended by %s%s\n",
                PS.cur_desc, PS.cur_draws, PS.cur_clears, why,
                PS.cur_dimg && !store_d ? "; the depth kept, not stored" : "");
    PS.mb_stored += (store_c ? PS.cur_mb_c : 0.0) + (store_d ? PS.cur_mb_d : 0.0);
    if (PS.cur_dimg) {
        if (store_d) {
            PS.cur_dimg->ps_unread_mb = PS.cur_mb_d;
            PS.cur_dimg->ps_unread_why = why;
        } else {
            PS.keeps++;
            PS.mb_kept += PS.cur_mb_d;
        }
    }
    PS.cur_dimg = NULL;
    for (i = 0; i < PS.nsite; i++)
        if (PS.site[i].why == why || !strcmp(PS.site[i].why, why)) {
            s = &PS.site[i];
            break;
        }
    if (!s && PS.nsite < sizeof PS.site / sizeof PS.site[0]) {
        s = &PS.site[PS.nsite++];
        s->why = why;
    }
    if (s) {
        s->ends++;
        s->draws += PS.cur_draws;
        s->empty += PS.cur_draws == 0;
        s->big += PS.cur_big;
    }
}

/* ---- the side list (rhi_side) ------------------------------------------------------------------
 *
 * Draws recorded into a secondary command buffer of the frame's and played
 * into the frame's own at a flush or a submit, so a small target drawn in
 * the middle of a pass on a big one does not end that pass. A headset's
 * HUD is drawn into an image of its own while the eyes' two-layer scene is
 * open, a few dozen draws a frame among the scene's: each one ended the
 * scene's scope, and on a tiled GPU each end is a store of the scene and
 * the next draw on it a reload, tens of MB. On the side list the HUD's
 * draws share one scope of their own, and the scene's stays open.
 *
 * Each list has its own scope, clear waiting, pipeline, descriptor set,
 * vertex and index buffers and dynamic state, as a command buffer has (what
 * each has bound: V.cmd_vb, V.cmd_ib); the bound state (targets,
 * shaders, textures, viewport) is the caller's, as always. The two sets
 * are swapped as the list is turned on and off (side_swap): every function
 * above reads V, so V holds the set of the list being recorded. */
typedef struct {
    int             rendering;
    VkExtent2D      area;
    uint32_t        view_mask;
    RhiView        *scope_c, *scope_d;
    int             scope_keep_d, scope_dk;
    int             scope_fdm;
    uint32_t        scope_msaa;
    VkPipeline      cur_pipe;
    VkDescriptorSet cur_set;
    uint32_t        cur_offs[16];
    unsigned char   pend[sizeof V.pend];
    unsigned char   dyn[sizeof V.dyn];
    unsigned char   cmd_vb[sizeof V.cmd_vb];
    VkBuffer        cmd_ib;
    VkDeviceSize    cmd_ib_off;
    uint32_t        cmd_ib_bits;
    uint32_t        ps_draws, ps_big, ps_clears;    /* the pass count's open scope */
    double          ps_mb_c, ps_mb_d;
    RhiImage       *ps_dimg;
    char            ps_desc[sizeof PS.cur_desc];
} SideScope;

static SideScope g_side_other;          /* the list not being recorded */

static void side_get(SideScope *t)
{
    t->rendering = V.rendering;
    t->area = V.area;
    t->view_mask = V.view_mask;
    t->scope_c = V.scope_c;
    t->scope_d = V.scope_d;
    t->scope_keep_d = V.scope_keep_d;
    t->scope_dk = V.scope_dk;
    t->scope_fdm = V.scope_fdm;
    t->scope_msaa = V.scope_msaa;
    t->cur_pipe = V.cur_pipe;
    t->cur_set = V.cur_set;
    memcpy(t->cur_offs, V.cur_offs, sizeof t->cur_offs);
    memcpy(t->pend, &V.pend, sizeof t->pend);
    memcpy(t->dyn, &V.dyn, sizeof t->dyn);
    memcpy(t->cmd_vb, V.cmd_vb, sizeof t->cmd_vb);
    t->cmd_ib = V.cmd_ib;
    t->cmd_ib_off = V.cmd_ib_off;
    t->cmd_ib_bits = V.cmd_ib_bits;
    t->ps_draws = PS.cur_draws;
    t->ps_big = PS.cur_big;
    t->ps_clears = PS.cur_clears;
    t->ps_mb_c = PS.cur_mb_c;
    t->ps_mb_d = PS.cur_mb_d;
    t->ps_dimg = PS.cur_dimg;
    memcpy(t->ps_desc, PS.cur_desc, sizeof t->ps_desc);
}

static void side_put(const SideScope *t)
{
    V.rendering = t->rendering;
    V.area = t->area;
    V.view_mask = t->view_mask;
    V.scope_c = t->scope_c;
    V.scope_d = t->scope_d;
    V.scope_keep_d = t->scope_keep_d;
    V.scope_dk = t->scope_dk;
    V.scope_fdm = t->scope_fdm;
    V.scope_msaa = t->scope_msaa;
    V.cur_pipe = t->cur_pipe;
    V.cur_set = t->cur_set;
    memcpy(V.cur_offs, t->cur_offs, sizeof V.cur_offs);
    memcpy(&V.pend, t->pend, sizeof V.pend);
    memcpy(&V.dyn, t->dyn, sizeof V.dyn);
    memcpy(V.cmd_vb, t->cmd_vb, sizeof V.cmd_vb);
    V.cmd_ib = t->cmd_ib;
    V.cmd_ib_off = t->cmd_ib_off;
    V.cmd_ib_bits = t->cmd_ib_bits;
    PS.cur_draws = t->ps_draws;
    PS.cur_big = t->ps_big;
    PS.cur_clears = t->ps_clears;
    PS.cur_mb_c = t->ps_mb_c;
    PS.cur_mb_d = t->ps_mb_d;
    PS.cur_dimg = t->ps_dimg;
    memcpy(PS.cur_desc, t->ps_desc, sizeof PS.cur_desc);
}

static void side_swap(void)
{
    SideScope t;

    side_get(&t);
    side_put(&g_side_other);
    g_side_other = t;
}

static void side_leave(void)
{
    if (g_side_on) {
        side_swap();
        g_side_on = 0;
    }
}

/* Nothing bound in the command buffer being recorded: a new one, or a
 * primary after a secondary was played into it (where what it had bound is
 * undefined). */
static void side_forget(void)
{
    V.cur_pipe = VK_NULL_HANDLE;
    V.cur_set = VK_NULL_HANDLE;
    V.dyn.valid = 0;
    memset(V.cmd_vb, 0, sizeof V.cmd_vb);
    V.cmd_ib = VK_NULL_HANDLE;
}

/* The side list being recorded, begun at its first command. */
static VkCommandBuffer side_cmd(void)
{
    Frame *f = &V.frames[V.fi];

    if (!f->side_begun) {
        VkCommandBufferInheritanceInfo ih = { VK_STRUCTURE_TYPE_COMMAND_BUFFER_INHERITANCE_INFO };
        VkCommandBufferBeginInfo bi = { VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO };
        bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
        bi.pInheritanceInfo = &ih;
        vkBeginCommandBuffer(f->side[f->nside], &bi);
        f->side_begun = 1;
        side_forget();
    }
    return f->side[f->nside];
}

/* What the side list holds, ended and played into the frame's own commands
 * after everything recorded there so far. Called with the frame's own set
 * in V (g_side_on 0). A secondary command buffer cannot be begun again
 * while the frame that plays it is unsubmitted, so the next one is used
 * after it; the pool gives both back as the slot is recorded again. */
static void side_play(void)
{
    Frame *f = &V.frames[V.fi];
    VkCommandBuffer side, cb;

    if (!f->side_begun || g_side_on)
        return;
    side = f->side[f->nside];
    side_swap();
    g_side_on = 1;
    if (V.pend.c || V.pend.d) {
        /* A clear still waiting gets its scope on its own target, not on
         * whatever the caller has bound now. */
        RhiView *c = V.rt_color, *d = V.rt_depth;
        V.rt_color = V.pend.c;
        V.rt_depth = V.pend.d;
        end_rendering();
        V.rt_color = c;
        V.rt_depth = d;
    } else {
        end_rendering();
    }
    vkEndCommandBuffer(side);
    f->side_begun = 0;
    f->nside++;
    side_swap();
    g_side_on = 0;
    end_rendering();                    /* the frame's scope: a list is played outside any */
    cb = cmd();
    full_barrier(cb);
    if (V.vk11) {
        /* The list is a primary of its own: the frame's commands end here,
         * the list goes after them, and the rest is recorded in the next
         * part. All of them are one submission, in this order, and a
         * barrier holds across them as it does inside one. */
        VkCommandBufferBeginInfo bi = { VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO };
        uint32_t k = pt_begin(cb, "the HUD's side list");
        vkEndCommandBuffer(cb);
        f->done[f->ndone++] = cb;
        f->done[f->ndone++] = side;
        f->cmd = cb = f->part[++f->npart];
        bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
        vkBeginCommandBuffer(cb, &bi);
        pt_end(cb, k);
    } else {
        uint32_t k = pt_begin(cb, "the HUD's side list");
        vkCmdExecuteCommands(cb, 1, &side);
        pt_end(cb, k);
    }
    full_barrier(cb);
    side_forget();
}

static int v_side(int on)
{
    Frame *f;

    if (!on) {
        side_leave();
        return 0;
    }
    if (!V.dev)
        return 0;
    if (g_side_on)
        return 1;
    cmd();                              /* the frame's own recording begun: this slot's pool reset */
    f = &V.frames[V.fi];
    if (f->nside >= 2 || !f->side[f->nside])
        return 0;
    side_swap();
    g_side_on = 1;
    return 1;
}

static void v_side_flush(void)
{
    int was;

    if (!V.dev)
        return;
    was = g_side_on;
    side_leave();
    side_play();
    if (was)
        v_side(1);
}

static void pass_frame(void)
{
    char line[1024];
    size_t o = 0;
    uint32_t i;
    double n;

    if (!pass_stats_on())
        return;
    PS.detail_frame = PS.detail && PS.frames == 598;
    if (++PS.frames < 600)
        return;
    n = (double)PS.frames;
    for (i = 0; i < PS.nsite && o + 96 < sizeof line; i++)
        o += (size_t)snprintf(line + o, sizeof line - o, "%s%s %.1f (%.1f on big targets, %.1f empty)",
                              i ? "; " : "", PS.site[i].why, PS.site[i].ends / n,
                              PS.site[i].big / n, PS.site[i].empty / n);
    fprintf(stderr, "[RHI] vulkan passes a frame: %.1f (%.1f on big targets), %.0f draws "
            "(%.1f with no depth kept in a pass without it; not kept: %.1f testing depth, "
            "%.1f stencil, %.1f other views/size/samples, %.1f a clear waiting); "
            "attachments loaded %.1f, cleared on load %.1f; %.1f MB loaded, %.1f MB stored; "
            "foveated %.1f, left whole as they load %.1f. Ended by: %s\n",
            PS.scopes / n, PS.big / n, PS.draws / n, PS.joined / n, PS.unjoined[0] / n,
            PS.unjoined[1] / n, PS.unjoined[2] / n, PS.unjoined[3] / n, PS.loads / n, PS.clears / n,
            PS.mb_loaded / n, PS.mb_stored / n, g_fdm_n / n, g_fdm_whole / n, o ? line : "nothing");
    memset(PS.unjoined, 0, sizeof PS.unjoined);
    /* The depth kept (scope_close's notes): what it saved, how often a
     * kept pass had to end for a write, and what depth is still stored for
     * nothing. */
    for (i = 0, o = 0; i < PS.nunread && o + 96 < sizeof line; i++)
        o += (size_t)snprintf(line + o, sizeof line - o, "%s%s %.1f MB", i ? ", " : "", PS.unread[i].why,
                              PS.unread[i].mb / n);
    fprintf(stderr, "[RHI] vulkan depth a frame: kept with no store in %.2f passes (%.1f MB not written), "
            "a kept pass ended for a write %.2f times; stored and then cleared with nothing reading it "
            "%.1f MB%s%s%s\n", PS.keeps / n, PS.mb_kept / n, g_keep_breaks / n, PS.mb_unread / n,
            o ? " (stored at: " : "", o ? line : "", o ? ")" : "");
    PS.keeps = 0;
    PS.mb_kept = PS.mb_unread = 0.0;
    memset(PS.unread, 0, sizeof PS.unread);
    PS.nunread = 0;
    g_keep_breaks = 0;
    fprintf(stderr, "[RHI] vulkan time a frame: GPU busy %.2f ms (%.1f submissions, %.2f ms each); "
            "the CPU waited for the GPU %.2f ms at the frame's turn, %.2f ms starting a recording, "
            "%.2f ms draining it (%.2f drains a frame)\n",
            TS.gpu_ms / n, TS.submits / n, TS.gpu_n ? TS.gpu_ms / TS.gpu_n : 0.0,
            TS.wait_ms[0] / n, TS.wait_ms[1] / n, TS.wait_ms[2] / n, TS.drains / n);
    /* On a headset a title frame is two of these "frames" (FRAMES, above):
     * its scene, submitted at its present, and its copies onto the
     * headset's images, each a turn of the frame slots. Read as one, the
     * line above gave half a title frame's GPU time. So, by which: */
    if (TS.kind_n[1])
        fprintf(stderr, "[RHI] vulkan GPU time by submission: the title's scene (at its present) "
                "%.2f ms each (%u), the copies onto the headset's images %.2f ms each (%u): "
                "%.2f ms a title frame\n",
                TS.kind_n[0] ? TS.kind_ms[0] / TS.kind_n[0] : 0.0, TS.kind_n[0],
                TS.kind_ms[1] / TS.kind_n[1], TS.kind_n[1],
                (TS.kind_ms[0] + TS.kind_ms[1]) / TS.kind_n[1]);
    /* ... and by pass, per title frame where a headset's copies count
     * them, per frame otherwise. */
    pt_report(TS.kind_n[1] ? (double)TS.kind_n[1] : n);
    TS.kind_ms[0] = TS.kind_ms[1] = 0.0;
    TS.kind_n[0] = TS.kind_n[1] = 0;
    fflush(stderr);
    TS.wait_ms[0] = TS.wait_ms[1] = TS.wait_ms[2] = 0.0;
    TS.drains = TS.submits = TS.gpu_n = 0;
    TS.gpu_ms = 0.0;
    memset(PS.site, 0, sizeof PS.site);
    PS.nsite = 0;
    PS.scopes = PS.big = PS.loads = PS.clears = PS.draws = PS.joined = PS.frames = 0;
    g_fdm_n = g_fdm_whole = 0;
    PS.mb_loaded = PS.mb_stored = 0.0;
}

/* RECOMP_VK_TRACE=1: every image, upload and sampler as it is made, for
 * telling a format or sampling difference from a drawing one when a
 * replay differs between backends. The first 400 lines, or as many as a
 * number larger than 1 says. */
static int trace_on(void)
{
    static int limit = -1, lines;
    if (limit < 0) {
        const char *v = getenv("RECOMP_VK_TRACE");
        limit = !env_on("RECOMP_VK_TRACE") ? 0 : atoi(v) > 1 ? atoi(v) : 400;
    }
    /* Counted only while lines are still owed: counted on every call
     * (about ten a draw) it wrapped past 2^31 after two hours or so in a
     * level, and from then on every binding of every draw was traced. */
    if (lines < limit) {
        lines++;
        return 1;
    }
    return 0;
}

static int has_instance_ext(const char *name)
{
    uint32_t n = 0, i;
    VkExtensionProperties *p;
    int found = 0;
    vkEnumerateInstanceExtensionProperties(NULL, &n, NULL);
    p = calloc(n ? n : 1, sizeof *p);
    if (!p)
        return 0;
    vkEnumerateInstanceExtensionProperties(NULL, &n, p);
    for (i = 0; i < n; i++)
        if (!strcmp(p[i].extensionName, name))
            found = 1;
    free(p);
    return found;
}

/* The surface the swap chain presents to: the window's (an HWND on
 * Windows, a CAMetalLayer on Apple, an X11 or Wayland window on Linux --
 * RhiDeviceDesc.window), or with no window a headless one
 * (VK_EXT_headless_surface), whose swap chain is drawn and read back
 * exactly like a window's and shown nowhere. That is what the replay tool
 * and the tests run on: the whole present path, with no window to open. */
static const char *surface_ext(const void *window)
{
    if (!window)
        return VK_EXT_HEADLESS_SURFACE_EXTENSION_NAME;
#if defined(_WIN32)
    return VK_KHR_WIN32_SURFACE_EXTENSION_NAME;
#elif defined(VK_USE_PLATFORM_METAL_EXT)
    return VK_EXT_METAL_SURFACE_EXTENSION_NAME;
#elif !defined(__APPLE__)
    switch (((const RhiNativeWindow *)window)->kind) {
    case RHI_NATIVE_X11:     return VK_KHR_XLIB_SURFACE_EXTENSION_NAME;
    case RHI_NATIVE_WAYLAND: return VK_KHR_WAYLAND_SURFACE_EXTENSION_NAME;
#if defined(__ANDROID__)
    case RHI_NATIVE_ANDROID: return VK_KHR_ANDROID_SURFACE_EXTENSION_NAME;
#endif
    default:                 return NULL;
    }
#else
    return NULL;
#endif
}

#if !defined(_WIN32) && !defined(__APPLE__)
static VkResult create_native_surface(const RhiNativeWindow *nw)
{
    if (nw->kind == RHI_NATIVE_X11) {
        VkXlibSurfaceCreateInfoKHR xci = { VK_STRUCTURE_TYPE_XLIB_SURFACE_CREATE_INFO_KHR };
        PFN_vkCreateXlibSurfaceKHR create = (PFN_vkCreateXlibSurfaceKHR)
            vkGetInstanceProcAddr(V.instance, "vkCreateXlibSurfaceKHR");
        if (!create)
            return VK_ERROR_EXTENSION_NOT_PRESENT;
        xci.dpy = (Display *)nw->display;
        xci.window = (Window)nw->xwindow;
        return create(V.instance, &xci, NULL, &V.surface);
#if defined(__ANDROID__)
    } else if (nw->kind == RHI_NATIVE_ANDROID) {
        VkAndroidSurfaceCreateInfoKHR aci = { VK_STRUCTURE_TYPE_ANDROID_SURFACE_CREATE_INFO_KHR };
        PFN_vkCreateAndroidSurfaceKHR create = (PFN_vkCreateAndroidSurfaceKHR)
            vkGetInstanceProcAddr(V.instance, "vkCreateAndroidSurfaceKHR");
        if (!create)
            return VK_ERROR_EXTENSION_NOT_PRESENT;
        /* A reference of our own: SDL releases the window when the activity
         * pauses, whether or not a swap chain still presents to it. */
        if (nw->current) {
            aci.window = (ANativeWindow *)nw->current((void *)nw);
        } else {
            aci.window = (ANativeWindow *)nw->surface;
            if (aci.window)
                ANativeWindow_acquire(aci.window);
        }
        if (!aci.window)
            return VK_ERROR_SURFACE_LOST_KHR;
        V.native = nw;
        V.awin = aci.window;
        return create(V.instance, &aci, NULL, &V.surface);
#endif
    } else {
        VkWaylandSurfaceCreateInfoKHR wci = { VK_STRUCTURE_TYPE_WAYLAND_SURFACE_CREATE_INFO_KHR };
        PFN_vkCreateWaylandSurfaceKHR create = (PFN_vkCreateWaylandSurfaceKHR)
            vkGetInstanceProcAddr(V.instance, "vkCreateWaylandSurfaceKHR");
        if (!create)
            return VK_ERROR_EXTENSION_NOT_PRESENT;
        wci.display = (struct wl_display *)nw->display;
        wci.surface = (struct wl_surface *)nw->surface;
        return create(V.instance, &wci, NULL, &V.surface);
    }
}
#endif

/* Drawn with Vulkan 1.1 and extensions on a device that has more: asked for,
 * to try the Quest 2's way of drawing on another, or because the instance
 * could only be made for 1.1 (create_instance). */
static int g_instance11;

static int api11_forced(void)
{
    static int on = -1;
    if (on < 0)
        on = env_on("RECOMP_VK_API11");
    return on || g_instance11;
}

static int create_instance(int want_validation, const void *window)
{
    const char *layer = "VK_LAYER_KHRONOS_validation";
    const char *exts[6];
    const char *surf = surface_ext(window);
    uint32_t next = 0;
    VkApplicationInfo app = { VK_STRUCTURE_TYPE_APPLICATION_INFO };
    VkInstanceCreateInfo ici = { VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO };
    VkDebugUtilsMessengerCreateInfoEXT dci = { VK_STRUCTURE_TYPE_DEBUG_UTILS_MESSENGER_CREATE_INFO_EXT };

    V.validation = want_validation && has_instance_layer(layer);
    if (want_validation && !V.validation)
        fprintf(stderr, "[RHI] vulkan: validation asked for, but the layer is not installed\n");
    if (g_xr_set) {
        /* No window: frames go to the headset's swap chains. */
    } else if (!surf || !has_instance_ext(surf)) {
        fprintf(stderr, "[RHI] vulkan: the loader has no %s, so there is nothing to present to\n",
                surf ? surf : "window surface for this platform");
        return -1;
    } else {
        exts[next++] = VK_KHR_SURFACE_EXTENSION_NAME;
        exts[next++] = surf;
    }
#if defined(__APPLE__)
    /* MoltenVK is a "portability" driver: since loader 1.3.216 it is only
     * enumerated for an instance that says it can cope with one. Apple only,
     * so that elsewhere the device list -- and so the device chosen -- is
     * what it always was. */
    if (has_instance_ext(VK_KHR_PORTABILITY_ENUMERATION_EXTENSION_NAME)) {
        exts[next++] = VK_KHR_PORTABILITY_ENUMERATION_EXTENSION_NAME;
        ici.flags |= VK_INSTANCE_CREATE_ENUMERATE_PORTABILITY_BIT_KHR;
    }
#endif
    if (V.validation)
        exts[next++] = VK_EXT_DEBUG_UTILS_EXTENSION_NAME;
    app.pApplicationName = "xboxrecomp";
    app.pEngineName = "xboxrecomp";
    app.apiVersion = api11_forced() ? VK_API_VERSION_1_1 : VK_API_VERSION_1_3;
    ici.pApplicationInfo = &app;
    ici.enabledExtensionCount = next;
    ici.ppEnabledExtensionNames = exts;
    if (V.validation) {
        ici.enabledLayerCount = 1;
        ici.ppEnabledLayerNames = &layer;
        dci.messageSeverity = VK_DEBUG_UTILS_MESSAGE_SEVERITY_WARNING_BIT_EXT |
                              VK_DEBUG_UTILS_MESSAGE_SEVERITY_ERROR_BIT_EXT;
        dci.messageType = VK_DEBUG_UTILS_MESSAGE_TYPE_GENERAL_BIT_EXT |
                          VK_DEBUG_UTILS_MESSAGE_TYPE_VALIDATION_BIT_EXT;
        dci.pfnUserCallback = on_debug;
        ici.pNext = &dci;
    }
    if (g_xr_set) {
        void *inst = NULL;
        int made = g_xr.create_instance(g_xr.ctx, &ici, (void *)vkGetInstanceProcAddr, &inst) == 0 && inst;
        if (!made && app.apiVersion > VK_API_VERSION_1_1) {
            /* A runtime whose newest Vulkan is older may refuse it. */
            fprintf(stderr, "[RHI] vulkan: no instance for 1.3 from the XR runtime; asking for 1.1\n");
            app.apiVersion = VK_API_VERSION_1_1;
            inst = NULL;
            made = g_xr.create_instance(g_xr.ctx, &ici, (void *)vkGetInstanceProcAddr, &inst) == 0 && inst;
            g_instance11 = made;
        }
        if (!made) {
            fprintf(stderr, "[RHI] vulkan: the XR runtime could not make the instance\n");
            return -1;
        }
        V.instance = (VkInstance)inst;
    } else {
        VKCHECK(vkCreateInstance(&ici, NULL, &V.instance), "vkCreateInstance");
    }
    volkLoadInstance(V.instance);
    if (V.validation)
        vkCreateDebugUtilsMessengerEXT(V.instance, &dci, NULL, &V.messenger);
    return 0;
}

/* How much a device is preferred when RECOMP_VK_DEVICE does not say: a
 * discrete GPU first, then an integrated one. On Apple, of two drivers for
 * the same GPU (the Vulkan SDK installs MoltenVK and Mesa's KosmicKrisp side
 * by side), MoltenVK, because it is the one a build ships with; the order
 * the loader lists them in is not something to depend on. */
static int device_rank(const VkPhysicalDeviceProperties *p, const VkPhysicalDeviceDriverProperties *d)
{
    int r = p->deviceType == VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU ? 20 :
            p->deviceType == VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU ? 10 : 0;
#if defined(__APPLE__)
    if (d->driverID == VK_DRIVER_ID_MOLTENVK)
        r += 1;
#else
    (void)d;
#endif
    return r;
}

static int ci_contains(const char *hay, const char *needle)
{
    size_t i, j, n = strlen(needle);
    for (i = 0; hay[i]; i++) {
        for (j = 0; j < n && hay[i + j] &&
                    tolower((unsigned char)hay[i + j]) == tolower((unsigned char)needle[j]); j++)
            ;
        if (j == n)
            return 1;
    }
    return 0;
}

/* Whether this device can be drawn with, and which way: 0, or -1. */
static int device_version_ok(void)
{
    static const char *const need[] = {
        VK_KHR_PUSH_DESCRIPTOR_EXTENSION_NAME, VK_KHR_CREATE_RENDERPASS_2_EXTENSION_NAME,
        VK_KHR_SYNCHRONIZATION_2_EXTENSION_NAME, VK_KHR_TIMELINE_SEMAPHORE_EXTENSION_NAME,
        VK_EXT_EXTENDED_DYNAMIC_STATE_EXTENSION_NAME, VK_EXT_EXTENDED_DYNAMIC_STATE_2_EXTENSION_NAME,
    };
    uint32_t i;
    int ok = 1;

    V.vk11 = 0;
    if (env_on("RECOMP_VK_REFUSE")) {   /* to see what the app does then */
        fprintf(stderr, "[RHI] vulkan: %s refused (RECOMP_VK_REFUSE=1)\n", V.props.deviceName);
        return -1;
    }
    if (V.props.apiVersion >= VK_API_VERSION_1_3 && !api11_forced())
        return 0;
    if (V.props.apiVersion < VK_API_VERSION_1_1) {
        fprintf(stderr, "[RHI] vulkan: %s is Vulkan %u.%u; this backend needs 1.3, or 1.1 with "
                "extensions\n", V.props.deviceName, VK_API_VERSION_MAJOR(V.props.apiVersion),
                VK_API_VERSION_MINOR(V.props.apiVersion));
        return -1;
    }
    for (i = 0; i < sizeof need / sizeof need[0]; i++)
        if (!has_device_ext(need[i])) {
            fprintf(stderr, "[RHI] vulkan: %s is Vulkan %u.%u without %s, which this backend needs there\n",
                    V.props.deviceName, VK_API_VERSION_MAJOR(V.props.apiVersion),
                    VK_API_VERSION_MINOR(V.props.apiVersion), need[i]);
            ok = 0;
        }
    if (!ok)
        return -1;
    V.vk11 = 1;
    fprintf(stderr, "[RHI] vulkan: drawn with Vulkan 1.1 and extensions, in render passes%s\n",
            g_instance11 ? " (the instance is 1.1's)" : api11_forced() ? " (RECOMP_VK_API11=1)" : "");
    return 0;
}

static int pick_physical_device(void)
{
    VkPhysicalDevice pds[8];
    uint32_t n = 8, i, pick = 0;
    int best = -1, wanted = -1;
    /* RECOMP_VK_DEVICE=<index>, or part of a device or driver name
     * ("moltenvk", "kosmickrisp"): which device, when there is a choice. */
    const char *want = getenv("RECOMP_VK_DEVICE");
    int want_index = want && *want && isdigit((unsigned char)want[0]);

    if (g_xr_set) {
        void *pd = NULL;
        if (g_xr.physical_device(g_xr.ctx, V.instance, &pd) != 0 || !pd) {
            fprintf(stderr, "[RHI] vulkan: the XR runtime named no device\n");
            return -1;
        }
        V.pd = (VkPhysicalDevice)pd;
        vkGetPhysicalDeviceProperties(V.pd, &V.props);
        fprintf(stderr, "[RHI] vulkan: the XR runtime's device: %s\n", V.props.deviceName);
        return device_version_ok();
    }
    VKCHECK(vkEnumeratePhysicalDevices(V.instance, &n, pds), "vkEnumeratePhysicalDevices");
    if (!n) {
        fprintf(stderr, "[RHI] vulkan: no Vulkan device\n");
        return -1;
    }
    for (i = 0; i < n; i++) {
        VkPhysicalDeviceDriverProperties drv = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DRIVER_PROPERTIES };
        VkPhysicalDeviceProperties2 p2 = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2 };
        int rank;

        /* The driver's name and ID are Vulkan 1.2; an older device (which
         * is refused below anyway) is asked only for what 1.0 has. */
        vkGetPhysicalDeviceProperties(pds[i], &p2.properties);
        if (p2.properties.apiVersion >= VK_API_VERSION_1_2) {
            p2.pNext = &drv;
            vkGetPhysicalDeviceProperties2(pds[i], &p2);
        }
        rank = device_rank(&p2.properties, &drv);
        if (rank > best) {
            best = rank;
            pick = i;
        }
        if (wanted < 0 && want && *want &&
            (want_index ? (uint32_t)atoi(want) == i
                        : ci_contains(p2.properties.deviceName, want) || ci_contains(drv.driverName, want)))
            wanted = (int)i;
        if (n > 1)
            fprintf(stderr, "[RHI] vulkan: device %u: %s (%s %s)\n", i, p2.properties.deviceName,
                    drv.driverName, drv.driverInfo);
    }
    if (want && *want && wanted < 0)
        fprintf(stderr, "[RHI] vulkan: RECOMP_VK_DEVICE=%s matches no device\n", want);
    if (wanted >= 0)
        pick = (uint32_t)wanted;
    V.pd = pds[pick];
    vkGetPhysicalDeviceProperties(V.pd, &V.props);
    return device_version_ok();
}

/* Vulkan 1.1: the calls this renderer makes by their later core names, as
 * the extensions they came from name them. Taken even where the core name
 * answers (RECOMP_VK_API11), so that what is tried is what the Quest 2
 * runs. */
static int alias_calls11(void)
{
    vkCmdPipelineBarrier2 = vkCmdPipelineBarrier2KHR;
    vkQueueSubmit2 = vkQueueSubmit2KHR;
    vkCmdWriteTimestamp2 = vkCmdWriteTimestamp2KHR;
    vkWaitSemaphores = vkWaitSemaphoresKHR;
    vkGetSemaphoreCounterValue = vkGetSemaphoreCounterValueKHR;
    vkResetQueryPool = vkResetQueryPoolEXT;     /* may be missing: V.feat_query_reset */
    vkCreateRenderPass2 = vkCreateRenderPass2KHR;
    vkCmdBeginRenderPass2 = vkCmdBeginRenderPass2KHR;
    vkCmdEndRenderPass2 = vkCmdEndRenderPass2KHR;
    vkCmdSetCullMode = vkCmdSetCullModeEXT;
    vkCmdSetFrontFace = vkCmdSetFrontFaceEXT;
    vkCmdSetPrimitiveTopology = vkCmdSetPrimitiveTopologyEXT;
    vkCmdSetViewportWithCount = vkCmdSetViewportWithCountEXT;
    vkCmdSetScissorWithCount = vkCmdSetScissorWithCountEXT;
    vkCmdBindVertexBuffers2 = vkCmdBindVertexBuffers2EXT;
    vkCmdSetDepthTestEnable = vkCmdSetDepthTestEnableEXT;
    vkCmdSetDepthWriteEnable = vkCmdSetDepthWriteEnableEXT;
    vkCmdSetDepthCompareOp = vkCmdSetDepthCompareOpEXT;
    vkCmdSetStencilTestEnable = vkCmdSetStencilTestEnableEXT;
    vkCmdSetStencilOp = vkCmdSetStencilOpEXT;
    vkCmdSetDepthBiasEnable = vkCmdSetDepthBiasEnableEXT;
    vkCmdSetPrimitiveRestartEnable = vkCmdSetPrimitiveRestartEnableEXT;
    /* None of this backend's in 1.1: a call left behind stops here. */
    vkCmdBeginRendering = NULL;
    vkCmdEndRendering = NULL;
    if (!vkCmdPipelineBarrier2 || !vkQueueSubmit2 || !vkCmdWriteTimestamp2 || !vkWaitSemaphores ||
        !vkGetSemaphoreCounterValue || !vkCreateRenderPass2 || !vkCmdBeginRenderPass2 ||
        !vkCmdEndRenderPass2 || !vkCmdSetCullMode || !vkCmdSetFrontFace || !vkCmdSetPrimitiveTopology ||
        !vkCmdSetViewportWithCount || !vkCmdSetScissorWithCount || !vkCmdBindVertexBuffers2 ||
        !vkCmdSetDepthTestEnable || !vkCmdSetDepthWriteEnable || !vkCmdSetDepthCompareOp ||
        !vkCmdSetStencilTestEnable || !vkCmdSetStencilOp || !vkCmdSetDepthBiasEnable ||
        !vkCmdSetPrimitiveRestartEnable) {
        fprintf(stderr, "[RHI] vulkan: the driver lists its extensions but not all of their calls\n");
        return -1;
    }
    return 0;
}

static int create_device(void)
{
    VkQueueFamilyProperties q[16];
    uint32_t nq = 16, i;
    float prio = 1.0f;
    VkDeviceQueueCreateInfo qci = { VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO };
    VkPhysicalDeviceFeatures2 have = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2 };
    VkPhysicalDeviceVulkan11Features have11 = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_1_FEATURES };
    VkPhysicalDeviceVulkan12Features have12 = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES };
    VkPhysicalDeviceVulkan13Features have13 = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES };
    VkPhysicalDeviceCustomBorderColorFeaturesEXT have_cb = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_CUSTOM_BORDER_COLOR_FEATURES_EXT };
    VkPhysicalDeviceFeatures2 f2 = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2 };
    VkPhysicalDeviceVulkan11Features f11 = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_1_FEATURES };
    VkPhysicalDeviceVulkan12Features f12 = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES };
    VkPhysicalDeviceVulkan13Features f13 = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES };
    VkPhysicalDeviceCustomBorderColorFeaturesEXT fcb = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_CUSTOM_BORDER_COLOR_FEATURES_EXT };
    VkPhysicalDeviceFragmentDensityMapFeaturesEXT have_fdm = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FRAGMENT_DENSITY_MAP_FEATURES_EXT };
    VkPhysicalDeviceFragmentDensityMapFeaturesEXT ffdm = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FRAGMENT_DENSITY_MAP_FEATURES_EXT };
    /* Foveation is for a headset: asked for only when an XR runtime makes
     * the device, and only drawn when the VR menu turns it on. */
    int fdm_ext = g_xr_set && has_device_ext(VK_EXT_FRAGMENT_DENSITY_MAP_EXTENSION_NAME);
    VkDeviceCreateInfo dci = { VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO };
    /* Anti-aliasing for a target that stays single-sampled (a headset's
     * scene, which much reads mid-frame): see begin_rendering. */
    int msrtss_ext = !V.vk11 && has_device_ext(VK_EXT_MULTISAMPLED_RENDER_TO_SINGLE_SAMPLED_EXTENSION_NAME);
    /* Vulkan 1.1 (V.vk11): each feature by its own struct, since the ones
     * that gather a version's came with 1.2. */
    VkPhysicalDeviceMultiviewFeatures mv = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MULTIVIEW_FEATURES };
    VkPhysicalDeviceTimelineSemaphoreFeatures tl = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_TIMELINE_SEMAPHORE_FEATURES };
    VkPhysicalDeviceSynchronization2Features sy = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SYNCHRONIZATION_2_FEATURES };
    VkPhysicalDeviceHostQueryResetFeatures qr = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_HOST_QUERY_RESET_FEATURES };
    VkPhysicalDeviceScalarBlockLayoutFeatures sl = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SCALAR_BLOCK_LAYOUT_FEATURES };
    VkPhysicalDeviceExtendedDynamicStateFeaturesEXT e1 = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTENDED_DYNAMIC_STATE_FEATURES_EXT };
    VkPhysicalDeviceExtendedDynamicState2FeaturesEXT e2 = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTENDED_DYNAMIC_STATE_2_FEATURES_EXT };
    int qr_ext = has_device_ext(VK_EXT_HOST_QUERY_RESET_EXTENSION_NAME);
    int sl_ext = has_device_ext(VK_EXT_SCALAR_BLOCK_LAYOUT_EXTENSION_NAME);
    {
        /* For the bandwidth work: what this driver
         * offers to read an attachment in its pass or end one without a
         * store, said once. */
        static const char *const ask[] = {
            "VK_KHR_dynamic_rendering_local_read", "VK_EXT_shader_tile_image",
            "VK_EXT_rasterization_order_attachment_access", "VK_KHR_load_store_op_none",
            "VK_EXT_load_store_op_none", "VK_QCOM_render_pass_store_ops",
        };
        char line[512];
        size_t at = 0, k;
        line[0] = 0;
        for (k = 0; k < sizeof ask / sizeof ask[0]; k++)
            at += (size_t)snprintf(line + at, sizeof line - at, "%s%s %s", k ? ", " : "", ask[k],
                                   has_device_ext(ask[k]) ? "yes" : "no");
        fprintf(stderr, "[RHI] vulkan: %s, API %u.%u.%u, driver %08X; %s\n", V.props.deviceName,
                VK_API_VERSION_MAJOR(V.props.apiVersion), VK_API_VERSION_MINOR(V.props.apiVersion),
                VK_API_VERSION_PATCH(V.props.apiVersion), V.props.driverVersion, line);
    }
    VkPhysicalDeviceMultisampledRenderToSingleSampledFeaturesEXT have_ms = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MULTISAMPLED_RENDER_TO_SINGLE_SAMPLED_FEATURES_EXT };
    VkPhysicalDeviceMultisampledRenderToSingleSampledFeaturesEXT fms = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MULTISAMPLED_RENDER_TO_SINGLE_SAMPLED_FEATURES_EXT };
    const char *exts[32];
    uint32_t next = 0;
    int border_ext = has_device_ext(VK_EXT_CUSTOM_BORDER_COLOR_EXTENSION_NAME);
    /* A portability driver (MoltenVK) lists VK_KHR_portability_subset and
     * must have it enabled; its features say what it cannot do. */
    int portability = has_device_ext(VK_KHR_PORTABILITY_SUBSET_EXTENSION_NAME);
    VkPhysicalDevicePortabilitySubsetFeaturesKHR have_ps = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PORTABILITY_SUBSET_FEATURES_KHR };

    if (!has_device_ext(VK_KHR_PUSH_DESCRIPTOR_EXTENSION_NAME)) {
        fprintf(stderr, "[RHI] vulkan: %s has no push descriptors, which this backend needs\n",
                V.props.deviceName);
        return -1;
    }
    vkGetPhysicalDeviceQueueFamilyProperties(V.pd, &nq, q);
    for (i = 0; i < nq; i++) {
        VkBool32 present = VK_FALSE;
        if (g_xr_set)
            present = VK_TRUE;          /* the compositor presents, not this queue */
        else
            vkGetPhysicalDeviceSurfaceSupportKHR(V.pd, i, V.surface, &present);
        if ((q[i].queueFlags & VK_QUEUE_GRAPHICS_BIT) && present)
            break;
    }
    if (i == nq) {
        fprintf(stderr, "[RHI] vulkan: no queue both draws and presents to this window\n");
        return -1;
    }
    V.qfamily = i;
    qci.queueFamilyIndex = i;
    qci.queueCount = 1;
    qci.pQueuePriorities = &prio;

    have.pNext = &have11;
    have11.pNext = &have12;
    have12.pNext = &have13;
    have13.pNext = border_ext ? &have_cb : NULL;
    if (portability) {
        have_ps.pNext = have13.pNext;
        have13.pNext = &have_ps;
    }
    if (fdm_ext) {
        have_fdm.pNext = have13.pNext;
        have13.pNext = &have_fdm;
    }
    if (msrtss_ext) {
        have_ms.pNext = have13.pNext;
        have13.pNext = &have_ms;
    }
    if (V.vk11) {
        /* The same chain with those structs in the place of the versions'. */
        have.pNext = &mv;
        mv.pNext = &tl;
        tl.pNext = &sy;
        sy.pNext = &e1;
        e1.pNext = &e2;
        e2.pNext = have13.pNext;
        if (qr_ext) {
            qr.pNext = e2.pNext;
            e2.pNext = &qr;
        }
        if (sl_ext) {
            sl.pNext = e2.pNext;
            e2.pNext = &sl;
        }
    }
    vkGetPhysicalDeviceFeatures2(V.pd, &have);
    if (V.vk11) {
        have11.multiview = mv.multiview;
        have12.timelineSemaphore = tl.timelineSemaphore;
        have12.hostQueryReset = qr_ext && qr.hostQueryReset;
        have12.scalarBlockLayout = sl_ext && sl.scalarBlockLayout;
        have13.synchronization2 = sy.synchronization2;
        if (!sy.synchronization2 || !tl.timelineSemaphore || !e1.extendedDynamicState ||
            !e2.extendedDynamicState2) {
            fprintf(stderr, "[RHI] vulkan: %s lacks synchronization2, timeline semaphores or "
                            "extended dynamic state\n", V.props.deviceName);
            return -1;
        }
    }
    /* Of the portability subset's gaps, one reaches this renderer: a
     * sampler's LOD bias (D3DTSS_MIPMAPLODBIAS), which Metal has no per-
     * sampler equivalent for. It is left at zero there, said once at the
     * first sampler that asks. The rest (triangle fans, point fill, the
     * tessellation modes) are things the renderer never asks for. */
    V.feat_lod_bias = !portability || have_ps.samplerMipLodBias;
    if (!V.vk11 && (!have13.dynamicRendering || !have13.synchronization2 || !have13.maintenance4 ||
                    !have12.timelineSemaphore)) {
        fprintf(stderr, "[RHI] vulkan: %s lacks dynamic rendering, synchronization2, "
                        "maintenance4 or timeline semaphores\n", V.props.deviceName);
        return -1;
    }
    f2.features.fillModeNonSolid = V.feat_fill = have.features.fillModeNonSolid;
    f2.features.depthClamp = V.feat_depth_clamp = have.features.depthClamp;
    f2.features.depthBiasClamp = V.feat_bias_clamp = have.features.depthBiasClamp;
    f2.features.samplerAnisotropy = V.feat_aniso = have.features.samplerAnisotropy;
    /* A headset's scope view is clipped to its corner (d3d8_vr_eyes.h). */
    f2.features.shaderClipDistance = have.features.shaderClipDistance;
    /* Visibility tests (rhi_occlusion_*): the NV2A counts every sample that
     * passes, so a precise count where the device has one; the pool is reset
     * from the host, between frames' worth of draws. */
    f2.features.occlusionQueryPrecise = V.feat_precise = have.features.occlusionQueryPrecise;
    f12.hostQueryReset = V.feat_query_reset = have12.hostQueryReset;
    f12.timelineSemaphore = VK_TRUE;
    f12.scalarBlockLayout = have12.scalarBlockLayout;
    f12.samplerMirrorClampToEdge = have12.samplerMirrorClampToEdge;
    f13.dynamicRendering = VK_TRUE;
    f13.synchronization2 = VK_TRUE;
    /* The vertex programs write every texture coordinate as float4 and some
     * pixel shaders read float3: D3D11 links that, core Vulkan only with
     * maintenance4. */
    f13.maintenance4 = VK_TRUE;
    /* A headset's two eyes are drawn in one pass (multiview, core in 1.1):
     * the scene is a two-layer image and each draw reaches both layers. */
    f11.multiview = V.feat_multiview = have11.multiview;
    f2.pNext = &f11;
    f11.pNext = &f12;
    f12.pNext = &f13;
    exts[next++] = VK_KHR_SWAPCHAIN_EXTENSION_NAME;
    exts[next++] = VK_KHR_PUSH_DESCRIPTOR_EXTENSION_NAME;
    if (portability)
        exts[next++] = VK_KHR_PORTABILITY_SUBSET_EXTENSION_NAME;
    if (border_ext && have_cb.customBorderColors && have_cb.customBorderColorWithoutFormat) {
        fcb.customBorderColors = VK_TRUE;
        fcb.customBorderColorWithoutFormat = VK_TRUE;
        f13.pNext = &fcb;
        exts[next++] = VK_EXT_CUSTOM_BORDER_COLOR_EXTENSION_NAME;
        V.feat_border = 1;
    }
    /* The scene is an ordinary image, sampled by the resolve and by screen
     * copies, so the map must work on images that are not subsampled. */
    if (fdm_ext && have_fdm.fragmentDensityMap && have_fdm.fragmentDensityMapNonSubsampledImages &&
        V.feat_multiview) {
        ffdm.fragmentDensityMap = VK_TRUE;
        ffdm.fragmentDensityMapNonSubsampledImages = VK_TRUE;
        ffdm.pNext = f13.pNext;
        f13.pNext = &ffdm;
        exts[next++] = VK_EXT_FRAGMENT_DENSITY_MAP_EXTENSION_NAME;
        V.feat_fdm = 1;
    }
    if (msrtss_ext && have_ms.multisampledRenderToSingleSampled && !env_on("RECOMP_VK_NO_MSRTSS")) {
        fms.multisampledRenderToSingleSampled = VK_TRUE;
        fms.pNext = f13.pNext;
        f13.pNext = &fms;
        exts[next++] = VK_EXT_MULTISAMPLED_RENDER_TO_SINGLE_SAMPLED_EXTENSION_NAME;
        V.feat_msrtss = 1;
    }
    V.feat_store_none = 1;              /* core in 1.3 */
    if (V.vk11) {
        /* What was asked for above, by the extensions' own structs, and the
         * extensions themselves. */
        void *more = f13.pNext;         /* the border colour's and the density map's */
        mv.multiview = f11.multiview;
        mv.multiviewGeometryShader = mv.multiviewTessellationShader = VK_FALSE;
        e2.extendedDynamicState2LogicOp = e2.extendedDynamicState2PatchControlPoints = VK_FALSE;
        f2.pNext = &mv;
        mv.pNext = &tl;
        tl.pNext = &sy;
        sy.pNext = &e1;
        e1.pNext = &e2;
        e2.pNext = more;
        if (V.feat_query_reset) {
            qr.pNext = e2.pNext;
            e2.pNext = &qr;
            exts[next++] = VK_EXT_HOST_QUERY_RESET_EXTENSION_NAME;
        }
        if (f12.scalarBlockLayout) {
            sl.pNext = e2.pNext;
            e2.pNext = &sl;
            exts[next++] = VK_EXT_SCALAR_BLOCK_LAYOUT_EXTENSION_NAME;
        }
        exts[next++] = VK_KHR_CREATE_RENDERPASS_2_EXTENSION_NAME;
        exts[next++] = VK_KHR_SYNCHRONIZATION_2_EXTENSION_NAME;
        exts[next++] = VK_KHR_TIMELINE_SEMAPHORE_EXTENSION_NAME;
        exts[next++] = VK_EXT_EXTENDED_DYNAMIC_STATE_EXTENSION_NAME;
        exts[next++] = VK_EXT_EXTENDED_DYNAMIC_STATE_2_EXTENSION_NAME;
        if (has_device_ext(VK_KHR_SAMPLER_MIRROR_CLAMP_TO_EDGE_EXTENSION_NAME))
            exts[next++] = VK_KHR_SAMPLER_MIRROR_CLAMP_TO_EDGE_EXTENSION_NAME;
        V.feat_store_none = 0;
        {
            static const char *const none[] = {
                "VK_QCOM_render_pass_store_ops", "VK_EXT_load_store_op_none", "VK_KHR_load_store_op_none",
            };
            for (i = 0; i < 3 && !V.feat_store_none; i++)
                if (has_device_ext(none[i])) {
                    exts[next++] = none[i];
                    V.feat_store_none = 1;
                }
        }
        fprintf(stderr, "[RHI] vulkan: 1.1's extensions: multiview %s, foveation %s, border colours %s, "
                "visibility tests %s, a pass without a depth store %s\n",
                f11.multiview ? "yes" : "no", V.feat_fdm ? "yes" : "no", V.feat_border ? "yes" : "no",
                V.feat_query_reset ? "yes" : "no", V.feat_store_none ? "yes" : "no");
    }
    fprintf(stderr, "[RHI] vulkan: multisampled render to single sampled %s\n",
            V.feat_msrtss ? "on (anti-aliasing for the targets that ask)"
                          : msrtss_ext ? "listed, not usable" : "not offered");
    dci.pNext = &f2;
    dci.queueCreateInfoCount = 1;
    dci.pQueueCreateInfos = &qci;
    dci.enabledExtensionCount = next;
    dci.ppEnabledExtensionNames = exts;
    if (g_xr_set) {
        void *dev = NULL;
        if (g_xr.create_device(g_xr.ctx, V.pd, &dci, (void *)vkGetInstanceProcAddr, &dev) != 0 || !dev) {
            fprintf(stderr, "[RHI] vulkan: the XR runtime could not make the device\n");
            return -1;
        }
        V.dev = (VkDevice)dev;
    } else {
        VKCHECK(vkCreateDevice(V.pd, &dci, NULL, &V.dev), "vkCreateDevice");
    }
    volkLoadDevice(V.dev);
    if (V.vk11 && alias_calls11() != 0)
        return -1;
    vkGetDeviceQueue(V.dev, V.qfamily, 0, &V.queue);
    if (V.feat_fdm) {
        VkPhysicalDeviceFragmentDensityMapPropertiesEXT fp = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FRAGMENT_DENSITY_MAP_PROPERTIES_EXT };
        VkPhysicalDeviceProperties2 p2 = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2 };
        p2.pNext = &fp;
        vkGetPhysicalDeviceProperties2(V.pd, &p2);
        V.fdm_texel = fp.minFragmentDensityTexelSize;
        if (!V.fdm_texel.width || !V.fdm_texel.height)
            V.fdm_texel.width = V.fdm_texel.height = 32;
        fprintf(stderr, "[RHI] vulkan: fragment density maps (foveation), texels %ux%u to %ux%u\n",
                fp.minFragmentDensityTexelSize.width, fp.minFragmentDensityTexelSize.height,
                fp.maxFragmentDensityTexelSize.width, fp.maxFragmentDensityTexelSize.height);
    }

    /* Section 4.9: AMD has no D24S8, so the depth format is the device's. */
    V.depth24 = format_ok(VK_FORMAT_D24_UNORM_S8_UINT, VK_FORMAT_FEATURE_DEPTH_STENCIL_ATTACHMENT_BIT)
                ? VK_FORMAT_D24_UNORM_S8_UINT : VK_FORMAT_D32_SFLOAT_S8_UINT;
    audit_formats();
    return 0;
}

static int create_allocator(void)
{
    VmaVulkanFunctions fn;
    VmaAllocatorCreateInfo ai;

    memset(&fn, 0, sizeof fn);
    memset(&ai, 0, sizeof ai);
    fn.vkGetInstanceProcAddr = vkGetInstanceProcAddr;
    fn.vkGetDeviceProcAddr = vkGetDeviceProcAddr;
    ai.vulkanApiVersion = V.vk11 ? VK_API_VERSION_1_1 : VK_API_VERSION_1_3;
    ai.physicalDevice = V.pd;
    ai.device = V.dev;
    ai.instance = V.instance;
    ai.pVulkanFunctions = &fn;
    VKCHECK(vmaCreateAllocator(&ai, &V.vma), "vmaCreateAllocator");
    return 0;
}

/* The one descriptor set (rhi_vulkan_bindings.h): vertex b0-b3 and b7,
 * pixel b0, b1 and b7, t0-t3 and t8-t10, s0-s3 and s8-s10 -- every slot
 * the renderer binds (section 4.2). A shader that uses any other slot gets
 * no pipeline and its draws are skipped (build_pipeline), so a new slot
 * goes here when it goes into a shader: t10 is the display resolve's gamma
 * ramp (d3d8_display.c), and until it was listed the resolve -- the draw
 * that puts each frame on screen -- was skipped on every Vulkan host. */
static const uint32_t g_ubo_bindings[] = {
    RHI_VK_VS_UNIFORM_BASE + 0, RHI_VK_VS_UNIFORM_BASE + 1, RHI_VK_VS_UNIFORM_BASE + 2,
    RHI_VK_VS_UNIFORM_BASE + 3, RHI_VK_VS_UNIFORM_BASE + 4, RHI_VK_VS_UNIFORM_BASE + 7,
    RHI_VK_PS_UNIFORM_BASE + 0, RHI_VK_PS_UNIFORM_BASE + 1, RHI_VK_PS_UNIFORM_BASE + 7,
};
static const uint32_t g_tex_slots[] = { 0, 1, 2, 3, 8, 9, 10 };

static int binding_declared(uint32_t binding, uint32_t kind)
{
    uint32_t i;
    if (kind == 1) {
        for (i = 0; i < sizeof g_ubo_bindings / sizeof g_ubo_bindings[0]; i++)
            if (g_ubo_bindings[i] == binding)
                return 1;
        return 0;
    }
    for (i = 0; i < sizeof g_tex_slots / sizeof g_tex_slots[0]; i++)
        if (binding == (kind == 2 ? RHI_VK_TEXTURE_BASE : RHI_VK_SAMPLER_BASE) + g_tex_slots[i])
            return 1;
    return 0;
}

/* The pipeline cache, kept between runs beside the shader cache
 * (rhi_shader_cache.c). Pipelines are built on first use of each draw-state
 * combination, and each build is a driver compile -- a hitch the shader
 * cache does not remove. The driver keys the cache's entries by the shaders'
 * contents, so it is valid across runs on the same device and driver; the
 * header is checked against this device first and a mismatch starts empty. */
#define PIPELINE_CACHE_DIR  "vulkan-pipelines"
#define PIPELINE_CACHE_FILE "pipelines.bin"

static void *pcache_load(size_t *bytes)
{
    char path[1024];
    FILE *f;
    long n;
    unsigned char *data = NULL;

    *bytes = 0;
    if (!rhi_cache_file_path(PIPELINE_CACHE_DIR, PIPELINE_CACHE_FILE, path, sizeof path))
        return NULL;
    f = fopen(path, "rb");
    if (!f)
        return NULL;
    if (fseek(f, 0, SEEK_END) == 0 && (n = ftell(f)) >= 32 && n < 256L * 1024 * 1024 &&
        fseek(f, 0, SEEK_SET) == 0 && (data = malloc((size_t)n)) != NULL &&
        fread(data, 1, (size_t)n, f) == (size_t)n) {
        uint32_t hsize, hver, vendor, device;

        memcpy(&hsize, data + 0, 4);
        memcpy(&hver, data + 4, 4);
        memcpy(&vendor, data + 8, 4);
        memcpy(&device, data + 12, 4);
        if (hsize >= 32 && hver == VK_PIPELINE_CACHE_HEADER_VERSION_ONE &&
            vendor == V.props.vendorID && device == V.props.deviceID &&
            memcmp(data + 16, V.props.pipelineCacheUUID, VK_UUID_SIZE) == 0) {
            *bytes = (size_t)n;
        } else {
            fprintf(stderr, "[RHI] vulkan: pipeline cache on disk is for another "
                    "device or driver; starting empty\n");
            free(data);
            data = NULL;
        }
    }
    fclose(f);
    if (data)
        fprintf(stderr, "[RHI] vulkan: pipeline cache loaded (%zu bytes)\n", *bytes);
    return data;
}

#ifdef __ANDROID__
/* Keep the Vulkan calls on the renderer. A single worker owns only an
 * immutable copy and its path. Never queue a second copy behind slow I/O.
 * The renderer joins the writer before shutdown's final synchronous save. */
static struct {
    pthread_t thread;
    int started, done;
    char path[1024];
    void *data;
    size_t bytes;
} cache_job;

static void *pcache_writer(void *unused)
{
    (void)unused;
    double start = stats_now_ms();
    int ok = rhi_cache_file_write(cache_job.path, cache_job.data, cache_job.bytes);
    double ms = stats_now_ms() - start;
    free(cache_job.data);
    if (!ok || ms >= 4.0)
        fprintf(stderr, "[RHI] Vulkan cache worker: %zu bytes in %.2f ms%s\n",
                cache_job.bytes, ms, ok ? "" : " (write failed)");
    __atomic_store_n(&cache_job.done, 1, __ATOMIC_RELEASE);
    return NULL;
}

static int pcache_idle(int drain)
{
    if (!cache_job.started)
        return 1;
    if (!drain && !__atomic_load_n(&cache_job.done, __ATOMIC_ACQUIRE))
        return 0;
    pthread_join(cache_job.thread, NULL);
    cache_job.started = 0;
    return 1;
}

static void pcache_enqueue(const char *path, void *data, size_t bytes)
{
    snprintf(cache_job.path, sizeof cache_job.path, "%s", path);
    cache_job.data = data;
    cache_job.bytes = bytes;
    __atomic_store_n(&cache_job.done, 0, __ATOMIC_RELAXED);
    cache_job.started = pthread_create(&cache_job.thread, NULL, pcache_writer, NULL) == 0;
    if (!cache_job.started)
        free(data);                    /* the next checkpoint can try again */
}
#endif

static void pcache_save(int final)
{
    char path[1024];
    size_t n = 0;
    void *data;

#ifdef __ANDROID__
    if (!pcache_idle(final))
        return;
#else
    (void)final;
#endif
    if (!V.pcache || !rhi_cache_file_path(PIPELINE_CACHE_DIR, PIPELINE_CACHE_FILE,
                                          path, sizeof path))
        return;
    if (vkGetPipelineCacheData(V.dev, V.pcache, &n, NULL) != VK_SUCCESS || !n)
        return;
    data = malloc(n);
    if (!data)
        return;
    if (vkGetPipelineCacheData(V.dev, V.pcache, &n, data) != VK_SUCCESS) {
        free(data);
        return;
    }
#ifdef __ANDROID__
    if (!final) {
        pcache_enqueue(path, data, n);
        if (cache_job.started)
            V.checkpoint_pipes = V.npipes;
        return;
    }
#endif
    rhi_cache_file_write(path, data, n);
    free(data);
}

/* XR can leave through _exit. Keep checkpoints, but coalesce pipeline
 * bursts and only take the driver snapshot on the virtual screen. */
void rhi_vulkan_cache_checkpoint(void)
{
    rhi_thread_sync();
    if (V.dev && V.npipes > V.checkpoint_pipes)
        pcache_save(0);
}

static int create_layouts(void)
{
    VkDescriptorSetLayoutBinding b[32];
    VkDescriptorSetLayoutCreateInfo ci = { VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO };
    VkPipelineLayoutCreateInfo lci = { VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO };
    VkPipelineCacheCreateInfo pci = { VK_STRUCTURE_TYPE_PIPELINE_CACHE_CREATE_INFO };
    uint32_t n = 0, i;

    /* Push descriptors were the first way: every draw pushed its whole set,
     * and the Quest's driver allocates for each push (about 5% of the
     * render thread in a profile). Now a set is made once a frame for each
     * set of textures, samplers and constant buffer chunks, and the
     * constants' place in the ring is a dynamic offset. */
    V.use_sets = !env_on("RECOMP_VK_PUSH_DESCRIPTORS") &&
                 V.props.limits.maxDescriptorSetUniformBuffersDynamic >=
                     sizeof g_ubo_bindings / sizeof g_ubo_bindings[0];
    fprintf(stderr, "[RHI] vulkan: descriptors %s\n",
            V.use_sets ? "in sets cached for the frame" : "pushed with each draw");
    memset(b, 0, sizeof b);
    for (i = 0; i < sizeof g_ubo_bindings / sizeof g_ubo_bindings[0]; i++, n++) {
        b[n].binding = g_ubo_bindings[i];
        b[n].descriptorType = V.use_sets ? VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC
                                         : VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
    }
    for (i = 0; i < sizeof g_tex_slots / sizeof g_tex_slots[0]; i++) {
        b[n].binding = RHI_VK_TEXTURE_BASE + g_tex_slots[i];
        b[n++].descriptorType = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE;
        b[n].binding = RHI_VK_SAMPLER_BASE + g_tex_slots[i];
        b[n++].descriptorType = VK_DESCRIPTOR_TYPE_SAMPLER;
    }
    for (i = 0; i < n; i++) {
        b[i].descriptorCount = 1;
        b[i].stageFlags = VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT;
    }
    ci.flags = V.use_sets ? 0 : VK_DESCRIPTOR_SET_LAYOUT_CREATE_PUSH_DESCRIPTOR_BIT_KHR;
    ci.bindingCount = n;
    ci.pBindings = b;
    VKCHECK(vkCreateDescriptorSetLayout(V.dev, &ci, NULL, &V.set_layout), "descriptor set layout");
    lci.setLayoutCount = 1;
    lci.pSetLayouts = &V.set_layout;
    VKCHECK(vkCreatePipelineLayout(V.dev, &lci, NULL, &V.pipe_layout), "pipeline layout");
    {
        size_t initial = 0;
        void *data = pcache_load(&initial);
        VkResult r;

        pci.initialDataSize = initial;
        pci.pInitialData = data;
        r = vkCreatePipelineCache(V.dev, &pci, NULL, &V.pcache);
        if (r != VK_SUCCESS && data) {
            /* The driver refused what it wrote last time: start empty. */
            pci.initialDataSize = 0;
            pci.pInitialData = NULL;
            r = vkCreatePipelineCache(V.dev, &pci, NULL, &V.pcache);
        }
        free(data);
        VKCHECK(r, "pipeline cache");
    }
    return 0;
}

static int create_frames(void)
{
    VkSemaphoreTypeCreateInfo tci = { VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO };
    VkSemaphoreCreateInfo sci = { VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO };
    uint32_t i;

    tci.semaphoreType = VK_SEMAPHORE_TYPE_TIMELINE;
    sci.pNext = &tci;
    VKCHECK(vkCreateSemaphore(V.dev, &sci, NULL, &V.timeline), "timeline semaphore");
    sci.pNext = NULL;
    for (i = 0; i < FRAMES; i++) {
        VkCommandPoolCreateInfo pci = { VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO };
        VkCommandBufferAllocateInfo ai = { VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO };
        pci.flags = VK_COMMAND_POOL_CREATE_TRANSIENT_BIT;
        pci.queueFamilyIndex = V.qfamily;
        VKCHECK(vkCreateCommandPool(V.dev, &pci, NULL, &V.frames[i].pool), "command pool");
        ai.commandPool = V.frames[i].pool;
        ai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
        ai.commandBufferCount = V.vk11 ? 3 : 1;
        VKCHECK(vkAllocateCommandBuffers(V.dev, &ai, V.frames[i].part), "command buffer");
        V.frames[i].cmd = V.frames[i].part[0];
        ai.level = V.vk11 ? VK_COMMAND_BUFFER_LEVEL_PRIMARY : VK_COMMAND_BUFFER_LEVEL_SECONDARY;
        ai.commandBufferCount = 2;
        if (vkAllocateCommandBuffers(V.dev, &ai, V.frames[i].side) != VK_SUCCESS)
            V.frames[i].side[0] = V.frames[i].side[1] = VK_NULL_HANDLE;   /* no side list */
        VKCHECK(vkCreateSemaphore(V.dev, &sci, NULL, &V.frames[i].acquire), "semaphore");
    }
    if (V.feat_query_reset) {
        VkQueryPoolCreateInfo qci = { VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO };
        qci.queryType = VK_QUERY_TYPE_OCCLUSION;
        qci.queryCount = OCCL_QUERIES;
        if (vkCreateQueryPool(V.dev, &qci, NULL, &V.occl_pool) == VK_SUCCESS)
            vkResetQueryPool(V.dev, V.occl_pool, 0, OCCL_QUERIES);
        else
            V.occl_pool = VK_NULL_HANDLE;
    }
    if (!V.occl_pool)
        fprintf(stderr, "[RHI] vulkan: no host query reset on %s; visibility tests are not "
                        "counted\n", V.props.deviceName);
    {
        /* GPU time a submission (the pass count's line), where the queue
         * keeps timestamps. */
        VkQueueFamilyProperties q[16];
        uint32_t nq = 16;
        vkGetPhysicalDeviceQueueFamilyProperties(V.pd, &nq, q);
        if (V.qfamily < nq && q[V.qfamily].timestampValidBits && V.props.limits.timestampPeriod > 0.0f) {
            VkQueryPoolCreateInfo tci = { VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO };
            tci.queryType = VK_QUERY_TYPE_TIMESTAMP;
            tci.queryCount = FRAMES * TS_SLOT;
            if (vkCreateQueryPool(V.dev, &tci, NULL, &V.ts_pool) != VK_SUCCESS)
                V.ts_pool = VK_NULL_HANDLE;
            V.ts_period = V.props.limits.timestampPeriod;
        }
    }
    return 0;
}

static RhiImage *v_image_create(const RhiImageDesc *d, const RhiSubresourceData *initial);
static RhiView  *v_view_create(RhiImage *img, uint32_t kind, const RhiViewDesc *d);
static void      v_image_destroy(RhiImage *img);
static void      v_view_destroy(RhiView *v);

static int create_dummies(void)
{
    static const uint8_t zero[4 * 6 * 4] = { 0 };
    RhiSubresourceData sd[6];
    RhiImageDesc d;
    VkSamplerCreateInfo si = { VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO };
    uint8_t *p;
    int k;

    for (k = 0; k < 6; k++) {
        sd[k].data = zero;
        sd[k].row_pitch = 4;
        sd[k].slice_pitch = 4;
    }
    for (k = 0; k < 5; k++) {
        memset(&d, 0, sizeof d);
        d.type = k == 3 ? RHI_IMAGE_3D : RHI_IMAGE_2D;
        d.width = d.height = 1;
        d.depth = k == 1 ? 2 : k == 2 ? 6 : 1;
        d.mip_levels = 1;
        d.format = RHI_FORMAT_R8G8B8A8_UNORM;
        d.samples = k == 4 ? 4 : 1;
        d.bind = RHI_BIND_SAMPLED | (k == 4 ? RHI_BIND_RENDER_TARGET : 0);
        d.cube = k == 2;
        V.dummy_img[k] = v_image_create(&d, k == 4 ? NULL : sd);
        if (!V.dummy_img[k])
            continue;
        {
            RhiViewDesc vd;
            memset(&vd, 0, sizeof vd);
            vd.dim = k == 0 ? RHI_VIEW_DIM_2D : k == 1 ? RHI_VIEW_DIM_2D_ARRAY :
                     k == 2 ? RHI_VIEW_DIM_CUBE : k == 3 ? RHI_VIEW_DIM_3D : RHI_VIEW_DIM_2D_MS;
            vd.mip_count = 1;
            vd.layer_count = d.depth;
            V.dummy_view[k] = v_view_create(V.dummy_img[k], RHI_VIEW_SAMPLED, &vd);
        }
    }
    if (!host_buffer(65536, VK_BUFFER_USAGE_VERTEX_BUFFER_BIT | VK_BUFFER_USAGE_INDEX_BUFFER_BIT |
                            VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT, 0, &V.zero_b, &V.zero_a, &p))
        return -1;
    memset(p, 0, 65536);
    vmaFlushAllocation(V.vma, V.zero_a, 0, VK_WHOLE_SIZE);
    /* D3D11's default sampler: linear, clamped. */
    si.magFilter = si.minFilter = VK_FILTER_LINEAR;
    si.mipmapMode = VK_SAMPLER_MIPMAP_MODE_LINEAR;
    si.addressModeU = si.addressModeV = si.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    si.maxLod = VK_LOD_CLAMP_NONE;
    VKCHECK(vkCreateSampler(V.dev, &si, NULL, &V.default_sampler), "sampler");
    return 0;
}

/* The Vulkan loader. RECOMP_VULKAN_LIBRARY names one outright; on Apple a
 * loader shipped beside the executable, or in an app bundle's Frameworks
 * folder, comes next, because dlopen does not look there by itself; then
 * volk's own search (libvulkan.dylib, libvulkan.1.dylib, /usr/local/lib,
 * libMoltenVK.dylib, ...), which finds a Vulkan SDK installed system-wide.
 * A loader finds its drivers through its ICD manifests: a bundle ships
 * MoltenVK_icd.json under Contents/Resources/vulkan/icd.d, and in
 * development VK_ICD_FILENAMES / VK_DRIVER_FILES points at a manifest. */
static int load_vulkan(void)
{
#if !defined(_WIN32)
    static const char *const beside[] = {
#if defined(__APPLE__)
        "libvulkan.1.dylib", "../Frameworks/libvulkan.1.dylib",
#else
        "libvulkan.so.1",
#endif
    };
    const char *named = getenv("RECOMP_VULKAN_LIBRARY");
    char path[1200];
    void *m = NULL;
    size_t i;

    if (named && *named && !(m = dlopen(named, RTLD_NOW | RTLD_LOCAL)))
        fprintf(stderr, "[RHI] vulkan: RECOMP_VULKAN_LIBRARY=%s: %s\n", named, dlerror());
    for (i = 0; !m && i < sizeof beside / sizeof beside[0]; i++) {
        char dir[1024];
        char *slash;
#if defined(__APPLE__)
        uint32_t size = sizeof dir;
        if (_NSGetExecutablePath(dir, &size) != 0)
            break;
#else
        ssize_t len = readlink("/proc/self/exe", dir, sizeof dir - 1);
        if (len <= 0)
            break;
        dir[len] = 0;
#endif
        if (!(slash = strrchr(dir, '/')))
            break;
        slash[1] = 0;
        snprintf(path, sizeof path, "%s%s", dir, beside[i]);
        m = dlopen(path, RTLD_NOW | RTLD_LOCAL);
#if defined(__APPLE__)
        /* An app bundle's own loader (scripts/make_macos_app.py): its driver
         * is the MoltenVK in the bundle, named by the manifest in
         * Contents/Resources/vulkan/icd.d. The loader would also add every
         * manifest installed system-wide (a Vulkan SDK's MoltenVK and
         * KosmicKrisp), and a second MoltenVK in the process duplicates its
         * Objective-C classes ("implemented in both ... mysterious
         * crashes"). So the bundle's manifest only, unless the person
         * running it chose drivers themselves.
         *
         * An environment variable, not VK_LUNARG_direct_driver_loading: that
         * extension only governs vkCreateInstance, and the loader already
         * opens every manifest's driver earlier, to answer
         * vkEnumerateInstanceExtensionProperties -- which is where the
         * second MoltenVK would get in. Set once, before any Vulkan call.
         *
         * A loader beside the executable -- a self-building release puts one
         * there (tools/builder, the release's runtime/) -- has its manifest
         * beside it too, in vulkan/icd.d, for the same reason. */
        if (m && !getenv("VK_DRIVER_FILES") && !getenv("VK_ICD_FILENAMES")) {
            char icd[1200];
            snprintf(icd, sizeof icd, "%s%svulkan/icd.d/MoltenVK_icd.json", dir,
                     strstr(beside[i], "Frameworks") ? "../Resources/" : "");
            if (access(icd, R_OK) == 0)
                setenv("VK_DRIVER_FILES", icd, 1);
        }
#endif
    }
    if (m) {
        PFN_vkGetInstanceProcAddr gipa = (PFN_vkGetInstanceProcAddr)dlsym(m, "vkGetInstanceProcAddr");
        if (gipa) {
            volkInitializeCustom(gipa);
            return 0;
        }
    }
    if (volkInitialize() == VK_SUCCESS)
        return 0;
    /* Last, an SDK that was unpacked rather than installed: its loader is
     * in $VULKAN_SDK/lib. Its drivers then come from VK_DRIVER_FILES (the
     * SDK's setup-env.sh sets it), since that loader's own search paths do
     * not include the SDK. */
    if (getenv("VULKAN_SDK")) {
        snprintf(path, sizeof path, "%s/lib/%s", getenv("VULKAN_SDK"), beside[0]);
        if ((m = dlopen(path, RTLD_NOW | RTLD_LOCAL)) != NULL) {
            PFN_vkGetInstanceProcAddr gipa =
                (PFN_vkGetInstanceProcAddr)dlsym(m, "vkGetInstanceProcAddr");
            if (gipa) {
                volkInitializeCustom(gipa);
                return 0;
            }
        }
    }
    return -1;
#else
    return volkInitialize() == VK_SUCCESS ? 0 : -1;
#endif
}

static int v_device_create(const RhiDeviceDesc *dd)
{
    VkSurfaceFormatKHR formats[64];
    uint32_t nf = 64, i;

    if (load_vulkan() != 0) {
        fprintf(stderr, "[RHI] vulkan: no Vulkan loader on this machine\n");
        return -1;
    }
    memset(&V, 0, sizeof V);
    memset(&SC, 0, sizeof SC);
    V.sample_mask = 0xFFFFFFFFu;
    V.topology = RHI_TOPOLOGY_TRIANGLES;
    if (create_instance(dd->debug || env_on("RECOMP_VK_VALIDATION"), dd->window) != 0)
        return -1;
    if (g_xr_set) {
        /* The headset is the display: no surface (rhi_vulkan_xr.h). */
    } else if (!dd->window) {
        VkHeadlessSurfaceCreateInfoEXT hci = { VK_STRUCTURE_TYPE_HEADLESS_SURFACE_CREATE_INFO_EXT };
        VKCHECK(vkCreateHeadlessSurfaceEXT(V.instance, &hci, NULL, &V.surface), "headless surface");
    } else {
#if defined(_WIN32)
        VkWin32SurfaceCreateInfoKHR wci = { VK_STRUCTURE_TYPE_WIN32_SURFACE_CREATE_INFO_KHR };
        wci.hinstance = GetModuleHandleA(NULL);
        wci.hwnd = (HWND)dd->window;
        VKCHECK(vkCreateWin32SurfaceKHR(V.instance, &wci, NULL, &V.surface), "window surface");
#elif defined(VK_USE_PLATFORM_METAL_EXT)
        /* The window's owner made the layer on the main thread (AppKit's
         * rule); the surface only retains it, so this may be any thread. */
        VkMetalSurfaceCreateInfoEXT mci = { VK_STRUCTURE_TYPE_METAL_SURFACE_CREATE_INFO_EXT };
        mci.pLayer = (const CAMetalLayer *)dd->window;
        VKCHECK(vkCreateMetalSurfaceEXT(V.instance, &mci, NULL, &V.surface), "window surface");
#elif !defined(__APPLE__)
        const RhiNativeWindow *nw = (const RhiNativeWindow *)dd->window;
        fprintf(stderr, "[RHI] vulkan: presenting to a%s window\n",
                nw->kind == RHI_NATIVE_X11 ? "n X11" :
                nw->kind == RHI_NATIVE_ANDROID ? "n Android" : " Wayland");
        VKCHECK(create_native_surface(nw), "window surface");
#else
        fprintf(stderr, "[RHI] vulkan: no window surface on this platform yet\n");
        return -1;
#endif
    }
    V.nframes = g_xr_set ? FRAMES : FRAMES_WINDOW;
    if (g_xr_set) {
        const char *v = getenv("RECOMP_VK_XR_FRAMES");
        if (v && atoi(v) >= 2 && atoi(v) <= FRAMES)
            V.nframes = (uint32_t)atoi(v);
    }
    if (pick_physical_device() != 0 || create_device() != 0 || create_allocator() != 0 ||
        create_layouts() != 0 || create_frames() != 0)
        return -1;

    if (g_xr_set)
        g_xr.device_ready(g_xr.ctx, V.instance, V.pd, V.dev, V.qfamily, 0);

    /* R8G8B8A8 like the D3D11 swap chain when the surface has it, so a
     * presented frame reads back the same way under both. */
    SC.format = VK_FORMAT_UNDEFINED;
    if (g_xr_set)
        nf = 0;
    else
        vkGetPhysicalDeviceSurfaceFormatsKHR(V.pd, V.surface, &nf, formats);
    for (i = 0; i < nf; i++)
        if (formats[i].format == VK_FORMAT_R8G8B8A8_UNORM &&
            formats[i].colorSpace == VK_COLOR_SPACE_SRGB_NONLINEAR_KHR)
            SC.format = VK_FORMAT_R8G8B8A8_UNORM;
    if (!SC.format)
        for (i = 0; i < nf; i++)
            if (formats[i].format == VK_FORMAT_B8G8R8A8_UNORM)
                SC.format = VK_FORMAT_B8G8R8A8_UNORM;
    if (!SC.format && nf)
        SC.format = formats[0].format;
    if (!SC.format)
        SC.format = VK_FORMAT_R8G8B8A8_UNORM;
    SC.interval = 0;
    SC.mode = choose_mode(0);
    SC.proxy_image.swapchain = 1;
    SC.proxy_image.refs = 1 << 30;
    SC.proxy_image.desc.type = RHI_IMAGE_2D;
    SC.proxy_image.desc.depth = 1;
    SC.proxy_image.desc.mip_levels = 1;
    SC.proxy_image.desc.samples = 1;
    SC.proxy_image.desc.format = SC.format == VK_FORMAT_B8G8R8A8_UNORM ? RHI_FORMAT_B8G8R8A8_UNORM
                                                                       : RHI_FORMAT_R8G8B8A8_UNORM;
    SC.proxy_image.desc.bind = RHI_BIND_RENDER_TARGET;
    SC.proxy_image.aspect = VK_IMAGE_ASPECT_COLOR_BIT;
    SC.proxy_view.kind = RHI_VIEW_RENDER_TARGET;
    SC.proxy_view.image = &SC.proxy_image;
    SC.proxy_view.swapchain = 1;
    SC.proxy_view.type = VK_IMAGE_VIEW_TYPE_2D;
    SC.proxy_view.layers = 1;
    if (!g_xr_set && create_swapchain(dd->width, dd->height) != 0)
        return -1;
    if (create_dummies() != 0)
        return -1;
    fprintf(stderr, "[RHI] vulkan: %s, Vulkan %u.%u, present mode %s%s, depth %s%s\n",
            V.props.deviceName, VK_API_VERSION_MAJOR(V.props.apiVersion),
            VK_API_VERSION_MINOR(V.props.apiVersion), mode_name(SC.mode),
            SC.mode == VK_PRESENT_MODE_FIFO_KHR ? " (blocks: the Burnout 2 throttle)" : "",
            V.depth24 == VK_FORMAT_D24_UNORM_S8_UINT ? "D24S8" : "D32S8",
            V.validation ? ", validation on" : "");
    return 0;
}

static void v_device_destroy(void)
{
    uint32_t i, k;

    if (!V.dev)
        return;
    if (V.recording)
        submit(VK_NULL_HANDLE);
    vkDeviceWaitIdle(V.dev);
    for (k = 0; k < 5; k++) {
        if (V.dummy_view[k]) v_view_destroy(V.dummy_view[k]);
        if (V.dummy_img[k]) v_image_destroy(V.dummy_img[k]);
    }
    for (i = 0; i < V.ntrash; i++)      /* the queue is idle: all of it can go */
        destroy_now(&V.trash[i]);
    free(V.trash);
    for (i = 0; i < V.pipe_cap; i++)
        if (V.pipes && V.pipes[i]) {
            vkDestroyPipeline(V.dev, V.pipes[i]->pipe, NULL);
            free(V.pipes[i]);
        }
    free(V.pipes);
    rp_destroy_all();
    for (i = 0; i < FRAMES; i++) {
        Frame *f = &V.frames[i];
        for (k = 0; k < f->ring.n; k++)
            vmaDestroyBuffer(V.vma, f->ring.c[k].b, f->ring.c[k].a);
        free(f->ring.c);
        for (k = 0; k < f->ds.npool; k++)
            vkDestroyDescriptorPool(V.dev, f->ds.pool[k], NULL);
        free(f->ds.pool);
        free(f->ds.e);
        free(f->ds.key);
        vkDestroySemaphore(V.dev, f->acquire, NULL);
        vkDestroyCommandPool(V.dev, f->pool, NULL);
    }
    if (V.read_b) vmaDestroyBuffer(V.vma, V.read_b, V.read_a);
    if (V.zero_b) vmaDestroyBuffer(V.vma, V.zero_b, V.zero_a);
    vkDestroySampler(V.dev, V.default_sampler, NULL);
    destroy_swapchain_views();
    if (SC.sc) vkDestroySwapchainKHR(V.dev, SC.sc, NULL);
    vkDestroySemaphore(V.dev, V.timeline, NULL);
    if (V.occl_pool) vkDestroyQueryPool(V.dev, V.occl_pool, NULL);
    pcache_save(1);
    vkDestroyPipelineCache(V.dev, V.pcache, NULL);
    vkDestroyPipelineLayout(V.dev, V.pipe_layout, NULL);
    vkDestroyDescriptorSetLayout(V.dev, V.set_layout, NULL);
    vmaDestroyAllocator(V.vma);
    vkDestroyDevice(V.dev, NULL);
    vkDestroySurfaceKHR(V.instance, V.surface, NULL);
#if defined(__ANDROID__)
    if (V.awin)
        ANativeWindow_release(V.awin);
    V.awin = NULL;
    V.native = NULL;
#endif
    if (V.messenger) vkDestroyDebugUtilsMessengerEXT(V.instance, V.messenger, NULL);
    vkDestroyInstance(V.instance, NULL);
    memset(&V, 0, sizeof V);
    memset(&SC, 0, sizeof SC);
}

static int v_device_ready(void)
{
    return V.dev != VK_NULL_HANDLE;
}

#if defined(__ANDROID__)
/* Follows the activity's window (RhiNativeWindow.current): when the app is
 * paused the window is destroyed and the swap chain and surface go with it,
 * and frames are not presented; when it resumes, a new surface and swap chain
 * are made on the new window. 1 when there is a swap chain to present to. */
static int follow_android_window(void)
{
    ANativeWindow *cur;

    if (g_xr_set)
        return 0;
    if (!V.native || !V.native->current || SC.acquired)
        return SC.sc != VK_NULL_HANDLE;
    cur = (ANativeWindow *)V.native->current((void *)V.native);
    if (cur == V.awin) {
        if (cur)
            ANativeWindow_release(cur);
        return SC.sc != VK_NULL_HANDLE;
    }
    {
        int h = rhi_wait_begin();
        vkDeviceWaitIdle(V.dev);
        rhi_wait_end(h);
    }
    update_completed();
    destroy_swapchain_views();
    if (SC.sc)
        vkDestroySwapchainKHR(V.dev, SC.sc, NULL);
    SC.sc = VK_NULL_HANDLE;
    SC.stale = 0;
    if (V.surface)
        vkDestroySurfaceKHR(V.instance, V.surface, NULL);
    V.surface = VK_NULL_HANDLE;
    if (V.awin)
        ANativeWindow_release(V.awin);
    V.awin = NULL;
    if (!cur) {
        fprintf(stderr, "[RHI] vulkan: the window is gone (app in the background); not presenting\n");
        return 0;
    }
    {
        VkAndroidSurfaceCreateInfoKHR aci = { VK_STRUCTURE_TYPE_ANDROID_SURFACE_CREATE_INFO_KHR };
        PFN_vkCreateAndroidSurfaceKHR create = (PFN_vkCreateAndroidSurfaceKHR)
            vkGetInstanceProcAddr(V.instance, "vkCreateAndroidSurfaceKHR");
        VkBool32 ok = VK_FALSE;

        aci.window = cur;
        V.awin = cur;
        if (!create || create(V.instance, &aci, NULL, &V.surface) != VK_SUCCESS) {
            fprintf(stderr, "[RHI] vulkan: no surface on the new window\n");
            V.surface = VK_NULL_HANDLE;
            return 0;
        }
        vkGetPhysicalDeviceSurfaceSupportKHR(V.pd, V.qfamily, V.surface, &ok);
        if (!ok)
            fprintf(stderr, "[RHI] vulkan: the new window's surface is not presentable from this queue\n");
    }
    fprintf(stderr, "[RHI] vulkan: the window is back; new surface and swap chain\n");
    return create_swapchain(SC.extent.width, SC.extent.height) == 0;
}
#endif

static RhiView *v_swapchain_view(void)
{
#if defined(__ANDROID__)
    if (!follow_android_window())
        return NULL;
#endif
    return SC.sc ? &SC.proxy_view : NULL;
}

static int v_swapchain_resize(uint32_t w, uint32_t h)
{
    if (!SC.sc)
        return -1;
    end_rendering();
    SC.extent.width = w;
    SC.extent.height = h;
    return recreate_swapchain();
}

static void next_frame(void)
{
    pass_frame();
    V.frame_no++;
    V.fi = (V.fi + 1) % (V.nframes ? V.nframes : FRAMES_WINDOW);
    wait_serial(V.frames[V.fi].last_serial);
    V.frames[V.fi].ring.cur = 0;
    V.frames[V.fi].ring.off = 0;
    ds_reset(&V.frames[V.fi].ds);
    trash_collect();
}

static int32_t v_present(uint32_t interval)
{
    VkPresentInfoKHR pi = { VK_STRUCTURE_TYPE_PRESENT_INFO_KHR };
    VkResult r;
    uint32_t idx;

    if (!V.dev)
        return -1;
    if ((interval != 0) != (SC.interval != 0)) {
        SC.interval = interval;
        SC.mode = choose_mode(interval);
        SC.stale = 1;                   /* the next acquire recreates it */
        fprintf(stderr, "[RHI] vulkan: present interval %u, present mode %s\n",
                interval, mode_name(SC.mode));
    }
    if (!SC.acquired) {
        /* Nothing was drawn to the screen this frame: show black, as a
         * cleared DISCARD back buffer would. */
        VkClearColorValue black;
        VkImageSubresourceRange range = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
        if (!acquire()) {
            if (V.recording) {
                g_submit_present = 1;
                submit(VK_NULL_HANDLE);
                g_submit_present = 0;
            }
            next_frame();
            return 0;
        }
        end_rendering();
        memset(&black, 0, sizeof black);
        vkCmdClearColorImage(cmd(), SC.images[SC.index], VK_IMAGE_LAYOUT_GENERAL, &black, 1, &range);
    }
    end_rendering();
    idx = SC.index;
    layout_barrier(cmd(), SC.images[idx], VK_IMAGE_ASPECT_COLOR_BIT,
                   SC.layouts[idx], VK_IMAGE_LAYOUT_PRESENT_SRC_KHR);
    SC.layouts[idx] = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;
    g_submit_present = 1;
    submit(SC.done[idx]);
    g_submit_present = 0;
    pi.waitSemaphoreCount = 1;
    pi.pWaitSemaphores = &SC.done[idx];
    pi.swapchainCount = 1;
    pi.pSwapchains = &SC.sc;
    pi.pImageIndices = &idx;
    {
        int h = rhi_wait_begin();
        r = vkQueuePresentKHR(V.queue, &pi);
        rhi_wait_end(h);
    }
    if (r == VK_ERROR_OUT_OF_DATE_KHR || (r == VK_SUBOPTIMAL_KHR && !SC.unrotated))
        SC.stale = 1;
    SC.acquired = 0;
    next_frame();
    return 0;
}

static int v_image_readback(RhiImage *img, uint32_t sub, void *dst, uint32_t dst_pitch);

static int v_swapchain_readback(void *dst, uint32_t pitch, uint32_t *w, uint32_t *h)
{
    int rc;

    if (!SC.sc || !SC.acquired)
        return -1;
    if (w) *w = SC.extent.width;
    if (h) *h = SC.extent.height;
    if (!dst)
        return 0;
    rc = v_image_readback(&SC.proxy_image, 0, dst, pitch);
    if (rc == 0 && SC.format == VK_FORMAT_B8G8R8A8_UNORM) {
        uint32_t x, y;
        for (y = 0; y < SC.extent.height; y++) {
            uint8_t *p = (uint8_t *)dst + (size_t)y * pitch;
            for (x = 0; x < SC.extent.width; x++, p += 4) {
                uint8_t t = p[0];
                p[0] = p[2];
                p[2] = t;
            }
        }
    }
    return rc;
}

/* ---- buffers (section 4.6) ------------------------------------------------------------------- */

static BufVer *new_version(RhiBuffer *b)
{
    BufVer *v;
    if (b->nver == b->cap) {
        uint32_t cap = b->cap ? b->cap * 2 : 2;
        BufVer *n = realloc(b->ver, cap * sizeof *n);
        if (!n)
            return NULL;
        b->ver = n;
        b->cap = cap;
    }
    v = &b->ver[b->nver];
    memset(v, 0, sizeof *v);
    if (!host_buffer(b->desc.size, VK_BUFFER_USAGE_VERTEX_BUFFER_BIT | VK_BUFFER_USAGE_INDEX_BUFFER_BIT |
                                       VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                     0, &v->b, &v->a, &v->p))
        return NULL;
    b->cur = b->nver++;
    return v;
}

/* A version the GPU has finished with, for new contents. */
static BufVer *rename_buffer(RhiBuffer *b)
{
    uint32_t i;
    if (b->nver && b->ver[b->cur].used <= V.completed)
        return &b->ver[b->cur];
    for (i = 0; i < b->nver; i++)
        if (b->ver[i].used <= V.completed) {
            b->cur = i;
            return &b->ver[i];
        }
    return new_version(b);
}

static RhiBuffer *v_buffer_create(const RhiBufferDesc *d, const void *initial)
{
    RhiBuffer *b = calloc(1, sizeof *b);

    if (!b)
        return NULL;
    b->desc = *d;
    b->uniform = (d->bind & RHI_BIND_UNIFORM) != 0;
    if (b->uniform) {
        b->shadow = calloc(1, d->size ? d->size : 16);
        if (!b->shadow) {
            free(b);
            return NULL;
        }
        if (initial)
            memcpy(b->shadow, initial, d->size);
        b->dirty = 1;
        return b;
    }
    if (!new_version(b)) {
        free(b);
        return NULL;
    }
    if (initial) {
        memcpy(b->ver[0].p, initial, d->size);
        vmaFlushAllocation(V.vma, b->ver[0].a, 0, VK_WHOLE_SIZE);
    }
    return b;
}

static void v_buffer_destroy(RhiBuffer *b)
{
    uint32_t i;
    for (i = 0; i < b->nver; i++)
        trash(T_BUFFER, (uint64_t)b->ver[i].b, b->ver[i].a);
    for (i = 0; i < MAX_VB; i++)
        if (V.vb[i].b == b)
            V.vb[i].b = NULL;
    if (V.ib == b)
        V.ib = NULL;
    for (i = 0; i < MAX_UBO; i++) {
        if (V.ubo[0][i] == b) V.ubo[0][i] = NULL;
        if (V.ubo[1][i] == b) V.ubo[1][i] = NULL;
    }
    free(b->ver);
    free(b->shadow);
    free(b);
}

static void *v_buffer_map(RhiBuffer *b, uint32_t mode)
{
    BufVer *v;
    if (b->uniform)
        return b->shadow;
    if (mode == RHI_MAP_WRITE_NO_OVERWRITE && b->nver)
        return b->ver[b->cur].p;
    v = rename_buffer(b);
    return v ? v->p : NULL;
}

static void v_buffer_unmap(RhiBuffer *b)
{
    if (b->uniform)
        b->dirty = 1;
    else if (b->nver)
        vmaFlushAllocation(V.vma, b->ver[b->cur].a, 0, VK_WHOLE_SIZE);
}

static void v_buffer_update(RhiBuffer *b, const void *data)
{
    void *p = v_buffer_map(b, RHI_MAP_WRITE_DISCARD);
    if (p) {
        memcpy(p, data, b->desc.size);
        v_buffer_unmap(b);
    }
}

/* ---- images --------------------------------------------------------------------------------- */

static void clear_image(RhiImage *img, uint32_t base_mip, uint32_t mips, uint32_t base_layer,
                        uint32_t layers, VkImageAspectFlags aspect, const float *rgba,
                        float z, uint32_t s);
static void v_image_update(RhiImage *img, uint32_t sub, const RhiBox *box,
                           const void *data, uint32_t row_pitch, uint32_t slice_pitch);

static RhiImage *v_image_create(const RhiImageDesc *d, const RhiSubresourceData *initial)
{
    VkImageCreateInfo ci = { VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO };
    VmaAllocationCreateInfo ai;
    RhiImage *img;
    VkFormat f = vk_format(d->format);
    int target = (d->bind & (RHI_BIND_RENDER_TARGET | RHI_BIND_DEPTH)) != 0;

    if (f == VK_FORMAT_UNDEFINED) {
        fprintf(stderr, "[RHI] vulkan: no Vulkan format for DXGI format %u\n", (unsigned)d->format);
        return NULL;
    }
    img = calloc(1, sizeof *img);
    if (!img)
        return NULL;
    img->desc = *d;
    if (!img->desc.mip_levels) img->desc.mip_levels = 1;
    if (!img->desc.depth) img->desc.depth = 1;
    if (!img->desc.samples) img->desc.samples = 1;
    img->refs = 1;
    img->format = f;
    img->aspect = aspect_of(f);
    img->steady = target ? VK_IMAGE_LAYOUT_GENERAL : VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;

    ci.imageType = d->type == RHI_IMAGE_3D ? VK_IMAGE_TYPE_3D : VK_IMAGE_TYPE_2D;
    ci.format = f;
    ci.extent.width = d->width ? d->width : 1;
    ci.extent.height = d->height ? d->height : 1;
    ci.extent.depth = d->type == RHI_IMAGE_3D ? img->desc.depth : 1;
    ci.mipLevels = img->desc.mip_levels;
    ci.arrayLayers = d->type == RHI_IMAGE_3D ? 1 : img->desc.depth;
    ci.samples = (VkSampleCountFlagBits)img->desc.samples;
    ci.tiling = VK_IMAGE_TILING_OPTIMAL;
    ci.usage = VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    if (d->bind & RHI_BIND_SAMPLED)       ci.usage |= VK_IMAGE_USAGE_SAMPLED_BIT;
    if (d->bind & RHI_BIND_RENDER_TARGET) ci.usage |= VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
    if (d->bind & RHI_BIND_DEPTH)         ci.usage |= VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT;
    if (!(ci.usage & (VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT |
                      VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT)))
        ci.usage |= VK_IMAGE_USAGE_SAMPLED_BIT;
    if (d->cube)
        ci.flags |= VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT;
    img->desc.render_samples = 0;
    if (d->render_samples > 1 && V.feat_msrtss && target && img->desc.samples == 1 &&
        d->type != RHI_IMAGE_3D) {
        /* Drawn as if multisampled: only where the format can be, with the
         * flag that allows it. */
        VkPhysicalDeviceImageFormatInfo2 fi = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_IMAGE_FORMAT_INFO_2 };
        VkImageFormatProperties2 fp = { VK_STRUCTURE_TYPE_IMAGE_FORMAT_PROPERTIES_2 };
        fi.format = f;
        fi.type = VK_IMAGE_TYPE_2D;
        fi.tiling = VK_IMAGE_TILING_OPTIMAL;
        fi.usage = ci.usage;
        fi.flags = ci.flags | VK_IMAGE_CREATE_MULTISAMPLED_RENDER_TO_SINGLE_SAMPLED_BIT_EXT;
        if (vkGetPhysicalDeviceImageFormatProperties2(V.pd, &fi, &fp) == VK_SUCCESS &&
            (fp.imageFormatProperties.sampleCounts & d->render_samples)) {
            ci.flags = fi.flags;
            img->msrtss = d->render_samples;
            img->desc.render_samples = d->render_samples;
        } else {
            fprintf(stderr, "[RHI] vulkan: format %u cannot be drawn with %u samples into one; "
                            "drawn without\n", (unsigned)d->format, d->render_samples);
        }
    }
    ci.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    ci.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    memset(&ai, 0, sizeof ai);
    ai.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE;
    if (vmaCreateImage(V.vma, &ci, &ai, &img->image, &img->alloc, NULL) != VK_SUCCESS) {
        fprintf(stderr, "[RHI] vulkan: image %ux%ux%u format %u could not be made\n",
                ci.extent.width, ci.extent.height, ci.arrayLayers, (unsigned)d->format);
        free(img);
        return NULL;
    }
    end_rendering();
    layout_barrier(cmd(), img->image, img->aspect, VK_IMAGE_LAYOUT_UNDEFINED, img->steady);
    img->layout = img->steady;
    if (target) {
        /* Drivers hand D3D11 zeroed targets; do the same, so a frame that
         * reads a target before writing it reads the same either way. */
        static const float zero[4] = { 0 };
        clear_image(img, 0, img->desc.mip_levels, 0, ci.arrayLayers, img->aspect, zero, 0.0f, 0);
    } else {
        full_barrier(cmd());
    }
    if (initial) {
        uint32_t n = img->desc.mip_levels * (d->type == RHI_IMAGE_3D ? 1 : img->desc.depth), i;
        for (i = 0; i < n; i++)
            if (initial[i].data)
                v_image_update(img, i, NULL, initial[i].data, initial[i].row_pitch,
                               initial[i].slice_pitch);
    }
    if (trace_on())
        fprintf(stderr, "[VKTRACE] image %p %ux%ux%u mips %u fmt %u samples %u bind 0x%X%s\n",
                (void *)img, d->width, d->height, img->desc.depth, img->desc.mip_levels,
                (unsigned)d->format, img->desc.samples, d->bind, d->cube ? " cube" : "");
    return img;
}

static RhiImage *v_image_retain(RhiImage *img)
{
    img->refs++;
    return img;
}

static void v_image_destroy(RhiImage *img)
{
    if (img->swapchain || --img->refs > 0)
        return;
    if (!img->external)
        trash(T_IMAGE, (uint64_t)img->image, img->alloc);
    free(img);
}

/* Dynamic resolution: draws to the image's first mip are drawn within its
 * top-left w x h (render areas, in-scope clears, scissors); 0 or the whole
 * size for all of it. Between scopes: one already open keeps its area. */
static void v_image_set_render_extent(RhiImage *img, uint32_t w, uint32_t h)
{
    if (!img)
        return;
    img->area_w = w && w < img->desc.width ? w : 0;
    img->area_h = h && h < img->desc.height ? h : 0;
}

static void v_image_get_desc(const RhiImage *img, RhiImageDesc *out)
{
    *out = img->desc;
}

static int v_sample_count_supported(RhiFormat f, uint32_t samples)
{
    VkImageFormatProperties p;
    VkFormat vf = vk_format(f);
    VkImageUsageFlags u = is_depth_format(vf) ? VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT
                                              : VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
    if (vf == VK_FORMAT_UNDEFINED ||
        vkGetPhysicalDeviceImageFormatProperties(V.pd, vf, VK_IMAGE_TYPE_2D, VK_IMAGE_TILING_OPTIMAL,
                                                 u, 0, &p) != VK_SUCCESS)
        return 0;
    return (p.sampleCounts & samples) != 0;
}

static void to_layout(RhiImage *img, VkImageLayout to)
{
    VkImageLayout *cur = img->swapchain ? &SC.layouts[SC.index] : &img->layout;
    if (*cur == to)
        return;
    layout_barrier(cmd(), image_handle(img), img->aspect, *cur, to);
    *cur = to;
}

static void v_image_update(RhiImage *img, uint32_t sub, const RhiBox *box,
                           const void *data, uint32_t row_pitch, uint32_t slice_pitch)
{
    uint32_t mips = img->desc.mip_levels, mip = sub % mips, layer, w, h, dz;
    uint32_t x = 0, y = 0, z = 0, bw, bh, bd, row_bytes, rows, r, k;
    VkBuffer staging;
    VkDeviceSize off;
    VkBufferImageCopy region;
    uint8_t *p;

    if (img->swapchain || !data)
        return;
    if (trace_on())
        fprintf(stderr, "[VKTRACE] update %p sub %u box %s pitch %u slice %u\n", (void *)img, sub,
                box ? "yes" : "no", row_pitch, slice_pitch);
    layer = img->desc.type == RHI_IMAGE_3D ? 0 : sub / mips;
    w = img->desc.width >> mip;  if (!w) w = 1;
    h = img->desc.height >> mip; if (!h) h = 1;
    dz = img->desc.type == RHI_IMAGE_3D ? img->desc.depth >> mip : 1; if (!dz) dz = 1;
    bw = w; bh = h; bd = dz;
    if (box) {
        x = box->left; y = box->top; z = box->front;
        bw = box->right > box->left ? box->right - box->left : 0;
        bh = box->bottom > box->top ? box->bottom - box->top : 0;
        bd = box->back > box->front ? box->back - box->front : 0;
        if (x + bw > w) bw = x < w ? w - x : 0;
        if (y + bh > h) bh = y < h ? h - y : 0;
        if (z + bd > dz) bd = z < dz ? dz - z : 0;
    }
    if (!bw || !bh || !bd)
        return;
    row_bytes = rhi_format_row_pitch(img->desc.format, bw);
    rows = rhi_format_rows(img->desc.format, bh);
    if (!row_bytes || !rows) {
        static int said;
        if (!said++)
            fprintf(stderr, "[RHI] vulkan: no size known for DXGI format %u; upload skipped\n",
                    (unsigned)img->desc.format);
        return;
    }
    if (!row_pitch)
        row_pitch = row_bytes;
    if (!slice_pitch)
        slice_pitch = row_pitch * rows;
    p = ring_alloc((VkDeviceSize)row_bytes * rows * bd, 16, &staging, &off);
    if (!p)
        return;
    for (k = 0; k < bd; k++)
        for (r = 0; r < rows; r++)
            memcpy(p + ((size_t)k * rows + r) * row_bytes,
                   (const uint8_t *)data + (size_t)k * slice_pitch + (size_t)r * row_pitch,
                   row_bytes < row_pitch ? row_bytes : row_pitch);

    end_rendering();
    if (img->steady != VK_IMAGE_LAYOUT_GENERAL)
        to_layout(img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    memset(&region, 0, sizeof region);
    region.bufferOffset = off;
    region.imageSubresource.aspectMask = img->aspect & ~VK_IMAGE_ASPECT_STENCIL_BIT;
    region.imageSubresource.mipLevel = mip;
    region.imageSubresource.baseArrayLayer = layer;
    region.imageSubresource.layerCount = 1;
    region.imageOffset.x = (int32_t)x;
    region.imageOffset.y = (int32_t)y;
    region.imageOffset.z = (int32_t)z;
    region.imageExtent.width = bw;
    region.imageExtent.height = bh;
    region.imageExtent.depth = bd;
    vkCmdCopyBufferToImage(cmd(), staging, img->image, img->layout, 1, &region);
    to_layout(img, img->steady);
    full_barrier(cmd());
}

static int ensure_readback(VkDeviceSize size)
{
    if (V.read_size >= size)
        return 1;
    if (V.read_b) {
        flush_wait();
        vmaDestroyBuffer(V.vma, V.read_b, V.read_a);
        V.read_b = VK_NULL_HANDLE;
    }
    if (!host_buffer(size, VK_BUFFER_USAGE_TRANSFER_DST_BIT, 1, &V.read_b, &V.read_a, &V.read_p))
        return 0;
    V.read_size = size;
    return 1;
}

static int v_image_copy(RhiImage *dst, RhiImage *src)
{
    VkImage s, d;
    VkImageLayout src_layout;
    VkImageCopy region;

    if (!dst || !src || dst == src || dst->desc.type != RHI_IMAGE_2D ||
        src->desc.type != RHI_IMAGE_2D || dst->swapchain ||
        dst->desc.width != src->desc.width || dst->desc.height != src->desc.height ||
        dst->format != src->format || dst->desc.samples > 1 || src->desc.samples > 1 ||
        is_depth_format(src->format))
        return -1;
    end_rendering();
    if ((s = image_handle(src)) == VK_NULL_HANDLE || (d = image_handle(dst)) == VK_NULL_HANDLE)
        return -1;
    if (!src->swapchain && src->steady != VK_IMAGE_LAYOUT_GENERAL)
        to_layout(src, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
    if (dst->steady != VK_IMAGE_LAYOUT_GENERAL)
        to_layout(dst, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    src_layout = src->swapchain ? SC.layouts[SC.index] : src->layout;
    memset(&region, 0, sizeof region);
    region.srcSubresource.aspectMask = region.dstSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    region.srcSubresource.layerCount = region.dstSubresource.layerCount = 1;
    region.extent.width = src->desc.width;
    region.extent.height = src->desc.height;
    region.extent.depth = 1;
    vkCmdCopyImage(cmd(), s, src_layout, d, dst->layout, 1, &region);
    if (!src->swapchain)
        to_layout(src, src->steady);
    to_layout(dst, dst->steady);
    full_barrier(cmd());
    return 0;
}

static int v_image_readback(RhiImage *img, uint32_t sub, void *dst, uint32_t dst_pitch)
{
    uint32_t mips, mip, layer, w, h, row_bytes, rows, r;
    VkImage src, resolved = VK_NULL_HANDLE;
    VmaAllocation resolved_a = VK_NULL_HANDLE;
    VkImageLayout src_layout;
    VkBufferImageCopy region;
    VkFormat f;

    if (!img || img->desc.type != RHI_IMAGE_2D || !dst)
        return -1;
    f = image_format(img);
    if (is_depth_format(f))
        return -1;
    mips = img->desc.mip_levels ? img->desc.mip_levels : 1;
    mip = sub % mips;
    layer = sub / mips;
    w = img->desc.width >> mip;  if (!w) w = 1;
    h = img->desc.height >> mip; if (!h) h = 1;
    row_bytes = rhi_format_row_pitch(img->desc.format, w);
    rows = rhi_format_rows(img->desc.format, h);
    if (!row_bytes || !ensure_readback((VkDeviceSize)row_bytes * rows))
        return -1;
    end_rendering();
    if ((src = image_handle(img)) == VK_NULL_HANDLE)
        return -1;
    if (!img->swapchain && img->steady != VK_IMAGE_LAYOUT_GENERAL)
        to_layout(img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
    src_layout = img->swapchain ? SC.layouts[SC.index] : img->layout;

    if (img->desc.samples > 1) {
        /* A multisampled image is resolved into a plain one first. */
        VkImageCreateInfo ci = { VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO };
        VmaAllocationCreateInfo ai;
        VkImageResolve rv;

        ci.imageType = VK_IMAGE_TYPE_2D;
        ci.format = f;
        ci.extent.width = w;
        ci.extent.height = h;
        ci.extent.depth = 1;
        ci.mipLevels = 1;
        ci.arrayLayers = 1;
        ci.samples = VK_SAMPLE_COUNT_1_BIT;
        ci.usage = VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
        memset(&ai, 0, sizeof ai);
        ai.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE;
        if (vmaCreateImage(V.vma, &ci, &ai, &resolved, &resolved_a, NULL) != VK_SUCCESS)
            return -1;
        layout_barrier(cmd(), resolved, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_UNDEFINED,
                       VK_IMAGE_LAYOUT_GENERAL);
        memset(&rv, 0, sizeof rv);
        rv.srcSubresource.aspectMask = rv.dstSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
        rv.srcSubresource.mipLevel = mip;
        rv.srcSubresource.baseArrayLayer = layer;
        rv.srcSubresource.layerCount = rv.dstSubresource.layerCount = 1;
        rv.extent = ci.extent;
        vkCmdResolveImage(cmd(), src, src_layout, resolved, VK_IMAGE_LAYOUT_GENERAL, 1, &rv);
        full_barrier(cmd());
        src = resolved;
        src_layout = VK_IMAGE_LAYOUT_GENERAL;
        mip = layer = 0;
    }
    memset(&region, 0, sizeof region);
    region.imageSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    region.imageSubresource.mipLevel = mip;
    region.imageSubresource.baseArrayLayer = layer;
    region.imageSubresource.layerCount = 1;
    region.imageExtent.width = w;
    region.imageExtent.height = h;
    region.imageExtent.depth = 1;
    vkCmdCopyImageToBuffer(cmd(), src, src_layout, V.read_b, 1, &region);
    if (!img->swapchain)
        to_layout(img, img->steady);
    full_barrier(cmd());
    flush_wait();
    if (resolved)
        vmaDestroyImage(V.vma, resolved, resolved_a);
    vmaInvalidateAllocation(V.vma, V.read_a, 0, VK_WHOLE_SIZE);
    for (r = 0; r < rows; r++)
        memcpy((uint8_t *)dst + (size_t)r * dst_pitch, V.read_p + (size_t)r * row_bytes,
               row_bytes < dst_pitch ? row_bytes : dst_pitch);
    return 0;
}

/* ---- views -------------------------------------------------------------------------------------- */

/* ---- images the XR runtime owns (rhi_vulkan_xr.h) ---------------------------------------- */

RhiImage *rhi_vulkan_wrap_image(uint64_t vk_image, uint32_t vk_format, RhiFormat format,
                                uint32_t width, uint32_t height, uint32_t array_layers)
{
    rhi_thread_sync();
    RhiImage *img = calloc(1, sizeof *img);

    if (!img)
        return NULL;
    img->desc.type = RHI_IMAGE_2D;
    img->desc.width = width;
    img->desc.height = height;
    img->desc.depth = array_layers ? array_layers : 1;
    img->desc.mip_levels = 1;
    img->desc.samples = 1;
    img->desc.format = format;
    img->desc.usage = RHI_USAGE_DEFAULT;
    img->desc.bind = RHI_BIND_RENDER_TARGET | RHI_BIND_SAMPLED;
    img->refs = 1;
    img->external = 1;
    img->image = (VkImage)(uintptr_t)vk_image;
    img->format = (VkFormat)vk_format;
    img->aspect = VK_IMAGE_ASPECT_COLOR_BIT;
    if (is_depth_format(img->format)) {
        /* A depth image of the runtime's (a space warp's depth). */
        img->desc.bind = RHI_BIND_DEPTH | RHI_BIND_SAMPLED;
        img->aspect = aspect_of(img->format);
    }
    img->steady = VK_IMAGE_LAYOUT_GENERAL;
    img->layout = VK_IMAGE_LAYOUT_UNDEFINED;
    return img;
}

void rhi_vulkan_set_foveation_msaa(int on)
{
    rhi_thread_sync();
    g_fdm_msaa = on ? 1 : 0;
}

int rhi_vulkan_image_set_msrtss(RhiImage *img, uint32_t samples)
{
    rhi_thread_sync();
    if (!img || !img->external || !V.feat_msrtss || samples < 2)
        return 0;
    img->msrtss = samples;
    img->desc.render_samples = samples;
    return 1;
}

void rhi_vulkan_external_acquired(RhiImage *img)
{
    rhi_thread_sync();
    if (!img || !V.dev)
        return;
    end_rendering();
    layout_barrier(cmd(), img->image, img->aspect, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL);
    img->layout = VK_IMAGE_LAYOUT_GENERAL;
}

/* The layout a runtime's image is handed back in: an attachment's. */
static VkImageLayout external_layout(const RhiImage *img)
{
    return (img->aspect & VK_IMAGE_ASPECT_DEPTH_BIT) ? VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL
                                                     : VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
}

void rhi_vulkan_external_release(RhiImage *img)
{
    rhi_thread_sync();
    if (!img || !V.dev)
        return;
    end_rendering();
    if (V.rt_color && V.rt_color->image == img)
        V.rt_color = NULL;
    if (V.rt_depth && V.rt_depth->image == img)
        V.rt_depth = NULL;
    layout_barrier(cmd(), img->image, img->aspect, img->layout, external_layout(img));
    img->layout = external_layout(img);
    submit(VK_NULL_HANDLE);
}

void rhi_vulkan_flush(void)
{
    rhi_thread_sync();
    if (V.dev && V.recording)
        submit(VK_NULL_HANDLE);
}

void rhi_vulkan_external_ready(RhiImage *img)
{
    rhi_thread_sync();
    if (!img || !V.dev)
        return;
    end_rendering();
    if (V.rt_color && V.rt_color->image == img)
        V.rt_color = NULL;
    if (V.rt_depth && V.rt_depth->image == img)
        V.rt_depth = NULL;
    layout_barrier(cmd(), img->image, img->aspect, img->layout, external_layout(img));
    img->layout = external_layout(img);
}

void rhi_vulkan_flush_frame(void)
{
    rhi_thread_sync();
    if (!V.dev)
        return;
    if (V.recording) {
        g_submit_copies = 1;
        submit(VK_NULL_HANDLE);
        g_submit_copies = 0;
    }
    next_frame();
}

int rhi_vulkan_multiview(void)
{
    return V.dev && V.feat_multiview;
}

void rhi_vulkan_set_view_limit(uint32_t views)
{
    rhi_thread_sync();
    g_view_limit = views;
}

int rhi_vulkan_set_foveation(int level, const float *cx, const float *cy, uint32_t n)
{
    rhi_thread_sync();
    uint32_t i;

    if (!V.dev || !V.feat_fdm)
        return 0;
    if (n > 4)
        n = 4;
    V.fdm_want.level = level < 0 ? 0 : level > 3 ? 3 : level;
    V.fdm_want.n = n;
    for (i = 0; i < n; i++) {
        V.fdm_want.cx[i] = cx ? cx[i] : 0.5f;
        V.fdm_want.cy[i] = cy ? cy[i] : 0.5f;
    }
    return 1;
}

/* The density a texel at (u, v) of a layer centred on (cx, cy) is drawn
 * at: 255 whole, 128 half, 64 a quarter (each way). Distance is measured
 * in half-widths, a little flattened vertically, since the lenses are
 * sharpest along their middle row. */
static uint8_t fdm_density(int level, float u, float v, float cx, float cy)
{
    /* the radii of the whole and the half rings, by level */
    static const float whole[4] = { 9.0f, 0.62f, 0.48f, 0.36f };
    static const float half[4]  = { 9.0f, 9.0f, 0.80f, 0.62f };
    float dx = (u - cx) * 2.0f, dy = (v - cy) * 2.0f * 0.85f;
    float r = sqrtf(dx * dx + dy * dy);

    if (r < whole[level])
        return 255;
    if (r < half[level])
        return 128;
    return 64;
}

/* Makes (or remakes) the density map for a w x h part of a full_w x
 * full_h target of `layers` layers as the VR menu last asked, recording
 * its upload outside any scope. 0 when foveation is off or the device
 * cannot.
 *
 * The map covers the whole attachment at the device's smallest texel,
 * whatever part is drawn: the driver takes its texel from the attachment
 * and the map's sizes, so a map made for dynamic resolution's smaller part
 * (79x83 for 1256x1320 of 1680x1760) was spread over the whole image, its
 * sharp middle down and right of the part's -- furthest off in the left
 * eye, whose middle is towards the nose -- and the view drawn at a half
 * and a quarter of its density (in the headset: very blocky and low
 * resolution, sometimes in one eye only, usually the left). The rings are
 * laid out over the part. */
static int fdm_ready(uint32_t w, uint32_t h, uint32_t full_w, uint32_t full_h, uint32_t layers)
{
    VkImageCreateInfo ci = { VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO };
    VkImageViewCreateInfo vi = { VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO };
    VmaAllocationCreateInfo ai;
    VkBufferImageCopy region;
    VkBuffer staging;
    VkDeviceSize off;
    uint8_t *p;
    uint32_t fw, fh, l, x, y;
    int same;

    if (!V.feat_fdm || V.fdm_want.level <= 0 || !w || !h || !layers)
        return 0;
    if (full_w < w)
        full_w = w;
    if (full_h < h)
        full_h = h;
    same = V.fdm.view && V.fdm.w == w && V.fdm.h == h && V.fdm.layers == layers &&
           V.fdm.full_w == full_w && V.fdm.full_h == full_h &&
           V.fdm.level == V.fdm_want.level && V.fdm.n == V.fdm_want.n &&
           !memcmp(V.fdm.cx, V.fdm_want.cx, sizeof V.fdm.cx) &&
           !memcmp(V.fdm.cy, V.fdm_want.cy, sizeof V.fdm.cy);
    if (same)
        return 1;
    if (V.fdm.view)
        trash(T_VIEW, (uint64_t)V.fdm.view, NULL);
    if (V.fdm.image)
        trash(T_IMAGE, (uint64_t)V.fdm.image, V.fdm.alloc);
    memset(&V.fdm, 0, sizeof V.fdm);

    fw = (full_w + V.fdm_texel.width - 1) / V.fdm_texel.width;
    fh = (full_h + V.fdm_texel.height - 1) / V.fdm_texel.height;
    ci.imageType = VK_IMAGE_TYPE_2D;
    ci.format = VK_FORMAT_R8G8_UNORM;
    ci.extent.width = fw;
    ci.extent.height = fh;
    ci.extent.depth = 1;
    ci.mipLevels = 1;
    ci.arrayLayers = layers;
    ci.samples = VK_SAMPLE_COUNT_1_BIT;
    ci.tiling = VK_IMAGE_TILING_OPTIMAL;
    ci.usage = VK_IMAGE_USAGE_FRAGMENT_DENSITY_MAP_BIT_EXT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    ci.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    ci.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    memset(&ai, 0, sizeof ai);
    ai.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE;
    if (vmaCreateImage(V.vma, &ci, &ai, &V.fdm.image, &V.fdm.alloc, NULL) != VK_SUCCESS) {
        static int said;
        if (!said++)
            fprintf(stderr, "[RHI] vulkan: the foveation map could not be made; drawn whole\n");
        V.feat_fdm = 0;
        return 0;
    }
    vi.image = V.fdm.image;
    vi.viewType = VK_IMAGE_VIEW_TYPE_2D_ARRAY;
    vi.format = VK_FORMAT_R8G8_UNORM;
    vi.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    vi.subresourceRange.levelCount = 1;
    vi.subresourceRange.layerCount = layers;
    if (vkCreateImageView(V.dev, &vi, NULL, &V.fdm.view) != VK_SUCCESS) {
        vmaDestroyImage(V.vma, V.fdm.image, V.fdm.alloc);
        memset(&V.fdm, 0, sizeof V.fdm);
        V.feat_fdm = 0;
        return 0;
    }
    p = ring_alloc((VkDeviceSize)fw * fh * 2 * layers, 16, &staging, &off);
    if (!p) {
        V.fdm_want.level = 0;
        return 0;
    }
    for (l = 0; l < layers; l++)
        for (y = 0; y < fh; y++)
            for (x = 0; x < fw; x++) {
                uint8_t dsty = 255;
                if (l < V.fdm_want.n)
                    dsty = fdm_density(V.fdm_want.level,
                                       (x + 0.5f) * (float)V.fdm_texel.width / (float)w,
                                       (y + 0.5f) * (float)V.fdm_texel.height / (float)h,
                                       V.fdm_want.cx[l], V.fdm_want.cy[l]);
                p[(((size_t)l * fh + y) * fw + x) * 2 + 0] = dsty;
                p[(((size_t)l * fh + y) * fw + x) * 2 + 1] = dsty;
            }
    layout_barrier(cmd(), V.fdm.image, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_UNDEFINED,
                   VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    memset(&region, 0, sizeof region);
    region.bufferOffset = off;
    region.imageSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    region.imageSubresource.layerCount = layers;
    region.imageExtent.width = fw;
    region.imageExtent.height = fh;
    region.imageExtent.depth = 1;
    vkCmdCopyBufferToImage(cmd(), staging, V.fdm.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region);
    layout_barrier(cmd(), V.fdm.image, VK_IMAGE_ASPECT_COLOR_BIT,
                   VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_FRAGMENT_DENSITY_MAP_OPTIMAL_EXT);
    V.fdm.w = w;
    V.fdm.h = h;
    V.fdm.full_w = full_w;
    V.fdm.full_h = full_h;
    V.fdm.layers = layers;
    V.fdm.level = V.fdm_want.level;
    V.fdm.n = V.fdm_want.n;
    memcpy(V.fdm.cx, V.fdm_want.cx, sizeof V.fdm.cx);
    memcpy(V.fdm.cy, V.fdm_want.cy, sizeof V.fdm.cy);
    fprintf(stderr, "[RHI] vulkan: foveation level %d, a %ux%ux%u map for %ux%u, its rings over %ux%u\n",
            V.fdm.level, fw, fh, layers, full_w, full_h, w, h);
    return 1;
}

static RhiView *v_view_create(RhiImage *img, uint32_t kind, const RhiViewDesc *d)
{
    VkImageViewCreateInfo ci = { VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO };
    RhiView *v;
    RhiFormat rf = (d && d->format) ? d->format : img->desc.format;
    uint32_t layers_total = img->desc.type == RHI_IMAGE_3D ? 1 : img->desc.depth;
    uint32_t dim;

    if (img->swapchain)
        return kind == RHI_VIEW_RENDER_TARGET ? &SC.proxy_view : NULL;
    v = calloc(1, sizeof *v);
    if (!v)
        return NULL;
    v->kind = kind;
    v->image = img;
    if (d) {
        dim = d->dim;
    } else if (img->desc.type == RHI_IMAGE_3D) {
        dim = RHI_VIEW_DIM_3D;
    } else if (img->desc.samples > 1) {
        dim = RHI_VIEW_DIM_2D_MS;
    } else if (img->desc.cube && kind == RHI_VIEW_SAMPLED) {
        dim = RHI_VIEW_DIM_CUBE;
    } else {
        dim = layers_total > 1 ? RHI_VIEW_DIM_2D_ARRAY : RHI_VIEW_DIM_2D;
    }
    ci.image = img->image;
    ci.format = vk_format(rf);
    ci.subresourceRange.aspectMask = img->aspect;
    if (kind == RHI_VIEW_SAMPLED && is_depth_format(ci.format))
        ci.subresourceRange.aspectMask = VK_IMAGE_ASPECT_DEPTH_BIT;
    if (kind == RHI_VIEW_SAMPLED) {
        ci.subresourceRange.baseMipLevel = d ? d->base_mip : 0;
        ci.subresourceRange.levelCount = (d && d->mip_count && d->mip_count != 0xFFFFFFFFu)
                                         ? d->mip_count : VK_REMAINING_MIP_LEVELS;
    } else {
        ci.subresourceRange.baseMipLevel = d ? d->base_mip : 0;
        ci.subresourceRange.levelCount = 1;
    }
    switch (dim) {
    case RHI_VIEW_DIM_3D:
        ci.viewType = VK_IMAGE_VIEW_TYPE_3D;
        ci.subresourceRange.layerCount = 1;
        break;
    case RHI_VIEW_DIM_CUBE:
        ci.viewType = kind == RHI_VIEW_SAMPLED ? VK_IMAGE_VIEW_TYPE_CUBE : VK_IMAGE_VIEW_TYPE_2D;
        ci.subresourceRange.baseArrayLayer = d ? d->base_layer : 0;
        ci.subresourceRange.layerCount = kind == RHI_VIEW_SAMPLED ? 6 : 1;
        break;
    case RHI_VIEW_DIM_2D_ARRAY:
        ci.subresourceRange.baseArrayLayer = d ? d->base_layer : 0;
        ci.subresourceRange.layerCount = (d && d->layer_count) ? d->layer_count : layers_total;
        /* A target is one layer of the array, the way the renderer uses it,
         * unless the caller names several: a layered target is drawn with
         * multiview (begin_rendering), every layer at once. */
        if (kind != RHI_VIEW_SAMPLED && !(d && d->layer_count > 1 && V.feat_multiview))
            ci.subresourceRange.layerCount = 1;
        ci.viewType = ci.subresourceRange.layerCount > 1
                      ? VK_IMAGE_VIEW_TYPE_2D_ARRAY : VK_IMAGE_VIEW_TYPE_2D;
        if (kind == RHI_VIEW_SAMPLED && d && d->dim == RHI_VIEW_DIM_2D_ARRAY)
            ci.viewType = VK_IMAGE_VIEW_TYPE_2D_ARRAY;
        break;
    default:
        /* One layer: the one the caller names (one eye of a headset's
         * layered scene), else the first. */
        ci.viewType = VK_IMAGE_VIEW_TYPE_2D;
        ci.subresourceRange.baseArrayLayer = (d && d->base_layer < layers_total) ? d->base_layer : 0;
        ci.subresourceRange.layerCount = 1;
        break;
    }
    if (kind == RHI_VIEW_SAMPLED) {
        /* The formats Vulkan has no exact twin for (section 4.9). */
        if (rf == RHI_FORMAT_A8_UNORM) {
            ci.components.r = ci.components.g = ci.components.b = VK_COMPONENT_SWIZZLE_ZERO;
            ci.components.a = VK_COMPONENT_SWIZZLE_R;
        } else if (rf == RHI_FORMAT_B4G4R4A4_UNORM && V.vk11) {
            /* a r g b from the high bits down, read as r g b a (vk_format) */
            ci.components.r = VK_COMPONENT_SWIZZLE_G;
            ci.components.g = VK_COMPONENT_SWIZZLE_B;
            ci.components.b = VK_COMPONENT_SWIZZLE_A;
            ci.components.a = VK_COMPONENT_SWIZZLE_R;
        } else if (rf == RHI_FORMAT_B8G8R8X8_UNORM) {
            ci.components.a = VK_COMPONENT_SWIZZLE_ONE;
        }
    }
    if (vkCreateImageView(V.dev, &ci, NULL, &v->view) != VK_SUCCESS) {
        free(v);
        return NULL;
    }
    v->type = ci.viewType;
    v->format = ci.format;
    v->base_mip = ci.subresourceRange.baseMipLevel;
    v->base_layer = ci.subresourceRange.baseArrayLayer;
    v->layers = ci.subresourceRange.layerCount;
    v->width = img->desc.width >> v->base_mip;   if (!v->width) v->width = 1;
    v->height = img->desc.height >> v->base_mip; if (!v->height) v->height = 1;
    img->refs++;                        /* a view holds its image, as in D3D11 */
    return v;
}

static void v_view_destroy(RhiView *v)
{
    uint32_t i;
    if (!v || v->swapchain)
        return;
    if (V.rt_color == v || V.rt_depth == v) {
        end_rendering();
        if (V.rt_color == v) V.rt_color = NULL;
        if (V.rt_depth == v) V.rt_depth = NULL;
    }
    for (i = 0; i < MAX_TEX; i++)
        if (V.tex[i] == v)
            V.tex[i] = NULL;
    trash(T_VIEW, (uint64_t)v->view, NULL);
    v_image_destroy(v->image);
    free(v);
}

static RhiImage *v_view_image(const RhiView *v)
{
    return v->image;
}

/* ---- clears ---------------------------------------------------------------------------------------- */

static void clear_image(RhiImage *img, uint32_t base_mip, uint32_t mips, uint32_t base_layer,
                        uint32_t layers, VkImageAspectFlags aspect, const float *rgba,
                        float z, uint32_t s)
{
    VkImageSubresourceRange range;
    VkImage h;

    end_rendering();
    if ((h = image_handle(img)) == VK_NULL_HANDLE)
        return;
    range.aspectMask = aspect;
    range.baseMipLevel = base_mip;
    range.levelCount = mips;
    range.baseArrayLayer = base_layer;
    range.layerCount = layers;
    if (aspect & VK_IMAGE_ASPECT_COLOR_BIT) {
        VkClearColorValue c;
        memcpy(c.float32, rgba, sizeof c.float32);
        vkCmdClearColorImage(cmd(), h, img->swapchain ? SC.layouts[SC.index] : img->layout,
                             &c, 1, &range);
    } else {
        VkClearDepthStencilValue ds;
        ds.depth = z;
        ds.stencil = s;
        vkCmdClearDepthStencilImage(cmd(), h, img->layout, &ds, 1, &range);
    }
    full_barrier(cmd());
}

/* A clear of the bound target is an attachment clear inside the rendering
 * scope; anything else is an image clear outside one. Either way it covers
 * the whole view and ignores the scissor, as ClearRenderTargetView does. */
/* Whether a scope begun on the bound targets would cover all of v, every
 * layer: then a clear of it can wait to be that scope's load. */
static int eager_targets(void)
{
    static int on = -1;
    if (on < 0)
        on = env_on("RECOMP_VK_EAGER_TARGETS");
    return on;
}

static int clear_can_wait(const RhiView *v)
{
    const RhiView *c = V.rt_color, *d = V.rt_depth;

    if (c && d && (c->width != d->width || c->height != d->height))
        return 0;
    if (v->layers > 1) {
        /* Multiview covers the layers only when both attachments have them
         * all (begin_rendering). */
        if (!V.feat_multiview || (c && c->layers != v->layers) || (d && d->layers != v->layers))
            return 0;
        /* Under a view limit the layers past it are not cleared; nothing
         * draws or reads them until the limit lets them be drawn again,
         * and that frame clears them as it begins. */
    }
    return 1;
}

static int clear_in_scope(RhiView *v, VkImageAspectFlags aspect, const float *rgba, float z, uint32_t s)
{
    VkClearAttachment a;
    VkClearRect r;

    if (!(aspect & VK_IMAGE_ASPECT_COLOR_BIT) ? V.rt_depth != v : V.rt_color != v)
        return 0;
    if (!(V.rendering && V.scope_c == V.rt_color && V.scope_d == V.rt_depth) &&
        !env_on("RECOMP_VK_CLEAR_IN_SCOPE") && clear_can_wait(v)) {
        if (aspect & VK_IMAGE_ASPECT_COLOR_BIT) {
            V.pend.c = v;
            memcpy(V.pend.rgba, rgba, sizeof V.pend.rgba);
        } else {
            if (V.pend.d != v)
                V.pend.aspect = 0;
            V.pend.d = v;
            V.pend.aspect |= aspect;
            if (aspect & VK_IMAGE_ASPECT_DEPTH_BIT)
                V.pend.z = z;
            if (aspect & VK_IMAGE_ASPECT_STENCIL_BIT)
                V.pend.s = s;
        }
        return 1;
    }
    /* A clear of a depth its open scope keeps: that scope ends unstored,
     * and the one the clear is made in stores (the depth kept, above). */
    if (!(aspect & VK_IMAGE_ASPECT_COLOR_BIT) && V.scope_d == v)
        keep_break("a clear of a kept depth");
    if (!begin_rendering() || V.area.width != view_w(v) || V.area.height != view_h(v))
        return 0;
    if (!(aspect & VK_IMAGE_ASPECT_COLOR_BIT)) {
        /* cleared whole (the scope's area): its loading passes counted
         * afresh, this scope not among them */
        dk_epoch(v->image);
        V.scope_dk = -1;
    }
    /* A layered view in a scope drawn without multiview (its partner has
     * one layer) would be cleared in its first layer only: it is cleared as
     * an image instead, every layer. Under multiview the one rectangle below
     * clears every view in the mask. */
    if (v->layers > 1 && !V.view_mask)
        return 0;
    memset(&a, 0, sizeof a);
    a.aspectMask = aspect;
    /* VkClearValue is a union: colour or depth, never both. */
    if (aspect & VK_IMAGE_ASPECT_COLOR_BIT) {
        memcpy(a.clearValue.color.float32, rgba, sizeof a.clearValue.color.float32);
    } else {
        a.clearValue.depthStencil.depth = z;
        a.clearValue.depthStencil.stencil = s;
    }
    memset(&r, 0, sizeof r);
    r.rect.extent = V.area;
    r.layerCount = 1;
    vkCmdClearAttachments(cmd(), 1, &a, 1, &r);
    PS.cur_clears++;
    return 1;
}

static void v_clear_color(RhiView *v, const float *rgba)
{
    if (!v || v->kind != RHI_VIEW_RENDER_TARGET)
        return;
    if (trace_on())
        fprintf(stderr, "[VKTRACE] clear color %p (%s) %.3f %.3f %.3f %.3f\n", (void *)v,
                V.rt_color == v ? "bound" : "not bound", rgba[0], rgba[1], rgba[2], rgba[3]);
    if (clear_in_scope(v, VK_IMAGE_ASPECT_COLOR_BIT, rgba, 0.0f, 0))
        return;
    clear_image(v->image, v->base_mip, 1, v->base_layer, v->layers ? v->layers : 1,
                VK_IMAGE_ASPECT_COLOR_BIT, rgba, 0.0f, 0);
}

static void v_clear_depth(RhiView *v, uint32_t flags, float z, uint8_t s)
{
    VkImageAspectFlags aspect = 0;
    if (!v || v->kind != RHI_VIEW_DEPTH)
        return;
    if (flags & RHI_CLEAR_DEPTH)
        aspect |= VK_IMAGE_ASPECT_DEPTH_BIT;
    if ((flags & RHI_CLEAR_STENCIL) && has_stencil(v->image->format))
        aspect |= VK_IMAGE_ASPECT_STENCIL_BIT;
    if (!aspect)
        return;
    if (clear_in_scope(v, aspect, NULL, z, s))
        return;
    clear_image(v->image, v->base_mip, 1, v->base_layer, v->layers ? v->layers : 1,
                aspect, NULL, z, s);
}

/* ---- SPIR-V reflection ------------------------------------------------------------------------------ */

enum {
    OP_NAME = 5, OP_TYPE_BOOL = 20, OP_TYPE_INT = 21, OP_TYPE_FLOAT = 22, OP_TYPE_VECTOR = 23,
    OP_TYPE_MATRIX = 24, OP_TYPE_IMAGE = 25, OP_TYPE_SAMPLER = 26, OP_TYPE_ARRAY = 28,
    OP_TYPE_STRUCT = 30, OP_TYPE_POINTER = 32, OP_CONSTANT = 43, OP_VARIABLE = 59,
    OP_DECORATE = 71, OP_MEMBER_DECORATE = 72
};
enum { DEC_BLOCK = 2, DEC_ARRAY_STRIDE = 6, DEC_MATRIX_STRIDE = 7, DEC_BUILTIN = 11,
       DEC_LOCATION = 30, DEC_BINDING = 33, DEC_OFFSET = 35 };
enum { SC_UNIFORM_CONSTANT = 0, SC_INPUT = 1, SC_UNIFORM = 2, SC_OUTPUT = 3 };

typedef struct {
    uint16_t    op;
    uint8_t     block, builtin;
    uint32_t    a, b, c;            /* per-opcode operands */
    int32_t     binding, location;
    uint32_t    loc_word, array_stride, cval;
    const char *name;
} SpvId;

typedef struct { uint32_t id, member, offset, mstride; } SpvMember;

typedef struct {
    const uint32_t *w;
    SpvId          *ids;
    uint32_t        bound;
    SpvMember      *m;
    uint32_t        nm, mcap;
} Spv;

static SpvMember *member_of(Spv *s, uint32_t id, uint32_t member)
{
    uint32_t i;
    for (i = 0; i < s->nm; i++)
        if (s->m[i].id == id && s->m[i].member == member)
            return &s->m[i];
    if (s->nm == s->mcap) {
        uint32_t cap = s->mcap ? s->mcap * 2 : 64;
        SpvMember *n = realloc(s->m, cap * sizeof *n);
        if (!n)
            return NULL;
        s->m = n;
        s->mcap = cap;
    }
    memset(&s->m[s->nm], 0, sizeof s->m[0]);
    s->m[s->nm].id = id;
    s->m[s->nm].member = member;
    return &s->m[s->nm++];
}

static uint32_t type_size(Spv *s, uint32_t id, uint32_t mstride, int depth)
{
    SpvId *t;
    if (id >= s->bound || depth > 16)
        return 0;
    t = &s->ids[id];
    switch (t->op) {
    case OP_TYPE_BOOL:   return 4;
    case OP_TYPE_INT:
    case OP_TYPE_FLOAT:  return t->a / 8;
    case OP_TYPE_VECTOR: return t->b * type_size(s, t->a, 0, depth + 1);
    case OP_TYPE_MATRIX: return t->b * (mstride ? mstride : 16);
    case OP_TYPE_ARRAY: {
        uint32_t len = t->b < s->bound ? s->ids[t->b].cval : 0;
        uint32_t stride = t->array_stride ? t->array_stride : type_size(s, t->a, mstride, depth + 1);
        return len * stride;
    }
    case OP_TYPE_STRUCT: {
        uint32_t i, end = 0;
        for (i = 0; i < t->b; i++) {
            SpvMember *m = member_of(s, id, i);
            uint32_t e = (m ? m->offset : 0) +
                         type_size(s, s->w[t->a + i], m ? m->mstride : 0, depth + 1);
            if (e > end)
                end = e;
        }
        return end;
    }
    default:
        return 0;
    }
}

/* "in.var.TEXCOORD3" -> TEXCOORD, 3; "out.var.COLOR" -> COLOR, 0. */
static void semantic_of(const char *name, char *sem, size_t n, uint32_t *index)
{
    const char *dot = strrchr(name, '.');
    size_t len, k;
    const char *p = dot ? dot + 1 : name;

    len = strlen(p);
    while (len && isdigit((unsigned char)p[len - 1]))
        len--;
    *index = (uint32_t)atoi(p + len);
    if (len >= n)
        len = n - 1;
    for (k = 0; k < len; k++)
        sem[k] = (char)toupper((unsigned char)p[k]);
    sem[len] = 0;
}

static int reflect(RhiShader *sh)
{
    Spv s;
    size_t i;
    uint32_t id;

    memset(&s, 0, sizeof s);
    if (sh->words < 5 || sh->code[0] != 0x07230203u)
        return 0;
    s.w = sh->code;
    s.bound = sh->code[3];
    s.ids = calloc(s.bound ? s.bound : 1, sizeof *s.ids);
    if (!s.ids)
        return 0;
    for (id = 0; id < s.bound; id++)
        s.ids[id].binding = s.ids[id].location = -1;
    for (i = 5; i < sh->words; ) {
        const uint32_t *in = sh->code + i;
        uint32_t len = in[0] >> 16, op = in[0] & 0xFFFFu;
        if (!len || i + len > sh->words)
            break;
        switch (op) {
        case OP_NAME:
            if (in[1] < s.bound) s.ids[in[1]].name = (const char *)(in + 2);
            break;
        case OP_DECORATE:
            if (in[1] >= s.bound || len < 3) break;
            switch (in[2]) {
            case DEC_BINDING:      s.ids[in[1]].binding = (int32_t)in[3]; break;
            case DEC_LOCATION:     s.ids[in[1]].location = (int32_t)in[3];
                                   s.ids[in[1]].loc_word = (uint32_t)(i + 3); break;
            case DEC_BLOCK:        s.ids[in[1]].block = 1; break;
            case DEC_BUILTIN:      s.ids[in[1]].builtin = 1; break;
            case DEC_ARRAY_STRIDE: s.ids[in[1]].array_stride = in[3]; break;
            }
            break;
        case OP_MEMBER_DECORATE:
            if (len >= 5 && (in[3] == DEC_OFFSET || in[3] == DEC_MATRIX_STRIDE)) {
                SpvMember *m = member_of(&s, in[1], in[2]);
                if (m) {
                    if (in[3] == DEC_OFFSET) m->offset = in[4];
                    else m->mstride = in[4];
                }
            }
            break;
        case OP_TYPE_BOOL: case OP_TYPE_SAMPLER:
            if (in[1] < s.bound) s.ids[in[1]].op = (uint16_t)op;
            break;
        case OP_TYPE_INT: case OP_TYPE_FLOAT:
            if (in[1] < s.bound) { s.ids[in[1]].op = (uint16_t)op; s.ids[in[1]].a = in[2]; }
            break;
        case OP_TYPE_VECTOR: case OP_TYPE_MATRIX: case OP_TYPE_ARRAY:
            if (in[1] < s.bound) { s.ids[in[1]].op = (uint16_t)op; s.ids[in[1]].a = in[2]; s.ids[in[1]].b = in[3]; }
            break;
        case OP_TYPE_IMAGE:
            if (in[1] < s.bound && len >= 9) {
                s.ids[in[1]].op = (uint16_t)op;
                s.ids[in[1]].a = in[3];     /* Dim */
                s.ids[in[1]].b = in[5];     /* Arrayed */
                s.ids[in[1]].c = in[6];     /* MS */
            }
            break;
        case OP_TYPE_STRUCT:
            if (in[1] < s.bound) {
                s.ids[in[1]].op = (uint16_t)op;
                s.ids[in[1]].a = (uint32_t)(i + 2);     /* where the member types start */
                s.ids[in[1]].b = len - 2;
            }
            break;
        case OP_TYPE_POINTER:
            if (in[1] < s.bound) { s.ids[in[1]].op = (uint16_t)op; s.ids[in[1]].a = in[2]; s.ids[in[1]].b = in[3]; }
            break;
        case OP_CONSTANT:
            if (len >= 4 && in[2] < s.bound) s.ids[in[2]].cval = in[3];
            break;
        case OP_VARIABLE:
            if (in[2] < s.bound) { s.ids[in[2]].op = (uint16_t)op; s.ids[in[2]].a = in[1]; s.ids[in[2]].b = in[3]; }
            break;
        }
        i += len;
    }

    for (id = 0; id < s.bound; id++) {
        SpvId *v = &s.ids[id], *ptr, *t;
        uint32_t pointee;
        if (v->op != OP_VARIABLE || v->a >= s.bound)
            continue;
        ptr = &s.ids[v->a];
        pointee = ptr->b;
        if (pointee >= s.bound)
            continue;
        t = &s.ids[pointee];
        if ((v->b == SC_UNIFORM || v->b == SC_UNIFORM_CONSTANT) && v->binding >= 0 && sh->nb < MAX_REFL) {
            Refl *r = &sh->b[sh->nb];
            memset(r, 0, sizeof *r);
            r->binding = (uint32_t)v->binding;
            if (t->op == OP_TYPE_STRUCT) {
                r->kind = 1;
                r->block_size = type_size(&s, pointee, 0, 0);
            } else if (t->op == OP_TYPE_IMAGE) {
                r->kind = 2;
                r->dim = t->a;
                r->arrayed = t->b;
                r->ms = t->c;
            } else if (t->op == OP_TYPE_SAMPLER) {
                r->kind = 3;
            } else {
                continue;
            }
            sh->nb++;
        } else if ((v->b == SC_INPUT || v->b == SC_OUTPUT) && v->location >= 0 && !v->builtin) {
            ReflIO *io;
            if (v->b == SC_INPUT) {
                if (sh->nin >= 32) continue;
                io = &sh->in[sh->nin++];
            } else {
                if (sh->nout >= 32) continue;
                io = &sh->out[sh->nout++];
            }
            semantic_of(v->name ? v->name : "", io->sem, sizeof io->sem, &io->index);
            io->location = (uint32_t)v->location;
            io->loc_word = v->loc_word;
        }
    }
    free(s.ids);
    free(s.m);
    return 1;
}

/* ---- shaders and layouts -------------------------------------------------------------------------------- */

/* Names the compiler and its settings in the disk cache's key: DXC to
 * SPIR-V with rhi_vk_dxc_compile's arguments, which bake in the binding
 * shifts below. Bump the trailing number if those arguments change. */
#define VK_CACHE_STR2(x) #x
#define VK_CACHE_STR(x)  VK_CACHE_STR2(x)
#define VK_CACHE_TAG "vulkan-dxc-2-b" VK_CACHE_STR(RHI_VK_PS_UNIFORM_BASE) \
                     "-t" VK_CACHE_STR(RHI_VK_TEXTURE_BASE) "-s" VK_CACHE_STR(RHI_VK_SAMPLER_BASE)

static RhiShader *v_shader_create(uint32_t stage, const RhiShaderSource *src, char *err, size_t err_len)
{
    VkShaderModuleCreateInfo ci = { VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO };
    RhiShader *s;
    uint32_t *code = NULL;
    size_t bytes = 0;

    d3d8_hlsl_note(src->hlsl, src->len, src->name, src->macros, src->entry, src->target);
    /* A blob from an earlier run (rhi_shader_cache.c) skips DXC, which a
     * fully warm run then never loads. */
    if (!rhi_shader_cache_get(src, VK_CACHE_TAG, (void **)&code, &bytes) ||
        bytes < 20 || (bytes & 3)) {
        free(code);
        code = NULL;
        if (!rhi_vk_dxc_compile(stage, src, &code, &bytes, err, err_len))
            return NULL;
        rhi_shader_cache_put(src, VK_CACHE_TAG, code, bytes);
    }
    s = calloc(1, sizeof *s);
    if (!s) {
        free(code);
        return NULL;
    }
    s->stage = stage;
    s->id = ++V.next_id;
    s->code = code;
    s->words = bytes / 4;
    snprintf(s->entry, sizeof s->entry, "%s", src->entry ? src->entry : "main");
    ci.codeSize = bytes;
    ci.pCode = code;
    if (vkCreateShaderModule(V.dev, &ci, NULL, &s->module) != VK_SUCCESS || !reflect(s)) {
        if (err && err_len)
            snprintf(err, err_len, "vkCreateShaderModule failed");
        if (s->module) vkDestroyShaderModule(V.dev, s->module, NULL);
        free(code);
        free(s);
        return NULL;
    }
    return s;
}

static void v_shader_destroy(RhiShader *s)
{
    if (V.vs == s) V.vs = NULL;
    if (V.ps == s) V.ps = NULL;
    trash(T_MODULE, (uint64_t)s->module, NULL);
    free(s->code);
    free(s);
}

static RhiVertexLayout *v_vertex_layout_create(const RhiVertexElement *e, uint32_t n, const RhiShader *vs)
{
    RhiVertexLayout *l;
    uint32_t i;

    (void)vs;
    if (n > 32)
        return NULL;
    l = calloc(1, sizeof *l);
    if (!l)
        return NULL;
    l->id = ++V.next_id;
    l->n = n;
    for (i = 0; i < n; i++) {
        l->e[i] = e[i];
        snprintf(l->names[i], sizeof l->names[i], "%s", e[i].semantic ? e[i].semantic : "");
        l->e[i].semantic = l->names[i];
    }
    return l;
}

static void v_vertex_layout_destroy(RhiVertexLayout *l)
{
    if (V.layout == l)
        V.layout = NULL;
    free(l);
}

/* ---- state objects -------------------------------------------------------------------------------------- */

static RhiBlendState *v_blend_state_create(const RhiBlendDesc *d)
{
    RhiBlendState *s = calloc(1, sizeof *s);
    if (s) s->d = *d;
    return s;
}

static RhiDepthState *v_depth_state_create(const RhiDepthDesc *d)
{
    RhiDepthState *s = calloc(1, sizeof *s);
    if (s) s->d = *d;
    return s;
}

static RhiRasterState *v_raster_state_create(const RhiRasterDesc *d)
{
    RhiRasterState *s = calloc(1, sizeof *s);
    if (s) s->d = *d;
    return s;
}

static VkSamplerAddressMode vk_address(uint32_t a)
{
    switch (a) {
    case RHI_ADDRESS_MIRROR:      return VK_SAMPLER_ADDRESS_MODE_MIRRORED_REPEAT;
    case RHI_ADDRESS_CLAMP:       return VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    case RHI_ADDRESS_BORDER:      return VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_BORDER;
    case RHI_ADDRESS_MIRROR_ONCE: return VK_SAMPLER_ADDRESS_MODE_MIRROR_CLAMP_TO_EDGE;
    default:                      return VK_SAMPLER_ADDRESS_MODE_REPEAT;
    }
}

static RhiSampler *v_sampler_create(const RhiSamplerDesc *d)
{
    VkSamplerCreateInfo si = { VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO };
    VkSamplerCustomBorderColorCreateInfoEXT cb = { VK_STRUCTURE_TYPE_SAMPLER_CUSTOM_BORDER_COLOR_CREATE_INFO_EXT };
    RhiSampler *s = calloc(1, sizeof *s);

    if (!s)
        return NULL;
    /* D3D11_FILTER: bit 0 mip linear, bit 2 mag linear, bit 4 min linear,
     * bit 6 anisotropic, bit 7 comparison. */
    si.minFilter = (d->filter & 0x10) ? VK_FILTER_LINEAR : VK_FILTER_NEAREST;
    si.magFilter = (d->filter & 0x04) ? VK_FILTER_LINEAR : VK_FILTER_NEAREST;
    si.mipmapMode = (d->filter & 0x01) ? VK_SAMPLER_MIPMAP_MODE_LINEAR : VK_SAMPLER_MIPMAP_MODE_NEAREST;
    if ((d->filter & 0x40) && V.feat_aniso) {
        si.anisotropyEnable = VK_TRUE;
        si.maxAnisotropy = (float)(d->max_anisotropy ? d->max_anisotropy : 1);
        if (si.maxAnisotropy > V.props.limits.maxSamplerAnisotropy)
            si.maxAnisotropy = V.props.limits.maxSamplerAnisotropy;
    }
    si.compareEnable = (d->filter & 0x80) ? VK_TRUE : VK_FALSE;
    si.compareOp = d->compare ? (VkCompareOp)(d->compare - 1) : VK_COMPARE_OP_NEVER;
    si.addressModeU = vk_address(d->address_u);
    si.addressModeV = vk_address(d->address_v);
    si.addressModeW = vk_address(d->address_w);
    si.mipLodBias = d->mip_lod_bias;
    if (si.mipLodBias > V.props.limits.maxSamplerLodBias)
        si.mipLodBias = V.props.limits.maxSamplerLodBias;
    if (si.mipLodBias < -V.props.limits.maxSamplerLodBias)
        si.mipLodBias = -V.props.limits.maxSamplerLodBias;
    if (!V.feat_lod_bias && si.mipLodBias != 0.0f) {
        static int said;
        if (!said++)
            fprintf(stderr, "[RHI] vulkan: this device has no sampler LOD bias (portability "
                            "subset); a texture stage's MIPMAPLODBIAS of %.2f is ignored\n",
                    si.mipLodBias);
        si.mipLodBias = 0.0f;
    }
    si.minLod = d->min_lod;
    si.maxLod = d->max_lod >= FLT_MAX ? VK_LOD_CLAMP_NONE : d->max_lod;
    if (V.feat_border) {
        memcpy(cb.customBorderColor.float32, d->border, sizeof cb.customBorderColor.float32);
        cb.format = VK_FORMAT_UNDEFINED;
        si.borderColor = VK_BORDER_COLOR_FLOAT_CUSTOM_EXT;
        si.pNext = &cb;
    } else if (d->border[3] < 0.5f) {
        si.borderColor = VK_BORDER_COLOR_FLOAT_TRANSPARENT_BLACK;
    } else {
        si.borderColor = (d->border[0] + d->border[1] + d->border[2] > 1.5f)
                         ? VK_BORDER_COLOR_FLOAT_OPAQUE_WHITE : VK_BORDER_COLOR_FLOAT_OPAQUE_BLACK;
    }
    s->d = *d;
    if (vkCreateSampler(V.dev, &si, NULL, &s->s) != VK_SUCCESS) {
        free(s);
        return NULL;
    }
    if (trace_on())
        fprintf(stderr, "[VKTRACE] sampler filter 0x%X address %u/%u/%u bias %.2f lod %.1f..%.1f\n",
                d->filter, d->address_u, d->address_v, d->address_w, d->mip_lod_bias,
                d->min_lod, d->max_lod);
    return s;
}

static void v_blend_state_destroy(RhiBlendState *s)   { if (V.blend == s) V.blend = NULL; free(s); }
static void v_depth_state_destroy(RhiDepthState *s)   { if (V.depth == s) V.depth = NULL; free(s); }
static void v_raster_state_destroy(RhiRasterState *s) { if (V.raster == s) V.raster = NULL; free(s); }

static void v_sampler_destroy(RhiSampler *s)
{
    uint32_t i;
    for (i = 0; i < MAX_TEX; i++)
        if (V.smp[i] == s)
            V.smp[i] = NULL;
    trash(T_SAMPLER, (uint64_t)s->s, NULL);
    free(s);
}

/* ---- binding --------------------------------------------------------------------------------------------- */

static void v_set_render_target(RhiView *color, RhiView *depth)
{
    if (color == V.rt_color && depth == V.rt_depth)
        return;
    /* The open scope stays open until something is drawn on the new
     * targets (begin_rendering). A clear waiting for the old ones cannot
     * wait any longer: it gets its scope now. RECOMP_VK_EAGER_TARGETS=1
     * ends the scope here, as it used to. */
    if (V.pend.c || V.pend.d || eager_targets())
        end_rendering();
    V.rt_color = color;
    V.rt_depth = depth;
}

static void v_output_save(RhiOutputState *s)
{
    uint32_t i;
    s->color = V.rt_color;
    s->depth = V.rt_depth;
    s->viewport_count = V.nvp;
    for (i = 0; i < V.nvp && i < 16; i++)
        s->viewports[i] = V.vp[i];
}

static void v_set_viewports(uint32_t n, const RhiViewport *vps)
{
    uint32_t i;
    if (n > 16) n = 16;
    for (i = 0; i < n; i++)
        V.vp[i] = vps[i];
    V.nvp = n;
}

static void v_output_restore(RhiOutputState *s)
{
    v_set_render_target((RhiView *)s->color, (RhiView *)s->depth);
    if (s->viewport_count)
        v_set_viewports(s->viewport_count, s->viewports);
    s->color = s->depth = NULL;
}

static int v_output_color_is(const RhiOutputState *s, const RhiView *v)
{
    return v && s->color == (const void *)v;
}

static void v_set_scissor(const RhiRect *r)                  { V.scissor = *r; }
static void v_set_topology(uint32_t t)                       { V.topology = t; }
static void v_set_vertex_layout(RhiVertexLayout *l)          { V.layout = l; }

static void v_set_vertex_buffer(uint32_t slot, RhiBuffer *b, uint32_t stride, uint32_t offset)
{
    if (slot >= MAX_VB)
        return;
    V.vb[slot].b = b;
    V.vb[slot].stride = stride;
    V.vb[slot].offset = offset;
}

static void v_set_index_buffer(RhiBuffer *b, uint32_t bits, uint32_t offset)
{
    V.ib = b;
    V.ib_bits = bits;
    V.ib_offset = offset;
}

static void v_set_shader(uint32_t stage, RhiShader *s)
{
    if (stage == RHI_STAGE_VERTEX) V.vs = s;
    else V.ps = s;
}

static void v_set_uniform_buffers(uint32_t stage, uint32_t slot, uint32_t n, RhiBuffer *const *b)
{
    uint32_t i;
    for (i = 0; i < n && slot + i < MAX_UBO; i++)
        V.ubo[stage == RHI_STAGE_VERTEX ? 0 : 1][slot + i] = b[i];
}

static void v_set_textures(uint32_t slot, uint32_t n, RhiView *const *v)
{
    uint32_t i;
    for (i = 0; i < n && slot + i < MAX_TEX; i++) {
        V.tex[slot + i] = v[i];
        pass_read(v[i]);
    }
}

static void v_set_samplers(uint32_t slot, uint32_t n, RhiSampler *const *s)
{
    uint32_t i;
    for (i = 0; i < n && slot + i < MAX_TEX; i++)
        V.smp[slot + i] = s[i];
}

static void v_set_blend_state(RhiBlendState *s, const float *factor, uint32_t mask)
{
    V.blend = s;
    if (factor)
        memcpy(V.blend_factor, factor, sizeof V.blend_factor);
    else
        V.blend_factor[0] = V.blend_factor[1] = V.blend_factor[2] = V.blend_factor[3] = 1.0f;
    V.sample_mask = mask;
}

static void v_set_depth_state(RhiDepthState *s, uint32_t ref) { V.depth = s; V.stencil_ref = ref; }
static void v_set_raster_state(RhiRasterState *s)             { V.raster = s; }

/* ---- pipelines (section 4.5) ------------------------------------------------------------------------------ */

static VkBlendFactor vk_blend(uint32_t b)
{
    switch (b) {
    case RHI_BLEND_ZERO:           return VK_BLEND_FACTOR_ZERO;
    case RHI_BLEND_SRC_COLOR:      return VK_BLEND_FACTOR_SRC_COLOR;
    case RHI_BLEND_INV_SRC_COLOR:  return VK_BLEND_FACTOR_ONE_MINUS_SRC_COLOR;
    case RHI_BLEND_SRC_ALPHA:      return VK_BLEND_FACTOR_SRC_ALPHA;
    case RHI_BLEND_INV_SRC_ALPHA:  return VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
    case RHI_BLEND_DEST_ALPHA:     return VK_BLEND_FACTOR_DST_ALPHA;
    case RHI_BLEND_INV_DEST_ALPHA: return VK_BLEND_FACTOR_ONE_MINUS_DST_ALPHA;
    case RHI_BLEND_DEST_COLOR:     return VK_BLEND_FACTOR_DST_COLOR;
    case RHI_BLEND_INV_DEST_COLOR: return VK_BLEND_FACTOR_ONE_MINUS_DST_COLOR;
    case RHI_BLEND_SRC_ALPHA_SAT:  return VK_BLEND_FACTOR_SRC_ALPHA_SATURATE;
    case RHI_BLEND_FACTOR:         return VK_BLEND_FACTOR_CONSTANT_COLOR;
    case RHI_BLEND_INV_FACTOR:     return VK_BLEND_FACTOR_ONE_MINUS_CONSTANT_COLOR;
    default:                       return VK_BLEND_FACTOR_ONE;
    }
}

static VkBlendOp vk_blend_op(uint32_t op)
{
    switch (op) {
    case RHI_BLEND_OP_SUBTRACT:     return VK_BLEND_OP_SUBTRACT;
    case RHI_BLEND_OP_REV_SUBTRACT: return VK_BLEND_OP_REVERSE_SUBTRACT;
    case RHI_BLEND_OP_MIN:          return VK_BLEND_OP_MIN;
    case RHI_BLEND_OP_MAX:          return VK_BLEND_OP_MAX;
    default:                        return VK_BLEND_OP_ADD;
    }
}

/* RHI_CMP_* and RHI_STENCIL_* are D3D11's numbers, one above Vulkan's. */
static VkCompareOp vk_cmp(uint32_t c)       { return c ? (VkCompareOp)(c - 1) : VK_COMPARE_OP_ALWAYS; }
static VkStencilOp vk_stencil(uint32_t o)   { return o ? (VkStencilOp)(o - 1) : VK_STENCIL_OP_KEEP; }

static uint32_t topo_class(uint32_t t)
{
    return t == RHI_TOPOLOGY_POINTS ? 0 : (t == RHI_TOPOLOGY_LINES || t == RHI_TOPOLOGY_LINE_STRIP) ? 1 : 2;
}

static VkPrimitiveTopology vk_topology(uint32_t t)
{
    switch (t) {
    case RHI_TOPOLOGY_POINTS:         return VK_PRIMITIVE_TOPOLOGY_POINT_LIST;
    case RHI_TOPOLOGY_LINES:          return VK_PRIMITIVE_TOPOLOGY_LINE_LIST;
    case RHI_TOPOLOGY_LINE_STRIP:     return VK_PRIMITIVE_TOPOLOGY_LINE_STRIP;
    case RHI_TOPOLOGY_TRIANGLE_STRIP: return VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP;
    default:                          return VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
    }
}

static const RhiBlendDesc *blend_desc(void)
{
    static RhiBlendDesc def;
    if (V.blend)
        return &V.blend->d;
    def.enable = 0;
    def.src = def.src_alpha = RHI_BLEND_ONE;
    def.dst = def.dst_alpha = RHI_BLEND_ZERO;
    def.op = def.op_alpha = RHI_BLEND_OP_ADD;
    def.write_mask = RHI_WRITE_ALL;
    return &def;
}

static const RhiRasterDesc *raster_desc(void)
{
    static RhiRasterDesc def;
    if (V.raster)
        return &V.raster->d;
    def.fill = RHI_FILL_SOLID;
    def.cull = RHI_CULL_BACK;
    def.depth_clip = 1;
    return &def;
}

static const RhiDepthDesc *depth_desc(void)
{
    static RhiDepthDesc def;
    if (V.depth)
        return &V.depth->d;
    def.depth_enable = 1;
    def.depth_write = 1;
    def.depth_func = RHI_CMP_LESS;
    def.stencil_read_mask = def.stencil_write_mask = 0xFF;
    def.front.fail = def.front.depth_fail = def.front.pass = RHI_STENCIL_KEEP;
    def.front.func = RHI_CMP_ALWAYS;
    def.back = def.front;
    return &def;
}

/* Section 4.4 -- and where it was wrong. The raster description's
 * front_ccw keeps D3D11's meaning (d3d8_states.c's CW/CCW-to-cull mapping
 * belongs to the D3D8 semantics and is not touched). The negative viewport
 * height in apply_dynamic_state makes the framebuffer image the one D3D
 * draws, so a triangle winds on the screen exactly as it does under D3D11,
 * and Vulkan decides facing in those same framebuffer coordinates (y down):
 * its CLOCKWISE is D3D's clockwise. No inversion is needed; the plan's
 * "invert frontFace to pay for the viewport" held only against an unflipped
 * viewport, and adding it culled TimeSplitters 2's tunnel walls away. */
static VkFrontFace raster_front_face(const RhiRasterDesc *r)
{
    return r->front_ccw ? VK_FRONT_FACE_COUNTER_CLOCKWISE : VK_FRONT_FACE_CLOCKWISE;
}

static uint64_t hash_key(const PipeKey *k)
{
    const uint8_t *p = (const uint8_t *)k;
    uint64_t h = 1469598103934665603ull;
    size_t i;
    for (i = 0; i < sizeof *k; i++) {
        h ^= p[i];
        h *= 1099511628211ull;
    }
    return h;
}

static Pipe **pipe_slot(const PipeKey *k)
{
    uint64_t h = hash_key(k);
    uint32_t i = (uint32_t)h & (V.pipe_cap - 1);
    for (;;) {
        Pipe **s = &V.pipes[i];
        if (!*s || memcmp(&(*s)->key, k, sizeof *k) == 0)
            return s;
        i = (i + 1) & (V.pipe_cap - 1);
    }
}

static int pipes_grow(void)
{
    Pipe **old = V.pipes;
    uint32_t cap = V.pipe_cap, i;

    V.pipe_cap = cap ? cap * 2 : 256;
    V.pipes = calloc(V.pipe_cap, sizeof *V.pipes);
    if (!V.pipes) {
        V.pipes = old;
        V.pipe_cap = cap;
        return 0;
    }
    for (i = 0; i < cap; i++)
        if (old[i])
            *pipe_slot(&old[i]->key) = old[i];
    free(old);
    return 1;
}

static int same_semantic(const ReflIO *a, const char *sem, uint32_t index)
{
    return a->index == index && strcmp(a->sem, sem) == 0;
}

/* The pixel shader's inputs, moved to the locations the vertex shader
 * writes the same semantics at. DXC numbers each stage's varyings in its
 * own declaration order, and D3D11 links by semantic, so a pixel shader
 * that declares fewer inputs, or in another order, would otherwise read
 * the wrong ones. */
static VkShaderModule linked_ps_module(const RhiShader *vs, const RhiShader *ps)
{
    VkShaderModuleCreateInfo ci = { VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO };
    VkShaderModule m = VK_NULL_HANDLE;
    uint32_t *code;
    uint32_t i, k, spare = 31;
    int changed = 0;

    code = malloc(ps->words * 4);
    if (!code)
        return VK_NULL_HANDLE;
    memcpy(code, ps->code, ps->words * 4);
    for (i = 0; i < ps->nin; i++) {
        const ReflIO *in = &ps->in[i];
        uint32_t loc = spare;
        for (k = 0; k < vs->nout; k++)
            if (same_semantic(&vs->out[k], in->sem, in->index)) {
                loc = vs->out[k].location;
                break;
            }
        if (k == vs->nout)
            spare--;                    /* read, never written: somewhere nothing aliases */
        if (in->loc_word && code[in->loc_word] != loc) {
            code[in->loc_word] = loc;
            changed = 1;
        }
    }
    if (trace_on())
        fprintf(stderr, "[VKTRACE] link vs %llu ps %llu: %s\n", (unsigned long long)vs->id,
                (unsigned long long)ps->id, changed ? "pixel inputs moved" : "already agree");
    if (!changed) {
        free(code);
        return VK_NULL_HANDLE;          /* the pixel shader's own module will do */
    }
    ci.codeSize = ps->words * 4;
    ci.pCode = code;
    vkCreateShaderModule(V.dev, &ci, NULL, &m);
    free(code);
    return m;
}

static void add_refl(Pipe *p, const RhiShader *s)
{
    uint32_t i, k;
    if (!s)
        return;
    for (i = 0; i < s->nb; i++) {
        for (k = 0; k < p->nb; k++)
            if (p->b[k].binding == s->b[i].binding)
                break;
        if (k < p->nb) {
            if (s->b[i].block_size > p->b[k].block_size)
                p->b[k].block_size = s->b[i].block_size;
            continue;
        }
        if (p->nb < MAX_REFL * 2)
            p->b[p->nb++] = s->b[i];
    }
}

static Pipe *build_pipeline(const PipeKey *key)
{
    VkPipelineShaderStageCreateInfo st[2];
    VkVertexInputBindingDescription vb[MAX_VB];
    VkVertexInputAttributeDescription va[32];
    VkPipelineVertexInputStateCreateInfo vi = { VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO };
    VkPipelineInputAssemblyStateCreateInfo ia = { VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO };
    VkPipelineViewportStateCreateInfo vps = { VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO };
    VkPipelineRasterizationStateCreateInfo rs = { VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO };
    VkPipelineMultisampleStateCreateInfo ms = { VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO };
    VkPipelineDepthStencilStateCreateInfo ds = { VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO };
    VkPipelineColorBlendAttachmentState ba;
    VkPipelineColorBlendStateCreateInfo cb = { VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO };
    static const VkDynamicState dyn[] = {
        VK_DYNAMIC_STATE_VIEWPORT_WITH_COUNT, VK_DYNAMIC_STATE_SCISSOR_WITH_COUNT,
        VK_DYNAMIC_STATE_CULL_MODE, VK_DYNAMIC_STATE_FRONT_FACE, VK_DYNAMIC_STATE_PRIMITIVE_TOPOLOGY,
        VK_DYNAMIC_STATE_DEPTH_TEST_ENABLE, VK_DYNAMIC_STATE_DEPTH_WRITE_ENABLE,
        VK_DYNAMIC_STATE_DEPTH_COMPARE_OP, VK_DYNAMIC_STATE_STENCIL_TEST_ENABLE,
        VK_DYNAMIC_STATE_STENCIL_OP, VK_DYNAMIC_STATE_STENCIL_COMPARE_MASK,
        VK_DYNAMIC_STATE_STENCIL_WRITE_MASK, VK_DYNAMIC_STATE_STENCIL_REFERENCE,
        VK_DYNAMIC_STATE_DEPTH_BIAS, VK_DYNAMIC_STATE_DEPTH_BIAS_ENABLE,
        VK_DYNAMIC_STATE_BLEND_CONSTANTS, VK_DYNAMIC_STATE_VERTEX_INPUT_BINDING_STRIDE,
        VK_DYNAMIC_STATE_PRIMITIVE_RESTART_ENABLE,
    };
    VkPipelineDynamicStateCreateInfo dy = { VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO };
    VkPipelineRenderingCreateInfo ri = { VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO };
    VkGraphicsPipelineCreateInfo gci = { VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO };
    VkShaderModule linked = VK_NULL_HANDLE;
    const RhiShader *vs = V.vs, *ps = V.ps;
    const RhiVertexLayout *l = V.layout;
    uint32_t nst = 0, nva = 0, i, k;
    uint32_t slot_off[MAX_VB];
    Pipe *p = calloc(1, sizeof *p);

    if (!p)
        return NULL;
    p->key = *key;
    add_refl(p, vs);
    add_refl(p, ps);
    for (i = 0; i < p->nb; i++)
        if (!binding_declared(p->b[i].binding, p->b[i].kind)) {
            fprintf(stderr, "[RHI] vulkan: a shader uses binding %u, which the descriptor set "
                            "does not declare (rhi_vulkan_bindings.h)\n", p->b[i].binding);
            return p;                   /* p->pipe stays null: the draw is skipped */
        }

    memset(st, 0, sizeof st);
    st[nst].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    st[nst].stage = VK_SHADER_STAGE_VERTEX_BIT;
    st[nst].module = vs->module;
    st[nst++].pName = vs->entry;
    if (ps) {
        linked = linked_ps_module(vs, ps);
        st[nst].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
        st[nst].stage = VK_SHADER_STAGE_FRAGMENT_BIT;
        st[nst].module = linked ? linked : ps->module;
        st[nst++].pName = ps->entry;
    }

    /* Vertex input: each element goes to the location the vertex shader
     * reads its semantic at; strides are dynamic state. */
    memset(slot_off, 0, sizeof slot_off);
    for (i = 0; l && i < l->n && nva < 32; i++) {
        const RhiVertexElement *e = &l->e[i];
        char sem[40];
        uint32_t idx = e->semantic_index, off, loc = 0xFFFFFFFFu, j;
        size_t n;
        if (e->slot >= MAX_VB)
            continue;
        off = e->offset == RHI_APPEND ? slot_off[e->slot] : e->offset;
        slot_off[e->slot] = off + rhi_format_row_pitch(e->format, 1);
        n = strlen(e->semantic);
        if (n >= sizeof sem) n = sizeof sem - 1;
        for (j = 0; j < n; j++)
            sem[j] = (char)toupper((unsigned char)e->semantic[j]);
        sem[n] = 0;
        for (k = 0; k < vs->nin; k++)
            if (same_semantic(&vs->in[k], sem, idx)) {
                loc = vs->in[k].location;
                break;
            }
        if (trace_on())
            fprintf(stderr, "[VKTRACE] pipeline input %s%u slot %u fmt %u offset %u -> location %d\n",
                    sem, idx, e->slot, (unsigned)e->format, off, (int)loc);
        if (loc == 0xFFFFFFFFu)
            continue;                   /* D3D11 lets a layout carry what the shader ignores */
        va[nva].location = loc;
        va[nva].binding = e->slot;
        va[nva].format = vk_format(e->format);
        va[nva].offset = off;
        nva++;
        for (k = 0; k < p->nvb; k++)
            if (p->vb_slots[k] == e->slot)
                break;
        if (k == p->nvb)
            p->vb_slots[p->nvb++] = e->slot;
    }
    for (k = 0; k < p->nvb; k++) {
        vb[k].binding = p->vb_slots[k];
        vb[k].stride = 0;
        vb[k].inputRate = VK_VERTEX_INPUT_RATE_VERTEX;
    }
    vi.vertexBindingDescriptionCount = p->nvb;
    vi.pVertexBindingDescriptions = vb;
    vi.vertexAttributeDescriptionCount = nva;
    vi.pVertexAttributeDescriptions = va;
    ia.topology = key->topo_class == 0 ? VK_PRIMITIVE_TOPOLOGY_POINT_LIST
                : key->topo_class == 1 ? VK_PRIMITIVE_TOPOLOGY_LINE_LIST
                                       : VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
    rs.polygonMode = key->fill == RHI_FILL_WIREFRAME && V.feat_fill ? VK_POLYGON_MODE_LINE
                                                                    : VK_POLYGON_MODE_FILL;
    rs.depthClampEnable = key->depth_clamp && V.feat_depth_clamp;
    rs.lineWidth = 1.0f;
    ms.rasterizationSamples = (VkSampleCountFlagBits)(key->samples ? key->samples : 1);
    ms.pSampleMask = &p->key.sample_mask;
    ms.alphaToCoverageEnable = key->blend.alpha_to_coverage ? VK_TRUE : VK_FALSE;
    memset(&ba, 0, sizeof ba);
    ba.blendEnable = key->blend.enable ? VK_TRUE : VK_FALSE;
    ba.srcColorBlendFactor = vk_blend(key->blend.src);
    ba.dstColorBlendFactor = vk_blend(key->blend.dst);
    ba.colorBlendOp = vk_blend_op(key->blend.op);
    ba.srcAlphaBlendFactor = vk_blend(key->blend.src_alpha);
    ba.dstAlphaBlendFactor = vk_blend(key->blend.dst_alpha);
    ba.alphaBlendOp = vk_blend_op(key->blend.op_alpha);
    /* No pixel shader writes no colour, as under D3D11. */
    ba.colorWriteMask = key->ps ? (key->blend.write_mask & 0xF) : 0;
    cb.attachmentCount = key->color ? 1 : 0;
    cb.pAttachments = &ba;
    dy.dynamicStateCount = sizeof dyn / sizeof dyn[0];
    dy.pDynamicStates = dyn;
    ri.viewMask = key->view_mask;
    ri.colorAttachmentCount = key->color ? 1 : 0;
    ri.pColorAttachmentFormats = &p->key.color;
    ri.depthAttachmentFormat = key->depth;
    ri.stencilAttachmentFormat = has_stencil(key->depth) ? key->depth : VK_FORMAT_UNDEFINED;
    gci.pNext = &ri;
    gci.stageCount = nst;
    gci.pStages = st;
    gci.pVertexInputState = &vi;
    gci.pInputAssemblyState = &ia;
    gci.pViewportState = &vps;
    gci.pRasterizationState = &rs;
    gci.pMultisampleState = &ms;
    gci.pDepthStencilState = &ds;
    gci.pColorBlendState = &cb;
    gci.pDynamicState = &dy;
    gci.layout = V.pipe_layout;
    if (V.vk11) {
        gci.pNext = NULL;
        gci.renderPass = rp_plain(key->color, key->depth, key->samples, key->view_mask, key->fdm);
        if (gci.renderPass == VK_NULL_HANDLE) {
            if (linked)
                vkDestroyShaderModule(V.dev, linked, NULL);
            return p;                   /* no pipeline: its draws are skipped */
        }
    } else if (key->fdm) {
        gci.flags |= VK_PIPELINE_CREATE_RENDERING_FRAGMENT_DENSITY_MAP_ATTACHMENT_BIT_EXT;
    }
    {
        /* A pipeline for an anti-aliased scope says so (begin_rendering). */
        static VkMultisampledRenderToSingleSampledInfoEXT mi;
        if (key->msrtss) {
            memset(&mi, 0, sizeof mi);
            mi.sType = VK_STRUCTURE_TYPE_MULTISAMPLED_RENDER_TO_SINGLE_SAMPLED_INFO_EXT;
            mi.multisampledRenderToSingleSampledEnable = VK_TRUE;
            mi.rasterizationSamples = (VkSampleCountFlagBits)key->samples;
            mi.pNext = ri.pNext;
            ri.pNext = &mi;
        }
    }
    if (vkCreateGraphicsPipelines(V.dev, V.pcache, 1, &gci, NULL, &p->pipe) != VK_SUCCESS) {
        static int said;
        if (said++ < 10)
            fprintf(stderr, "[RHI] vulkan: a pipeline could not be built; its draws are skipped\n");
        p->pipe = VK_NULL_HANDLE;
    }
    if (linked)
        vkDestroyShaderModule(V.dev, linked, NULL);
    return p;
}

static Pipe *find_pipeline(void)
{
    PipeKey k;
    Pipe **s;
    const RhiRasterDesc *r = raster_desc();

    memset(&k, 0, sizeof k);
    k.vs = V.vs->id;
    k.ps = V.ps ? V.ps->id : 0;
    k.layout = V.layout ? V.layout->id : 0;
    k.blend = *blend_desc();
    k.sample_mask = V.sample_mask;
    k.fill = r->fill;
    k.depth_clamp = !r->depth_clip;
    /* The target view's format, which dynamic rendering requires the
     * pipeline's to match: an sRGB image of a headset's, drawn through a
     * UNORM view, is drawn by the same pipelines as the scene's own UNORM
     * image (the image's format here gave the copies onto the headset's
     * images pipelines of their own, against the rule). */
    k.color = !V.rt_color ? VK_FORMAT_UNDEFINED
            : V.rt_color->format ? V.rt_color->format : image_format(V.rt_color->image);
    /* The scope's depth, which is the bound one except for a draw kept in
     * a scope without it (depth_free_join). */
    k.depth = V.scope_d ? V.scope_d->image->format : VK_FORMAT_UNDEFINED;
    k.samples = V.rt_color ? V.rt_color->image->desc.samples
                           : V.rt_depth ? V.rt_depth->image->desc.samples : 1;
    k.topo_class = topo_class(V.topology);
    k.view_mask = V.view_mask;          /* prepare_draw has begun the scope */
    k.fdm = (uint32_t)V.scope_fdm;
    if (V.scope_msaa) {
        k.samples = V.scope_msaa;
        k.msrtss = 1;
    }
    if (!k.color)
        memset(&k.blend, 0, sizeof k.blend);
    /* Most batches reuse a small set of pipelines. Skip the byte-wise
     * hash on hits. Compare every byte, including scope and MSAA state.
     * Individual Pipe allocations live until the device is destroyed. */
    unsigned slot = (unsigned)(k.vs * 31u + k.ps * 17u + k.layout * 7u +
                               k.topo_class + k.samples * 3u + k.view_mask) & 63u;
    Pipe *recent = V.recent[slot];
    if (recent && !memcmp(&recent->key, &k, sizeof k))
        return recent;
    if (V.npipes * 10 >= V.pipe_cap * 7 && !pipes_grow())
        return NULL;
    s = pipe_slot(&k);
    if (!*s) {
#ifdef __ANDROID__
        double start = stats_now_ms();
#endif
        *s = build_pipeline(&k);
#ifdef __ANDROID__
        double built = stats_now_ms();
#endif
        if (*s) {
            V.npipes++;
            /* Saved as it grows too, not only at shutdown: a run that is
             * killed or crashes never reaches the destroy path. */
            if (!g_xr_set && V.npipes % 32 == 0)
                pcache_save(0);
        }
#ifdef __ANDROID__
        double snapshot = stats_now_ms() - built;
        if (built - start >= 4.0 || snapshot >= 4.0) {
            static unsigned slow;
            if (++slow <= 24 || slow % 100 == 0)
                fprintf(stderr, "[RHI] Vulkan frame %llu: pipeline %u (vs %u ps %u, %ux, fdm %u) "
                        "build %.2f ms, cache snapshot %.2f ms\n",
                        (unsigned long long)V.frame_no, V.npipes, (unsigned)k.vs, (unsigned)k.ps,
                        (unsigned)k.samples, (unsigned)k.fdm, built - start, snapshot);
        }
#endif
    }
    V.recent[slot] = *s;
    return *s;
}

/* ---- drawing ------------------------------------------------------------------------------------------------ */

/* A constant buffer's contents where this draw can read them: snapshotted
 * into this frame's ring when they changed or when the last snapshot was
 * in an older frame's ring. `need` is the size the shader declares, which
 * can exceed the buffer's (the fixed-function path binds its 256-byte
 * lighting buffer where a vertex program declares 3,072; section 4.2). */
static int ubo_range(RhiBuffer *b, uint32_t need, VkDescriptorBufferInfo *out)
{
    VkDeviceSize range;
    if (!b) {
        out->buffer = V.zero_b;
        out->offset = 0;
        out->range = need ? need : 16;
        return 1;
    }
    range = b->desc.size > need ? b->desc.size : need;
    if (b->dirty || b->snap_frame != V.frame_no + 1 || b->snap_range < range) {
        uint8_t *p = ring_alloc(range, V.props.limits.minUniformBufferOffsetAlignment,
                                &b->snap_b, &b->snap_off);
        if (!p)
            return 0;
        memcpy(p, b->shadow, b->desc.size);
        if (range > b->desc.size)
            memset(p + b->desc.size, 0, (size_t)(range - b->desc.size));
        b->snap_range = range;
        b->snap_frame = V.frame_no + 1;
        b->dirty = 0;
    }
    out->buffer = b->snap_b;
    out->offset = b->snap_off;
    out->range = range;
    return 1;
}

static RhiView *dummy_for(const Refl *r)
{
    if (r->ms)
        return V.dummy_view[4];
    if (r->dim == 3 /* Cube */)
        return V.dummy_view[2];
    if (r->dim == 2 /* 3D */)
        return V.dummy_view[3];
    return r->arrayed ? V.dummy_view[1] : V.dummy_view[0];
}

static int view_fits(const RhiView *v, const Refl *r)
{
    if (!v || v->kind != RHI_VIEW_SAMPLED || v->swapchain)
        return 0;
    if ((v->image->desc.samples > 1) != (r->ms != 0))
        return 0;
    switch (v->type) {
    case VK_IMAGE_VIEW_TYPE_CUBE:     return r->dim == 3 && !r->arrayed;
    case VK_IMAGE_VIEW_TYPE_3D:       return r->dim == 2;
    case VK_IMAGE_VIEW_TYPE_2D_ARRAY: return r->dim == 1 && r->arrayed;
    case VK_IMAGE_VIEW_TYPE_2D:       return r->dim == 1 && !r->arrayed;
    default:                          return 0;
    }
}

/* What a draw's pipeline reads, from what is bound: a write for each of
 * its bindings (the info arrays hold what they point at). */
static int gather_descriptors(const Pipe *p, VkWriteDescriptorSet *w, VkDescriptorBufferInfo *bi,
                              VkDescriptorImageInfo *ii, uint32_t *count)
{
    uint32_t i, n = 0;

    for (i = 0; i < p->nb; i++) {
        const Refl *r = &p->b[i];
        memset(&w[n], 0, sizeof w[n]);
        w[n].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
        w[n].dstBinding = r->binding;
        w[n].descriptorCount = 1;
        if (r->kind == 1) {
            uint32_t stage = r->binding >= RHI_VK_PS_UNIFORM_BASE ? 1 : 0;
            uint32_t slot = r->binding - (stage ? RHI_VK_PS_UNIFORM_BASE : RHI_VK_VS_UNIFORM_BASE);
            if (!ubo_range(slot < MAX_UBO ? V.ubo[stage][slot] : NULL, r->block_size, &bi[n]))
                return 0;
            if (trace_on()) {
                RhiBuffer *ub = slot < MAX_UBO ? V.ubo[stage][slot] : NULL;
                fprintf(stderr, "[VKTRACE] draw binds %s b%u: %s size %u, shader declares %u\n",
                        stage ? "pixel" : "vertex", slot, ub ? "buffer" : "NONE",
                        ub ? ub->desc.size : 0, r->block_size);
            }
            w[n].descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
            w[n].pBufferInfo = &bi[n];
        } else if (r->kind == 2) {
            uint32_t slot = r->binding - RHI_VK_TEXTURE_BASE;
            RhiView *v = slot < MAX_TEX ? V.tex[slot] : NULL;
            /* D3D11 unbinds a view that is also the render target; reading
             * it as zeros is what the title saw there. */
            if (v && ((V.rt_color && v->image == V.rt_color->image) ||
                      (V.rt_depth && v->image == V.rt_depth->image)))
                v = NULL;
            if (trace_on())
                fprintf(stderr, "[VKTRACE] draw binds t%u: %s image %p %ux%u fmt %u\n", slot,
                        !v ? "NULL" : view_fits(v, r) ? "view" : "MISFIT", v ? (void *)v->image : NULL,
                        v ? v->image->desc.width : 0, v ? v->image->desc.height : 0,
                        v ? (unsigned)v->image->desc.format : 0);
            if (!view_fits(v, r))
                v = dummy_for(r);
            if (!v)
                return 0;
            ii[n].sampler = VK_NULL_HANDLE;
            ii[n].imageView = v->view;
            ii[n].imageLayout = v->image->steady;
            w[n].descriptorType = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE;
            w[n].pImageInfo = &ii[n];
        } else {
            uint32_t slot = r->binding - RHI_VK_SAMPLER_BASE;
            RhiSampler *s = slot < MAX_TEX ? V.smp[slot] : NULL;
            ii[n].sampler = s ? s->s : V.default_sampler;
            if (trace_on())
                fprintf(stderr, "[VKTRACE] draw binds sampler s%u: %s filter 0x%X address %u/%u\n",
                        slot, s ? "bound" : "DEFAULT", s ? s->d.filter : 0x15u,
                        s ? s->d.address_u : 3u, s ? s->d.address_v : 3u);
            ii[n].imageView = VK_NULL_HANDLE;
            ii[n].imageLayout = VK_IMAGE_LAYOUT_UNDEFINED;
            w[n].descriptorType = VK_DESCRIPTOR_TYPE_SAMPLER;
            w[n].pImageInfo = &ii[n];
        }
        n++;
    }
    *count = n;
    return 1;
}

static uint32_t ds_hash(const uint64_t *k, uint32_t n)
{
    uint64_t h = 0x9E3779B97F4A7C15ull;
    uint32_t i;

    for (i = 0; i < n; i++) {
        h ^= k[i];
        h *= 0xFF51AFD7ED558CCDull;
        h ^= h >> 32;
    }
    return (uint32_t)h;
}

static VkDescriptorSet ds_alloc(DsCache *c)
{
    VkDescriptorSetAllocateInfo ai = { VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO };
    VkDescriptorSet set = VK_NULL_HANDLE;

    ai.descriptorSetCount = 1;
    ai.pSetLayouts = &V.set_layout;
    for (;;) {
        if (c->cur < c->npool) {
            ai.descriptorPool = c->pool[c->cur];
            if (vkAllocateDescriptorSets(V.dev, &ai, &set) == VK_SUCCESS)
                return set;
            c->cur++;
            continue;
        }
        {
            /* Another pool: as many of each kind as a full set has. */
            VkDescriptorPoolSize ps[3];
            VkDescriptorPoolCreateInfo pci = { VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO };
            VkDescriptorPool *np = realloc(c->pool, (c->npool + 1) * sizeof *np);
            if (!np)
                return VK_NULL_HANDLE;
            c->pool = np;
            ps[0].type = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC;
            ps[0].descriptorCount = DS_POOL_SETS * (uint32_t)(sizeof g_ubo_bindings / sizeof g_ubo_bindings[0]);
            ps[1].type = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE;
            ps[1].descriptorCount = DS_POOL_SETS * (uint32_t)(sizeof g_tex_slots / sizeof g_tex_slots[0]);
            ps[2].type = VK_DESCRIPTOR_TYPE_SAMPLER;
            ps[2].descriptorCount = ps[1].descriptorCount;
            pci.maxSets = DS_POOL_SETS;
            pci.poolSizeCount = 3;
            pci.pPoolSizes = ps;
            if (vkCreateDescriptorPool(V.dev, &pci, NULL, &c->pool[c->npool]) != VK_SUCCESS)
                return VK_NULL_HANDLE;
            c->npool++;
        }
    }
}

/* The draw's descriptors: pushed, or (V.use_sets) a set found or made for
 * this frame slot and bound with the constant buffers' offsets. A set is
 * keyed by every resource it names (the constant buffers by their ring
 * chunk and size, not their place in it, which is the dynamic offset), so
 * a frame makes one for each texture and sampler combination it draws
 * with, and a draw that changes only constants binds the same set again,
 * or nothing when the offsets are the same too. */
static int bind_descriptors(const Pipe *p)
{
    enum { NU = sizeof g_ubo_bindings / sizeof g_ubo_bindings[0] };
    VkWriteDescriptorSet w[MAX_REFL * 2 + NU];
    VkDescriptorBufferInfo bi[MAX_REFL * 2 + NU];
    VkDescriptorImageInfo ii[MAX_REFL * 2 + NU];
    uint64_t key[(MAX_REFL * 2 + NU) * 2];
    uint32_t offs[NU], i, k, n = 0, nk = 0, used = 0, h;
    DsCache *c;
    VkDescriptorSet set = VK_NULL_HANDLE;
    int32_t at;

    if (!gather_descriptors(p, w, bi, ii, &n))
        return 0;
    if (!V.use_sets) {
        if (n)
            vkCmdPushDescriptorSetKHR(cmd(), VK_PIPELINE_BIND_POINT_GRAPHICS, V.pipe_layout, 0, n, w);
        return 1;
    }
    /* The constant buffers become dynamic: their offset moves out of the
     * set, and every one the layout has is written (the zero buffer where
     * the pipeline reads none), since each takes an offset. */
    memset(offs, 0, sizeof offs);
    for (i = 0; i < n; i++) {
        if (w[i].descriptorType != VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER)
            continue;
        for (k = 0; k < NU; k++)
            if (g_ubo_bindings[k] == w[i].dstBinding) {
                offs[k] = (uint32_t)bi[i].offset;
                used |= 1u << k;
            }
        bi[i].offset = 0;
        w[i].descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC;
    }
    for (k = 0; k < NU; k++) {
        if (used & (1u << k))
            continue;
        memset(&w[n], 0, sizeof w[n]);
        w[n].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
        w[n].dstBinding = g_ubo_bindings[k];
        w[n].descriptorCount = 1;
        w[n].descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC;
        bi[n].buffer = V.zero_b;
        bi[n].offset = 0;
        bi[n].range = 16;
        w[n].pBufferInfo = &bi[n];
        n++;
    }
    for (i = 0; i < n; i++) {
        key[nk++] = (uint64_t)w[i].dstBinding | ((uint64_t)w[i].descriptorType << 8);
        if (w[i].descriptorType == VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC)
            key[nk++] = (uint64_t)(uintptr_t)bi[i].buffer ^ ((uint64_t)bi[i].range << 40);
        else if (w[i].descriptorType == VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE)
            key[nk++] = (uint64_t)(uintptr_t)ii[i].imageView ^ ((uint64_t)ii[i].imageLayout << 48);
        else
            key[nk++] = (uint64_t)(uintptr_t)ii[i].sampler;
    }
    c = &V.frames[V.fi].ds;
    if (!c->ready)
        ds_reset(c);
    h = ds_hash(key, nk);
    for (at = c->head[h % DS_BUCKETS]; at >= 0; at = c->e[at].next)
        if (c->e[at].hash == h && c->e[at].key_n == nk &&
            !memcmp(&c->key[c->e[at].key_at], key, nk * sizeof key[0])) {
            set = c->e[at].set;
            c->hits++;
            break;
        }
    if (set == VK_NULL_HANDLE) {
        if (c->ne == c->cap_e) {
            uint32_t cap = c->cap_e ? c->cap_e * 2 : 1024;
            DsEntry *ne = realloc(c->e, cap * sizeof *ne);
            if (!ne)
                return 0;
            c->e = ne;
            c->cap_e = cap;
        }
        if (c->nkey + nk > c->cap_key) {
            uint32_t cap = c->cap_key ? c->cap_key * 2 : 65536;
            uint64_t *nkp;
            while (cap < c->nkey + nk)
                cap *= 2;
            if (!(nkp = realloc(c->key, cap * sizeof *nkp)))
                return 0;
            c->key = nkp;
            c->cap_key = cap;
        }
        if ((set = ds_alloc(c)) == VK_NULL_HANDLE)
            return 0;
        for (i = 0; i < n; i++)
            w[i].dstSet = set;
        vkUpdateDescriptorSets(V.dev, n, w, 0, NULL);
        memcpy(&c->key[c->nkey], key, nk * sizeof key[0]);
        c->e[c->ne].hash = h;
        c->e[c->ne].key_at = c->nkey;
        c->e[c->ne].key_n = nk;
        c->e[c->ne].set = set;
        c->e[c->ne].next = c->head[h % DS_BUCKETS];
        c->head[h % DS_BUCKETS] = (int32_t)c->ne;
        c->ne++;
        c->nkey += nk;
        c->made++;
    }
    if (set != V.cur_set || memcmp(offs, V.cur_offs, sizeof offs) != 0) {
        vkCmdBindDescriptorSets(cmd(), VK_PIPELINE_BIND_POINT_GRAPHICS, V.pipe_layout, 0, 1, &set,
                                NU, offs);
        g_bind_stat.sets++;
        V.cur_set = set;
        memcpy(V.cur_offs, offs, sizeof offs);
    }
    return 1;
}

static void apply_dynamic_state(VkCommandBuffer cb)
{
    const RhiRasterDesc *r = raster_desc();
    const RhiDepthDesc *d = depth_desc();
    const RhiViewport *vp = &V.vp[0];
    VkViewport v;
    VkRect2D sc;
    int32_t x0, y0, x1, y1;

    /* Section 4.4: a negative height turns Vulkan's downward Y into D3D's.
     * Depth needs nothing: both use [0, 1]. */
    v.x = vp->x;
    v.y = vp->y + vp->height;
    v.width = vp->width;
    v.height = -vp->height;
    v.minDepth = vp->min_depth;
    v.maxDepth = vp->max_depth;

    if (r->scissor) {
        x0 = V.scissor.left; y0 = V.scissor.top; x1 = V.scissor.right; y1 = V.scissor.bottom;
    } else {
        x0 = 0; y0 = 0; x1 = (int32_t)V.area.width; y1 = (int32_t)V.area.height;
    }
    /* Inside the render area, which Vulkan requires of every draw: a
     * title's scissor may overhang its target, and a scene drawn smaller
     * (rhi_image_set_render_extent) has a smaller area than the target. */
    if (x1 > (int32_t)V.area.width) x1 = (int32_t)V.area.width;
    if (y1 > (int32_t)V.area.height) y1 = (int32_t)V.area.height;
    if (x1 < 0) x1 = 0;
    if (y1 < 0) y1 = 0;
    if (x0 < 0) x0 = 0;
    if (y0 < 0) y0 = 0;
    if (x0 > x1) x0 = x1;
    if (y0 > y1) y0 = y1;
    sc.offset.x = x0;
    sc.offset.y = y0;
    sc.extent.width = (uint32_t)(x1 - x0);
    sc.extent.height = (uint32_t)(y1 - y0);

    /* Each piece of state is set only when it differs from what the command
     * buffer already holds (V.dyn, cleared at begin_recording). The first
     * draw of a recording sets everything. */
#define DYN_CHANGED(field, value) \
    ((!V.dyn.valid || memcmp(&V.dyn.field, &(value), sizeof(value)) != 0) \
        ? (memcpy(&V.dyn.field, &(value), sizeof(value)), 1) : 0)
#define DYN_SET(field, value, ...) \
    do { if (DYN_CHANGED(field, value)) { __VA_ARGS__; } } while (0)
    {
        VkCullModeFlags cull = r->cull == RHI_CULL_FRONT ? VK_CULL_MODE_FRONT_BIT
                             : r->cull == RHI_CULL_BACK  ? VK_CULL_MODE_BACK_BIT : VK_CULL_MODE_NONE;
        VkFrontFace ff = raster_front_face(r);
        VkPrimitiveTopology topo = vk_topology(V.topology);
        VkBool32 bias_enable = (r->depth_bias || r->slope_scaled_depth_bias) ? VK_TRUE : VK_FALSE;
        float bias[3];
        VkBool32 depth_test = d->depth_enable ? VK_TRUE : VK_FALSE;
        VkBool32 depth_write = (d->depth_enable && d->depth_write) ? VK_TRUE : VK_FALSE;
        VkCompareOp depth_cmp = vk_cmp(d->depth_func);
        VkBool32 stencil_test = d->stencil_enable ? VK_TRUE : VK_FALSE;
        struct { VkStencilOp fail, pass, depth_fail; VkCompareOp cmp; } front, back;
        uint32_t read_mask = d->stencil_read_mask, write_mask = d->stencil_write_mask;
        uint32_t ref = V.stencil_ref;

        bias[0] = (float)r->depth_bias;
        bias[1] = V.feat_bias_clamp ? r->depth_bias_clamp : 0.0f;
        bias[2] = r->slope_scaled_depth_bias;
        front.fail = vk_stencil(d->front.fail); front.pass = vk_stencil(d->front.pass);
        front.depth_fail = vk_stencil(d->front.depth_fail); front.cmp = vk_cmp(d->front.func);
        back.fail = vk_stencil(d->back.fail); back.pass = vk_stencil(d->back.pass);
        back.depth_fail = vk_stencil(d->back.depth_fail); back.cmp = vk_cmp(d->back.func);

        DYN_SET(vp, v, vkCmdSetViewportWithCount(cb, 1, &v));
        DYN_SET(sc, sc, vkCmdSetScissorWithCount(cb, 1, &sc));
        DYN_SET(cull, cull, vkCmdSetCullMode(cb, cull));
        DYN_SET(front_face, ff, vkCmdSetFrontFace(cb, ff));
        DYN_SET(topo, topo, vkCmdSetPrimitiveTopology(cb, topo));
        if (!V.dyn.valid)
            vkCmdSetPrimitiveRestartEnable(cb, VK_FALSE);
        DYN_SET(bias_enable, bias_enable, vkCmdSetDepthBiasEnable(cb, bias_enable));
        DYN_SET(bias, bias, vkCmdSetDepthBias(cb, bias[0], bias[1], bias[2]));
        DYN_SET(depth_test, depth_test, vkCmdSetDepthTestEnable(cb, depth_test));
        DYN_SET(depth_write, depth_write, vkCmdSetDepthWriteEnable(cb, depth_write));
        DYN_SET(depth_cmp, depth_cmp, vkCmdSetDepthCompareOp(cb, depth_cmp));
        DYN_SET(stencil_test, stencil_test, vkCmdSetStencilTestEnable(cb, stencil_test));
        DYN_SET(front, front, vkCmdSetStencilOp(cb, VK_STENCIL_FACE_FRONT_BIT, front.fail, front.pass,
                                                front.depth_fail, front.cmp));
        DYN_SET(back, back, vkCmdSetStencilOp(cb, VK_STENCIL_FACE_BACK_BIT, back.fail, back.pass,
                                              back.depth_fail, back.cmp));
        DYN_SET(read_mask, read_mask, vkCmdSetStencilCompareMask(cb, VK_STENCIL_FACE_FRONT_AND_BACK, read_mask));
        DYN_SET(write_mask, write_mask, vkCmdSetStencilWriteMask(cb, VK_STENCIL_FACE_FRONT_AND_BACK, write_mask));
        DYN_SET(ref, ref, vkCmdSetStencilReference(cb, VK_STENCIL_FACE_FRONT_AND_BACK, ref));
        DYN_SET(blend_const, V.blend_factor, vkCmdSetBlendConstants(cb, V.blend_factor));
        V.dyn.valid = 1;
    }
#undef DYN_SET
#undef DYN_CHANGED
}

/* A draw that uses no depth -- no test, no write, no stencil -- with a
 * depth bound, while a scope with the same colour and no depth is open:
 * drawn in that scope. Such a scope follows a pass that read the depth as
 * a texture (the lights, d3d8_lights.c); opening one with the depth again
 * would load the colour and the depth back in and store both at its end,
 * for nothing the draw touches. Not while a clear waits (it goes with the
 * scope that opens). RECOMP_VK_DEPTH_FREE_JOIN=0 opens one, as before. */
static int depth_free_join(void)
{
    static int on = -1;
    const RhiDepthDesc *d;

    if (!V.rendering || V.scope_d || !V.scope_c || V.scope_c != V.rt_color || !V.rt_depth)
        return 0;
    if (V.pend.c || V.pend.d) {
        PS.unjoined[3]++;
        return 0;
    }
    /* Only where a scope with the depth would have been drawn the same
     * (begin_rendering): the same views, as large, the same samples. */
    {
        uint32_t n = V.rt_depth->layers < V.scope_c->layers ? V.rt_depth->layers : V.scope_c->layers;
        uint32_t mask = 0;
        if (g_view_limit >= 2 && n > g_view_limit)
            n = g_view_limit;
        if (V.feat_multiview && n > 1)
            mask = n >= 32 ? 0xFFFFFFFFu : (1u << n) - 1u;
        if (mask != V.view_mask || V.rt_depth->width < V.scope_c->width ||
            V.rt_depth->height < V.scope_c->height ||
            V.rt_depth->image->msrtss != V.scope_c->image->msrtss) {
            PS.unjoined[2]++;
            return 0;
        }
    }
    /* A test that always passes and writes nothing leaves the depth as
     * unused as no test does. */
    d = depth_desc();
    if (d->depth_enable && (d->depth_write || d->depth_func != RHI_CMP_ALWAYS)) {
        PS.unjoined[0]++;
        return 0;
    }
    if (d->stencil_enable) {
        PS.unjoined[1]++;
        return 0;
    }
    if (on < 0) {
        const char *v = getenv("RECOMP_VK_DEPTH_FREE_JOIN");
        on = !(v && *v && strcmp(v, "0") == 0);
        if (on)
            fprintf(stderr, "[RHI] vulkan: a draw that uses no depth is kept in an open pass without it\n");
    }
    if (on)
        PS.joined++;
    return on;
}

/* RECOMP_VK_BIND_ALWAYS=1: every draw binds its vertex and index buffers,
 * as before, whether or not they are what is bound. */
static int g_bind_always = -1;

static int prepare_draw(void)
{
    VkCommandBuffer cb;
    Pipe *p;
    uint32_t k;

    if (g_bind_always < 0)
        g_bind_always = env_on("RECOMP_VK_BIND_ALWAYS");

    if (!V.vs || (!V.rt_color && !V.rt_depth) || !V.nvp ||
        V.vp[0].width <= 0.0f || V.vp[0].height <= 0.0f)
        return 0;
    {
        /* The depth kept: a write ends a scope that keeps it; a scope this
         * draw begins keeps it only if the draw writes none. */
        int writes = draw_writes_depth(depth_desc()), ok;
        if (writes && V.scope_keep_d && V.scope_c == V.rt_color && V.scope_d == V.rt_depth)
            keep_break("a write to a kept depth");
        g_begin_writes = writes;
        ok = depth_free_join() || begin_rendering();
        g_begin_writes = 1;
        if (!ok)
            return 0;
        if (writes)
            depth_written();
    }
    PS.cur_draws++;
    p = find_pipeline();
    if (!p || !p->pipe)
        return 0;
    cb = cmd();
    g_bind_stat.draws++;
    if (p->pipe != V.cur_pipe) {
        vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, p->pipe);
        V.cur_pipe = p->pipe;
    }
    apply_dynamic_state(cb);
    for (k = 0; k < p->nvb; k++) {
        uint32_t slot = p->vb_slots[k];
        RhiBuffer *b = V.vb[slot].b;
        VkBuffer buf = V.zero_b;
        VkDeviceSize off = 0, stride = 0;
        if (b && b->nver) {
            BufVer *v = &b->ver[b->cur];
            v->used = V.submitted + 1;
            buf = v->b;
            off = V.vb[slot].offset;
            stride = V.vb[slot].stride;
        }
        if (slot < MAX_VB && V.cmd_vb[slot].set && V.cmd_vb[slot].b == buf &&
            V.cmd_vb[slot].off == off && V.cmd_vb[slot].stride == stride && !g_bind_always)
            continue;                   /* bound already, the same */
        vkCmdBindVertexBuffers2(cb, slot, 1, &buf, &off, NULL, &stride);
        g_bind_stat.vb++;
        if (slot < MAX_VB) {
            V.cmd_vb[slot].b = buf;
            V.cmd_vb[slot].off = off;
            V.cmd_vb[slot].stride = stride;
            V.cmd_vb[slot].set = 1;
        }
    }
    if (!p->nvb && !(V.cmd_vb[0].set && V.cmd_vb[0].b == V.zero_b && V.cmd_vb[0].off == 0 &&
                     V.cmd_vb[0].stride == 0 && !g_bind_always)) {
        /* Dynamic stride wants a stride bound even when nothing is read. */
        VkDeviceSize off = 0, stride = 0;
        vkCmdBindVertexBuffers2(cb, 0, 1, &V.zero_b, &off, NULL, &stride);
        V.cmd_vb[0].b = V.zero_b;
        V.cmd_vb[0].off = 0;
        V.cmd_vb[0].stride = 0;
        V.cmd_vb[0].set = 1;
    }
    return bind_descriptors(p);
}

/* A draw inside an open visibility test runs inside a query of its own:
 * a query begun in a rendering scope must end in it, and a test can span a
 * render-target change, which ends the scope. 1 when this draw is counted. */
/* Under multiview a query takes one index for each view in the mask, the
 * results spread over them as the driver likes: the test sums them all. */
static uint32_t occl_span(void)
{
    uint32_t m = V.rendering ? V.view_mask : 0, n = 0;
    for (; m; m &= m - 1)
        n++;
    return n ? n : 1;
}

static int occl_draw_begin(void)
{
    if (!V.occl_counting)
        return 0;
    if (V.occl_next + occl_span() > OCCL_QUERIES) {
        V.occl_overflow = 1;
        return 0;
    }
    vkCmdBeginQuery(cmd(), V.occl_pool, V.occl_next,
                    V.feat_precise ? VK_QUERY_CONTROL_PRECISE_BIT : 0);
    return 1;
}

static void occl_draw_end(int counted)
{
    if (counted) {
        vkCmdEndQuery(cmd(), V.occl_pool, V.occl_next);
        V.occl_next += occl_span();
    }
}

static void v_draw(uint32_t n, uint32_t first)
{
    int q;
    if (n && prepare_draw()) {
        q = occl_draw_begin();
        vkCmdDraw(cmd(), n, 1, first, 0);
        occl_draw_end(q);
    }
}

static void v_draw_indexed(uint32_t n, uint32_t first, int32_t base)
{
    BufVer *v;
    int q;
    if (!n || !V.ib || !V.ib->nver || !prepare_draw())
        return;
    v = &V.ib->ver[V.ib->cur];
    v->used = V.submitted + 1;
    if (V.cmd_ib != v->b || V.cmd_ib_off != V.ib_offset || V.cmd_ib_bits != V.ib_bits ||
        g_bind_always > 0) {
        vkCmdBindIndexBuffer(cmd(), v->b, V.ib_offset,
                             V.ib_bits == 32 ? VK_INDEX_TYPE_UINT32 : VK_INDEX_TYPE_UINT16);
        g_bind_stat.ib++;
        V.cmd_ib = v->b;
        V.cmd_ib_off = V.ib_offset;
        V.cmd_ib_bits = V.ib_bits;
    }
    q = occl_draw_begin();
    vkCmdDrawIndexed(cmd(), n, 1, first, base, 0);
    occl_draw_end(q);
}

static int v_occlusion_begin(void)
{
    if (!V.occl_pool)
        return -1;
    /* Room for a test's draws, or start the pool again: everything recorded
     * is finished first, so no query being reset is still in flight. A test
     * still waiting for its answer from before then reads as reused. */
    if (V.occl_next > OCCL_QUERIES - OCCL_QUERIES / 8) {
        flush_wait();
        vkResetQueryPool(V.dev, V.occl_pool, 0, OCCL_QUERIES);
        V.occl_next = 0;
        V.occl_gen++;
    }
    V.occl_counting = 1;
    V.occl_overflow = 0;
    V.occl_first = V.occl_next;
    return 0;
}

static void v_occlusion_end(RhiOcclusion *out)
{
    if (!V.occl_counting)
        return;
    out->first = V.occl_first;
    out->count = V.occl_next - V.occl_first;
    out->generation = V.occl_overflow ? ~V.occl_gen : V.occl_gen;
    out->serial = V.submitted + 1;      /* the recording its queries are in */
    V.occl_counting = 0;
}

static int v_occlusion_ready(const RhiOcclusion *t)
{
    if (!V.occl_pool || t->generation != V.occl_gen || !t->count)
        return 1;                       /* answered at once (no count, or reused) */
    update_completed();
    return V.completed >= t->serial;
}

static int v_occlusion_result(const RhiOcclusion *t, uint64_t *samples)
{
    uint64_t r[256];
    uint32_t done = 0;

    *samples = 0;
    if (!V.occl_pool || t->generation != V.occl_gen)
        return -1;
    if (!t->count)
        return 0;
    /* Only what is not finished yet is waited for: a finished test is read
     * without submitting the frame so far (which split it on a tiler). */
    update_completed();
    if (V.completed < t->serial)
        flush_wait();
    while (done < t->count) {
        uint32_t n = t->count - done, k;
        if (n > 256)
            n = 256;
        if (vkGetQueryPoolResults(V.dev, V.occl_pool, t->first + done, n, sizeof r, r,
                                  sizeof r[0], VK_QUERY_RESULT_64_BIT |
                                  VK_QUERY_RESULT_WAIT_BIT) != VK_SUCCESS)
            return -1;
        for (k = 0; k < n; k++)
            *samples += r[k];
        done += n;
    }
    return 0;
}

const RhiBackend rhi_vulkan_backend = {
    "vulkan",
    v_device_create, v_device_destroy, v_device_ready, v_swapchain_view, v_swapchain_resize,
    v_present, v_swapchain_readback, v_swapchain_set_vrr,
    v_buffer_create, v_buffer_destroy, v_buffer_map, v_buffer_unmap, v_buffer_update,
    v_image_create, v_image_retain, v_image_destroy, v_image_get_desc, v_image_update, v_image_readback,
    v_view_create, v_view_destroy, v_view_image,
    v_sample_count_supported,
    v_shader_create, v_shader_destroy, v_vertex_layout_create, v_vertex_layout_destroy,
    v_blend_state_create, v_depth_state_create, v_raster_state_create, v_sampler_create,
    v_blend_state_destroy, v_depth_state_destroy, v_raster_state_destroy, v_sampler_destroy,
    v_set_render_target, v_output_save, v_output_restore, v_output_color_is, v_set_viewports, v_set_scissor,
    v_set_topology, v_set_vertex_layout, v_set_vertex_buffer, v_set_index_buffer, v_set_shader,
    v_set_uniform_buffers, v_set_textures, v_set_samplers, v_set_blend_state, v_set_depth_state,
    v_set_raster_state, v_draw, v_draw_indexed, v_clear_color, v_clear_depth,
    v_image_copy,
    v_occlusion_begin, v_occlusion_end, v_occlusion_result, v_occlusion_ready,
    v_image_set_render_extent,
    v_side, v_side_flush,
    v_pass_tag,
};

#endif /* RHI_HAVE_VULKAN */

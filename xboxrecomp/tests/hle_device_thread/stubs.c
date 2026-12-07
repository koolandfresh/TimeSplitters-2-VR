/*
 * What hle_d3d8_record.c names of the rest of the runtime. The test reaches
 * only the switches (read from the environment), the guest lock's hooks (no
 * guest lock here) and the VR menu's answers (no headset); everything else
 * is a device call or a capture the test never makes, and stops the test if
 * it is reached.
 */
#include <stdio.h>
#include <stdlib.h>

int recomp_config_int(const char *env_name, const char *key, int fallback)
{
    const char *v = env_name ? getenv(env_name) : NULL;

    (void)key;
    return v && *v ? atoi(v) : fallback;
}

int recomp_config_bool(const char *env_name, const char *key, int fallback)
{
    return recomp_config_int(env_name, key, fallback) != 0;
}

int  rhi_wait_begin(void) { return 0; }
void rhi_wait_end(int held) { (void)held; }

int xbox_vr_device_thread(void) { return 0; }
int xbox_vr_enabled(void) { return 0; }
int xbox_vr_single_pass(void) { return 0; }

static void never(const char *name)
{
    fprintf(stderr, "FAIL: %s reached\n", name);
    abort();
}

#define NEVER(name) void name(void); void name(void) { never(#name); }

NEVER(d3d8_GetLight)
NEVER(d3d8_GetLightEnable)
NEVER(d3d8_GetMaterial)
NEVER(d3d8_GetNumLights)
NEVER(d3d8_GetPalette)
NEVER(d3d8_GetRenderStates)
NEVER(d3d8_GetStageTexture)
NEVER(d3d8_GetTSS)
NEVER(d3d8_GetTransform)
NEVER(d3d8_combiners_get_pixel_shader)
NEVER(d3d8_combiners_set_pixel_shader)
NEVER(d3d8_cube_info)
NEVER(d3d8_cube_level)
NEVER(d3d8_texture_info)
NEVER(d3d8_texture_level)
NEVER(d3d8_vsh_bound_uses_projection)
NEVER(d3d8_vsh_constants)
NEVER(d3d8_vsh_get_screenspace)
NEVER(d3d8_vsh_get_slot)
NEVER(d3d8_vsh_get_vertex_data)
NEVER(d3d8_vsh_set_constant)
NEVER(d3d8_vsh_set_screenspace)
NEVER(d3d8_vsh_set_vertex_data)
NEVER(d3d8cap_chunk)
NEVER(d3d8cap_chunk_count)
NEVER(d3d8cap_close)
NEVER(d3d8cap_create)
NEVER(hle_d3d8_beside_exe)
NEVER(hle_d3d8_interp_draw)
NEVER(hle_d3d8_interp_op)
NEVER(hle_d3d8_interp_retire)
NEVER(xbox_D3D8CopyBackBufferRectToTexture)
NEVER(xbox_D3D8CopyBackBufferToTexture)
NEVER(xbox_D3D8CopyDepthToTexture)
NEVER(xbox_D3D8GetScissors)
NEVER(xbox_D3D8GetTwoDPlacement)
NEVER(xbox_D3D8SetScissors)
NEVER(xbox_D3D8SetTwoDPlacement)

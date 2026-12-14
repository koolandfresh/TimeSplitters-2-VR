/*
 * vr_none.c -- the VR runtime where there is none (everything but the
 * Android build with OpenXR): VR is never on, and every entry is a no-op.
 * vr_core.c is still built, so a title's calls into xbox_vr.h link and
 * answer "off" on every platform.
 */
#include "vr_internal.h"

#include <stdlib.h>
#include <string.h>

int  vr_rt_prepare_device(void) { return 0; }
void vr_rt_update(const char *repo, int press, char *out, size_t n) { (void)repo; (void)press; if (n) out[0] = 0; }
void vr_rt_update_notes(char *ver, size_t vn, char *notes, size_t nn)
{
    if (vn) ver[0] = 0;
    if (nn) notes[0] = 0;
}
void vr_rt_device_failed(void) {}
void vr_rt_title_frame(int frame_whole) { (void)frame_whole; }
int  vr_rt_refresh_hz(void) { return 0; }
/* No headset here; RECOMP_VR_DEVICE names one for the VR menu's preview
 * (RECOMP_VR_MENU_PREVIEW), so a headset's own preset can be looked at. */
int  vr_rt_device(void)
{
    const char *e = getenv("RECOMP_VR_DEVICE");

    if (!e || !*e)
        return VR_DEVICE_NONE;
    return !strcmp(e, "quest2") ? VR_DEVICE_QUEST2 : !strcmp(e, "quest3") ? VR_DEVICE_QUEST3 : VR_DEVICE_NONE;
}
void vr_rt_perf(VrPerf *out) { memset(out, 0, sizeof *out); }
int  vr_rt_foveation_ok(void) { return 0; }
int  vr_rt_foveation_msaa(void) { return 0; }
int  vr_rt_spacewarp_ready(void) { return 0; }
int  vr_rt_menu_curves(void) { return 0; }
float vr_rt_dynres_scale(void) { return 1.0f; }
int  vr_rt_full_rate_holds(void) { return 1; }
void vr_rt_scene_laser(struct RhiView *rtv, struct RhiView *dsv, unsigned w, unsigned h)
{
    (void)rtv; (void)dsv; (void)w; (void)h;
}
void xbox_vr_android_early(void *jni_env, void *activity) { (void)jni_env; (void)activity; }

/* The panels (src/d3d/vr_draw.c) are built everywhere, so the menu can be
 * looked at without a headset (RECOMP_VR_MENU_PREVIEW, vr_draw.c); only the
 * OpenXR runtime draws them in a run. Their text on Windows is GDI's. */
#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <stdlib.h>

int vr_rt_font_atlas(VrFontAtlas *out, const int *px, const int *bold, int n)
{
    static const MAT2 ident = { { 0, 1 }, { 0, 0 }, { 0, 0 }, { 0, 1 } };
    HDC dc;
    int f, i, x = 0, y = 0, row_h = 0, pass;
    const int W = 1024;

    if (n <= 0 || n > VR_FONT_FACES)
        return 0;
    memset(out, 0, sizeof *out);
    if (!(dc = CreateCompatibleDC(NULL)))
        return 0;
    /* Twice: where each glyph goes, then the atlas. */
    for (pass = 0; pass < 2; pass++) {
        x = y = row_h = 0;
        for (f = 0; f < n; f++) {
            HFONT font = CreateFontA(-px[f], 0, 0, 0, bold[f] ? FW_BOLD : FW_SEMIBOLD, 0, 0, 0,
                                     DEFAULT_CHARSET, OUT_TT_PRECIS, CLIP_DEFAULT_PRECIS,
                                     ANTIALIASED_QUALITY, DEFAULT_PITCH, "Segoe UI");
            HGDIOBJ old = SelectObject(dc, font);
            TEXTMETRICA tm;
            GetTextMetricsA(dc, &tm);
            out->face[f].ascent = tm.tmAscent;
            out->face[f].descent = tm.tmDescent;
            for (i = 0; i < VR_FONT_GLYPHS; i++) {
                UINT ch = i < 95 ? (UINT)(i + 32) : i == 95 ? 0xB0u : 0xB7u;
                GLYPHMETRICS gm;
                DWORD size = GetGlyphOutlineW(dc, ch, GGO_GRAY8_BITMAP, &gm, 0, NULL, &ident);
                VrGlyph *g = &out->face[f].g[i];
                int w = 0, h = 0;
                if (size != GDI_ERROR && size > 0 && ch != ' ') {
                    w = (int)gm.gmBlackBoxX + 2;
                    h = (int)gm.gmBlackBoxY + 2;
                }
                if (pass == 0) {
                    if (x + w > W) {
                        x = 0;
                        y += row_h;
                        row_h = 0;
                    }
                    g->x = (int16_t)x;
                    g->y = (int16_t)y;
                    g->w = (int16_t)w;
                    g->h = (int16_t)h;
                    g->left = (int16_t)(gm.gmptGlyphOrigin.x - 1);
                    g->top = (int16_t)(-gm.gmptGlyphOrigin.y - 1);
                    g->adv64 = (int32_t)gm.gmCellIncX * 64;
                    x += w;
                    if (h > row_h)
                        row_h = h;
                } else if (w > 0) {
                    uint8_t *buf = (uint8_t *)malloc(size);
                    if (buf && GetGlyphOutlineW(dc, ch, GGO_GRAY8_BITMAP, &gm, size, buf, &ident) != GDI_ERROR) {
                        int pitch = ((int)gm.gmBlackBoxX + 3) & ~3, r, c;
                        for (r = 0; r < (int)gm.gmBlackBoxY; r++)
                            for (c = 0; c < (int)gm.gmBlackBoxX; c++) {
                                int v = buf[r * pitch + c] * 255 / 64;
                                out->alpha[(size_t)(g->y + 1 + r) * W + g->x + 1 + c] =
                                    (uint8_t)(v > 255 ? 255 : v);
                            }
                    }
                    free(buf);
                }
            }
            SelectObject(dc, old);
            DeleteObject(font);
        }
        if (pass == 0) {
            out->w = W;
            out->h = y + row_h > 0 ? y + row_h : 1;
            if (!(out->alpha = (uint8_t *)calloc((size_t)out->w * out->h, 1))) {
                DeleteDC(dc);
                return 0;
            }
        }
    }
    DeleteDC(dc);
    out->nfaces = n;
    return 1;
}
#else
int vr_rt_font_atlas(VrFontAtlas *out, const int *px, const int *bold, int n)
{
    (void)out; (void)px; (void)bold; (void)n;
    return 0;
}
#endif

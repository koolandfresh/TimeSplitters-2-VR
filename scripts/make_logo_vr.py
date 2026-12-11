#!/usr/bin/env python3
"""The "VR" lettering laid under the front end's logo, as src/ts2_logo_vr.h.

    py -3 scripts/make_logo_vr.py

Draws "VR" in Constantia Bold (Windows' constanb.ttf): a vertical gradient
from silver to blue, a dark outline and a light rim along the top edges, at
the scale of the logo's texture (textures/misc/ts2newlogo.xbt, 512x256),
centred under the 2 in the band the logo leaves empty (its texels end at row
192 of 256). Then a soft halo from the lettering's own shape, for the light
drawn behind the logo (ts2glow.xbt, the same size).

Writes the lettering as premultiplied RGBA and the halo as alpha alone, each
cropped to where it is drawn, with its place in the texture. Nothing from the
disc is read or written: src/recomp_manual.c lays these over the game's own
textures as they are uploaded (ts2_logo_edit). Run again when the design
changes; --png <dir> also writes them as PNGs to look at.
"""
import argparse
import os
import sys

import numpy as np
from PIL import Image, ImageChops, ImageDraw, ImageFilter, ImageFont

ROOT = os.path.normpath(os.path.join(os.path.dirname(os.path.abspath(__file__)), '..'))
FONT = os.path.join(os.environ.get('WINDIR', 'C:/Windows'), 'Fonts', 'constanb.ttf')

TEX_W, TEX_H = 512, 256      # the logo's texture
SS = 4                       # drawn this many times larger, then shrunk
SIZE = 52                    # font size in texels
TRACK = 2                    # extra space between the letters, in texels
CENTRE_X, TOP = 428, 192     # under the 2's tail; the logo ends at row 192
OUTLINE_PX = 2

SILVER = (214, 220, 230)     # the logo's own colours, top to bottom
MID = (150, 168, 200)
BLUE = (54, 94, 159)         # the 2's tail
OUTLINE = (30, 18, 52)
RIM = (245, 248, 255)


def lettering():
    """The lettering on a transparent texture-sized canvas, straight RGBA."""
    font = ImageFont.truetype(FONT, SIZE * SS)
    widths = [font.getbbox(c)[2] - font.getbbox(c)[0] for c in 'VR']
    asc, desc = font.getmetrics()
    m = Image.new('L', (sum(widths) + TRACK * SS + 8 * SS, asc + desc + 8 * SS), 0)
    d = ImageDraw.Draw(m)
    x = 4 * SS
    for c, w in zip('VR', widths):
        d.text((x - font.getbbox(c)[0], 4 * SS), c, font=font, fill=255)
        x += w + TRACK * SS
    m = m.crop(m.getbbox())

    pad = (OUTLINE_PX + 2) * SS
    w, h = m.width + 2 * pad, m.height + 2 * pad
    mask = Image.new('L', (w, h), 0)
    mask.paste(m, (pad, pad))

    t = (np.linspace(0, 1, h)[:, None] - pad / h) / (m.height / h)
    grad = np.zeros((h, w, 3), np.float32)
    for ch in range(3):
        grad[:, :, ch] = np.interp(t, [0.0, 0.45, 1.0],
                                   [SILVER[ch], MID[ch], BLUE[ch]]).repeat(w, axis=1)
    fill = Image.fromarray(grad.astype(np.uint8), 'RGB')
    rim = ImageChops.subtract(mask, ImageChops.offset(mask, 0, SS)).filter(
        ImageFilter.GaussianBlur(SS * 0.6))
    fill = Image.composite(Image.new('RGB', (w, h), RIM), fill, rim)

    out = Image.new('RGBA', (w, h), OUTLINE + (0,))
    out.putalpha(mask.filter(ImageFilter.MaxFilter(2 * OUTLINE_PX * SS + 1)))
    face = fill.convert('RGBA')
    face.putalpha(mask)
    out.alpha_composite(face)

    canvas = Image.new('RGBA', (TEX_W * SS, TEX_H * SS), (0, 0, 0, 0))
    canvas.alpha_composite(out, (int(CENTRE_X * SS - w / 2), TOP * SS))
    return canvas.resize((TEX_W, TEX_H), Image.LANCZOS)


def halo(letters):
    """White light around the lettering: its alpha, spread and softened."""
    a = letters.getchannel('A').filter(ImageFilter.MaxFilter(5)).filter(
        ImageFilter.GaussianBlur(5))
    return a.point(lambda v: int(min(255, v * 0.85)))


def crop_box(alpha):
    box = alpha.getbbox()
    if not box:
        sys.exit('nothing drawn')
    return box


def c_array(name, data):
    lines = ['static const unsigned char %s[%d] = {' % (name, len(data))]
    for i in range(0, len(data), 16):
        lines.append('    ' + ', '.join('0x%02x' % v for v in data[i:i + 16]) + ',')
    lines.append('};')
    return lines


def main():
    ap = argparse.ArgumentParser(description=__doc__.split('\n')[0])
    ap.add_argument('--png', help='also write the layers as PNGs into this folder')
    args = ap.parse_args()
    if not os.path.exists(FONT):
        sys.exit('needs %s (Constantia Bold, a Windows font)' % FONT)

    letters = lettering()
    glow = halo(letters)

    lb = crop_box(letters.getchannel('A'))
    lc = letters.crop(lb)
    rgba = bytearray(lc.tobytes())
    for i in range(0, len(rgba), 4):            # premultiplied, as the textures are
        a = rgba[i + 3]
        for c in range(3):
            rgba[i + c] = (rgba[i + c] * a + 127) // 255
    gb = crop_box(glow)
    gc = glow.crop(gb)

    lines = ['/* The "VR" lettering under the front end\'s logo, and its halo: drawn by',
             ' * scripts/make_logo_vr.py (run that, do not edit this). Placed in the',
             ' * logo\'s 512x256 texture at X, Y; the lettering is RGBA, premultiplied,',
             ' * the halo alpha alone (white light). */',
             '#ifndef TS2_LOGO_VR_HEADER',
             '#define TS2_LOGO_VR_HEADER',
             '',
             '#define TS2_LOGO_VR_X %d' % lb[0],
             '#define TS2_LOGO_VR_Y %d' % lb[1],
             '#define TS2_LOGO_VR_W %d' % lc.width,
             '#define TS2_LOGO_VR_H %d' % lc.height,
             '#define TS2_LOGO_VR_HALO_X %d' % gb[0],
             '#define TS2_LOGO_VR_HALO_Y %d' % gb[1],
             '#define TS2_LOGO_VR_HALO_W %d' % gc.width,
             '#define TS2_LOGO_VR_HALO_H %d' % gc.height,
             '']
    lines += c_array('k_ts2_logo_vr', rgba)
    lines.append('')
    lines += c_array('k_ts2_logo_vr_halo', gc.tobytes())
    lines += ['', '#endif', '']
    out = os.path.join(ROOT, 'src', 'ts2_logo_vr.h')
    with open(out, 'w', newline='\r\n') as f:
        f.write('\n'.join(lines))
    print('wrote', out, 'lettering %dx%d at (%d, %d), halo %dx%d at (%d, %d)'
          % (lc.width, lc.height, lb[0], lb[1], gc.width, gc.height, gb[0], gb[1]))
    if args.png:
        os.makedirs(args.png, exist_ok=True)
        lc.save(os.path.join(args.png, 'logo_vr_lettering.png'))
        gc.save(os.path.join(args.png, 'logo_vr_halo.png'))


if __name__ == '__main__':
    main()

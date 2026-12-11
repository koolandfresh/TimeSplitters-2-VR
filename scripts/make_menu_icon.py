#!/usr/bin/env python3
"""The VR menu's mark (the top bar's left) from the launcher icon.

    py -3 scripts/make_menu_icon.py

Reads release/android/icon.png (the app's icon on the headset, drawn for
this project: release/android/icon.html) and writes src/ts2_menu_icon.h:
64x64, RGBA with the colour already multiplied by alpha, as the menu's
shader takes it. The menu draws it about 57 pixels across on its panel, so
64 is near one texel a pixel. Run again when the icon changes.
"""
import os
from PIL import Image

ROOT = os.path.normpath(os.path.join(os.path.dirname(os.path.abspath(__file__)), '..'))
SIZE = 64

img = Image.open(os.path.join(ROOT, 'release', 'android', 'icon.png')).convert('RGBA')
# Shrunk first (Pillow weighs RGBA by alpha as it resizes), then the colour
# multiplied by alpha, as the shader blends it.
small = img.resize((SIZE, SIZE), Image.LANCZOS).tobytes()
data = bytearray(small)
for i in range(0, len(data), 4):
    a = data[i + 3]
    for c in range(3):
        data[i + c] = data[i + c] * a // 255

lines = ['/* The VR menu\'s mark: the app\'s icon (release/android/icon.png), %dx%d' % (SIZE, SIZE),
         ' * RGBA, premultiplied. Written by scripts/make_menu_icon.py: run that,',
         ' * do not edit this. */',
         '#ifndef TS2_MENU_ICON_H',
         '#define TS2_MENU_ICON_H',
         '',
         '#define TS2_MENU_ICON_SIZE %d' % SIZE,
         '',
         'static const unsigned char k_ts2_menu_icon[%d] = {' % len(data)]
for i in range(0, len(data), 16):
    lines.append('    ' + ', '.join('0x%02x' % v for v in data[i:i + 16]) + ',')
lines += ['};', '', '#endif', '']
out = os.path.join(ROOT, 'src', 'ts2_menu_icon.h')
with open(out, 'w', newline='\r\n') as f:
    f.write('\n'.join(lines))
print('wrote', out)

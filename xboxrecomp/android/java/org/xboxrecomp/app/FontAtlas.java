package org.xboxrecomp.app;

import android.graphics.Bitmap;
import android.graphics.Canvas;
import android.graphics.Paint;
import android.graphics.Rect;
import android.graphics.Typeface;

import java.nio.ByteBuffer;
import java.nio.ByteOrder;

/*
 * The VR menu's text (src/d3d/vr_draw.c), drawn with the system's own font
 * (Roboto on a Quest), so nothing is downloaded or shipped. Called once from
 * native code (vr_openxr.c, vr_rt_font_atlas) with the pixel sizes and
 * weights the menu uses; every face is rasterised at exactly its size, so
 * the menu samples it one texel to one pixel.
 *
 * The answer is one array, little-endian ints first:
 *   'VRFA', atlas width, height, faces, glyphs a face;
 *   for each face: ascent, descent (both positive, pixels), then for each
 *   glyph x, y, w, h (its cell in the atlas), left, top (the cell's corner
 *   from the pen on the baseline) and its advance in 64ths of a pixel;
 *   then the atlas, one byte of coverage a pixel, row by row.
 * The glyphs are ' '..'~', then the degree sign and the middle dot (the
 * menu's bytes 0xB0 and 0xB7).
 */
final class FontAtlas {
    private FontAtlas() { }

    private static final int PAD = 1;

    static String glyphs() {
        StringBuilder b = new StringBuilder();
        for (char c = ' '; c <= '~'; c++)
            b.append(c);
        b.append('°').append('·');
        return b.toString();
    }

    static byte[] build(int[] sizes, int[] bold, int width) {
        String chars = glyphs();
        int n = chars.length(), faces = sizes.length;
        Paint[] paint = new Paint[faces];
        int[][] cell = new int[faces][n * 7];
        int[][] metric = new int[faces][2];
        Rect r = new Rect();
        int x = 0, y = 0, rowH = 0;

        for (int f = 0; f < faces; f++) {
            Paint p = new Paint(Paint.ANTI_ALIAS_FLAG | Paint.SUBPIXEL_TEXT_FLAG);
            p.setTypeface(bold[f] != 0 ? Typeface.create("sans-serif", Typeface.BOLD)
                                       : Typeface.create("sans-serif-medium", Typeface.NORMAL));
            p.setTextSize(sizes[f]);
            p.setColor(0xFFFFFFFF);
            p.setHinting(Paint.HINTING_ON);
            paint[f] = p;
            Paint.FontMetricsInt fm = p.getFontMetricsInt();
            metric[f][0] = -fm.ascent;
            metric[f][1] = fm.descent;
            for (int i = 0; i < n; i++) {
                String s = chars.substring(i, i + 1);
                float adv = p.measureText(s);
                p.getTextBounds(s, 0, 1, r);
                int w = r.isEmpty() ? 0 : r.width() + PAD * 2;
                int h = r.isEmpty() ? 0 : r.height() + PAD * 2;
                if (x + w > width) {
                    x = 0;
                    y += rowH;
                    rowH = 0;
                }
                int[] c = cell[f];
                c[i * 7] = x;
                c[i * 7 + 1] = y;
                c[i * 7 + 2] = w;
                c[i * 7 + 3] = h;
                c[i * 7 + 4] = r.left - PAD;
                c[i * 7 + 5] = r.top - PAD;
                c[i * 7 + 6] = Math.round(adv * 64.0f);
                x += w;
                if (h > rowH)
                    rowH = h;
            }
        }
        int height = y + rowH;
        if (height < 1)
            height = 1;

        Bitmap bm = Bitmap.createBitmap(width, height, Bitmap.Config.ALPHA_8);
        bm.eraseColor(0);
        Canvas cv = new Canvas(bm);
        for (int f = 0; f < faces; f++)
            for (int i = 0; i < n; i++) {
                int[] c = cell[f];
                if (c[i * 7 + 2] == 0)
                    continue;
                cv.drawText(chars, i, i + 1, c[i * 7] - c[i * 7 + 4], c[i * 7 + 1] - c[i * 7 + 5],
                            paint[f]);
            }
        ByteBuffer px = ByteBuffer.allocate(bm.getRowBytes() * height);
        bm.copyPixelsToBuffer(px);
        byte[] rows = px.array();
        int stride = bm.getRowBytes();
        bm.recycle();

        ByteBuffer out = ByteBuffer.allocate(4 * (5 + faces * (2 + n * 7)) + width * height);
        out.order(ByteOrder.LITTLE_ENDIAN);
        out.putInt(0x41465256);         /* "VRFA" */
        out.putInt(width);
        out.putInt(height);
        out.putInt(faces);
        out.putInt(n);
        for (int f = 0; f < faces; f++) {
            out.putInt(metric[f][0]);
            out.putInt(metric[f][1]);
            for (int v : cell[f])
                out.putInt(v);
        }
        for (int row = 0; row < height; row++)
            out.put(rows, row * stride, width);
        return out.array();
    }
}

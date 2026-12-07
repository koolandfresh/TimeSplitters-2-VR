#!/usr/bin/env python3
"""Measured ears for the head model: audio_hrtf_data.c from a folder of HRIRs.

    py -3 tools/hrtf/make_hrtf_table.py <folder of azi_A_ele_E_DFC.wav> \
        src/hle/audio_hrtf_data.c

The folder is the SADIE KU100 set (University of York) as Google's Resonance
Audio ships it, diffuse-field compensated, 48 kHz:
resonance-audio/third_party/SADIE_hrtf_database/WAV/Subject_002/DFC/48K_24bit
(Apache-2.0). Fetch just that folder; nothing from it is run, only read.

What is written, for src/hle/audio_hrtf.c:

  - the regular rings: every 10 degrees of elevation from -70 to +80, 72
    azimuths each (every 5 degrees), and the two poles;
  - each ear's response made minimum-phase (the delay between the ears is
    the head model's own, Woodworth's), taken to 44.1 kHz (TimeSplitters 2
    submits its sounds at 44 kHz and the Quest mixes at 44.1) in the
    frequency domain, and cut to 64 taps with a short fade;
  - scaled so a sound straight ahead keeps its loudness (both ears' energy,
    averaged, is 1), then stored as 16-bit numbers with one scale.

Azimuths are written clockwise from ahead, as the runtime takes them (90 is
the right). SADIE's run the other way (90 is the left); the script checks
which ear is louder at 90 and turns them round if need be.

Needs numpy.
"""
import os
import struct
import sys

import numpy as np

TAPS = 64
OUT_RATE = 44100
NFFT = 2048
FADE = 8                       # taps of half-Hann at the cut
RINGS = [-90] + list(range(-70, 81, 10)) + [90]


def read_wav24(path):
    with open(path, "rb") as f:
        data = f.read()
    if data[:4] != b"RIFF" or data[8:12] != b"WAVE":
        raise ValueError("%s: not a WAV" % path)
    pos, fmt, pcm = 12, None, None
    while pos + 8 <= len(data):
        cid, size = data[pos:pos + 4], struct.unpack_from("<I", data, pos + 4)[0]
        body = data[pos + 8:pos + 8 + size]
        if cid == b"fmt ":
            fmt = struct.unpack_from("<HHIIHH", body, 0)
        elif cid == b"data":
            pcm = body
        pos += 8 + size + (size & 1)
    tag, channels, rate, _, align, bits = fmt
    if tag != 1 or channels != 2 or bits != 24:
        raise ValueError("%s: want 24-bit stereo PCM, have tag %d, %d ch, %d bits"
                         % (path, tag, channels, bits))
    raw = np.frombuffer(pcm, dtype=np.uint8).reshape(-1, 3).astype(np.int32)
    v = raw[:, 0] | (raw[:, 1] << 8) | (raw[:, 2] << 16)
    v = np.where(v >= 1 << 23, v - (1 << 24), v).astype(np.float64) / float(1 << 23)
    v = v.reshape(-1, 2)
    return rate, v[:, 0], v[:, 1]


def min_phase_at(h, rate):
    """The minimum-phase response with h's magnitude, at OUT_RATE, TAPS long."""
    mag = np.abs(np.fft.rfft(h, NFFT))                   # bins at k * rate / NFFT
    f_in = np.arange(mag.size) * rate / NFFT
    f_out = np.arange(NFFT // 2 + 1) * OUT_RATE / NFFT
    m = np.interp(f_out, f_in, mag)
    m = np.maximum(m, 1e-5 * m.max())
    logm = np.log(np.concatenate([m, m[-2:0:-1]]))       # the whole circle
    c = np.fft.ifft(logm).real
    fold = np.zeros(NFFT)
    fold[0] = c[0]
    fold[1:NFFT // 2] = 2.0 * c[1:NFFT // 2]
    fold[NFFT // 2] = c[NFFT // 2]
    hm = np.fft.ifft(np.exp(np.fft.fft(fold))).real
    kept = np.sum(hm[:TAPS] ** 2) / np.sum(hm ** 2)
    out = hm[:TAPS].copy()
    out[TAPS - FADE:] *= 0.5 * (1.0 + np.cos(np.pi * (np.arange(FADE) + 1) / (FADE + 1)))
    return out, kept


def main():
    if len(sys.argv) != 3:
        sys.exit(__doc__)
    folder, out_path = sys.argv[1], sys.argv[2]

    def path(az, el):
        return os.path.join(folder, "azi_%d_ele_%d_DFC.wav" % (az, el))

    # Which way the azimuths run: at 90, which ear hears it louder?
    rate, l90, r90 = read_wav24(path(90, 0))
    turn = np.sum(l90 ** 2) > np.sum(r90 ** 2)           # 90 is the left: turn round
    print("SADIE azimuth 90 is the %s; %s" % ("left" if turn else "right",
          "turned to clockwise" if turn else "kept"))

    rings, worst = [], 1.0
    for el in RINGS:
        n = 1 if abs(el) == 90 else 72
        ring = []
        for k in range(n):
            az = 0 if n == 1 else 5 * k                   # clockwise, the runtime's
            src = (360 - az) % 360 if turn else az
            r, hl, hr = read_wav24(path(src, el))
            if r != rate:
                sys.exit("%s: %d Hz, the rest are %d" % (path(src, el), r, rate))
            ml, kl = min_phase_at(hl, r)
            mr, kr = min_phase_at(hr, r)
            worst = min(worst, kl, kr)
            ring.append((ml, mr))
        rings.append((el, ring))
    print("energy kept in %d taps at %d Hz: at worst %.4f" % (TAPS, OUT_RATE, worst))

    # A sound straight ahead keeps its loudness.
    front = rings[RINGS.index(0)][1][0]
    e_front = 0.5 * (np.sum(front[0] ** 2) + np.sum(front[1] ** 2))
    scale = 1.0 / np.sqrt(e_front)
    # The diffuse average (each ring weighted by its share of the sphere), for the log.
    tot, wsum = 0.0, 0.0
    for el, ring in rings:
        w = np.cos(np.radians(el)) / len(ring) if abs(el) != 90 else 0.005
        for hl, hr in ring:
            tot += w * 0.5 * (np.sum(hl ** 2) + np.sum(hr ** 2)) * scale ** 2
            wsum += w
    print("ahead: 1; over the sphere: %.2f dB" % (10 * np.log10(tot / wsum)))

    peak = max(np.max(np.abs(np.concatenate(p))) for _, ring in rings for p in ring) * scale
    q = peak / 32767.0
    lines = []
    for el, ring in rings:
        for hl, hr in ring:
            for h in (hl, hr):
                v = np.round(h * scale / q).astype(int)
                lines.append("    " + ",".join(str(int(x)) for x in v) + ",")

    with open(out_path, "w", newline="\n") as f:
        f.write(HEADER)
        f.write('#include "audio_hrtf.h"\n\n')
        f.write("const uint32_t recomp_hrtf_data_rate = %d;\n" % OUT_RATE)
        f.write("const uint32_t recomp_hrtf_data_taps = %d;\n" % TAPS)
        f.write("const uint32_t recomp_hrtf_data_rings = %d;\n" % len(rings))
        f.write("const float recomp_hrtf_data_ring_el[] = { %s };\n"
                % ", ".join("%d.0f" % el for el, _ in rings))
        f.write("const uint16_t recomp_hrtf_data_ring_count[] = { %s };\n"
                % ", ".join(str(len(r)) for _, r in rings))
        f.write("const float recomp_hrtf_data_scale = %.9gf;\n" % q)
        f.write("const char recomp_hrtf_data_source[] =\n"
                "    \"SADIE KU100 (University of York), diffuse-field compensated, \"\n"
                "    \"minimum-phase at %d Hz, %d taps\";\n\n" % (OUT_RATE, TAPS))
        f.write("/* Per ring (ascending), per azimuth (clockwise from ahead, evenly spaced):\n"
                " * the left ear's %d taps, then the right ear's. */\n" % TAPS)
        f.write("const int16_t recomp_hrtf_data[] = {\n")
        f.write("\n".join(lines))
        f.write("\n};\n")
    print("wrote %s: %d directions" % (out_path, sum(len(r) for _, r in rings)))


HEADER = """/*
 * audio_hrtf_data.c -- measured ears (audio_hrtf.h). Written by
 * tools/hrtf/make_hrtf_table.py; do not edit by hand.
 *
 * Derived from the SADIE database (Spatial Audio for Domestic Interactive
 * Entertainment), University of York: the Neumann KU100 dummy head
 * (Subject_002), diffuse-field compensated, 48 kHz, as shipped in Google's
 * Resonance Audio (third_party/SADIE_hrtf_database), under the Apache
 * License, Version 2.0 -- third_party/SADIE_hrtf/LICENSE.
 *
 *   C. Armstrong, L. Thresh, D. Murphy and G. Kearney, "A Perceptual
 *   Evaluation of Individual and Non-Individual HRTFs: A Case Study of the
 *   SADIE II Database", Applied Sciences 8(11), 2029 (2018),
 *   doi:10.3390/app8112029.
 *
 * Changed from the original: only the regular rings (every 10 degrees of
 * elevation from -70 to +80, every 5 degrees of azimuth, and the poles);
 * each response made minimum-phase, resampled to 44.1 kHz, cut to 64 taps,
 * scaled and stored as 16-bit numbers.
 */
"""

if __name__ == "__main__":
    main()
